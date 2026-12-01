
#include "scheduling_manager.hpp"

#include <assert.h>
#include <unistd.h>
#include <algorithm>
#include <utility>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "comm/msg_queue/message_handle.hpp"
#include "comm/msgtags.h"
#include "core/client_directive.hpp"
#include "data/job_interrupt_reason.hpp"
#include "data/job_state.h"
#include "data/job_transfer.hpp"
#include "comm/mympi.hpp"
#include "util/sys/timer.hpp"
#include "util/logger.hpp"
#include "util/sys/watchdog.hpp"
#include "job_registry.hpp"
#include "balancing/request_matcher.hpp"
#include "balancing/routing_tree_request_matcher.hpp"
#include "balancing/prefix_sum_request_matcher.hpp"
#include "app/job.hpp"
#include "app/job_tree.hpp"
#include "comm/msg_queue/message_queue.hpp"
#include "comm/mympi.hpp"
#include "core/job_description_interface.hpp"
#include "core/reactivation_scheduler.hpp"
#include "core/request_manager.hpp"
#include "core/result_store.hpp"
#include "data/job_description.hpp"
#include "data/job_result.hpp"
#include "data/serializable.hpp"
#include "util/option.hpp"
#include "util/params.hpp"
#include "util/robin_hood.hpp"

SchedulingManager::SchedulingManager(Parameters& params, MPI_Comm& comm, 
            RandomizedRoutingTree& routingTree,
            JobRegistry& jobRegistry, WorkerSysState& sysstate):
        _params(params), _comm(comm), _routing_tree(routingTree),
        _sys_state(sysstate), _job_registry(jobRegistry),
        _req_matcher(createRequestMatcher()),
        _req_mgr(_params, _sys_state, _routing_tree, _req_matcher.get()),
        _balancer(_comm, _params), _desc_interface(_job_registry, _params.aggressiveDescriptionCaching()),
        _reactivation_scheduler(_params, _job_registry,
            // Callback for emitting a job request
            [&](JobRequest& req, int tag, bool left, int dest) {
                if (!has(req.jobId)) {
                    LOG(V1_WARN, "[WARN] Tasked to emit req. with unknown ID #%i\n", req.jobId);
                    return;
                }
                auto& job = get(req.jobId);
                req.revision = std::max(req.revision, job.getDesiredRevision());
                req.requestingNodeContextId = job.getContextId();
                _req_mgr.emitJobRequest(get(req.jobId), req, tag, left, dest);
            }
        ) {

    _wcsecs_per_instance = params.jobWallclockLimit();
    _cpusecs_per_instance = params.jobCpuLimit();
    _load_factor = params.loadFactor();
    assert(0 < _load_factor && _load_factor <= 1.0);
    _balance_period = params.balancingPeriod();       

    // Initialize balancer
    _balancer.setVolumeUpdateCallback([&](int jobId, int volume, float eventLatency) {
        updateVolume(jobId, volume, getGlobalBalancingEpoch(), eventLatency);
    });
    _balancer.setBalancingDoneCallback([&]() {
        // apply any job requests which have arrived from a "future epoch"
        // which has now become the present (or a past) epoch
        for (auto& h : _req_mgr.getArrivedFutureRequests(getGlobalBalancingEpoch())) {
            LOG_ADD_SRC(V4_VVER, "From the future: tag=%i", h.source, h.tag);
            handleIncomingJobRequest(h, h.tag == MSG_REQUEST_NODE ? 
                SchedulingManager::JobRequestMode::NORMAL : 
                SchedulingManager::JobRequestMode::TARGETED_REJOIN);
        }
    });
    // Balancer message handling
    auto balanceCb = [&](auto& h) {_balancer.handle(h);};
    _subscriptions.emplace_back(MSG_COLLECTIVE_OPERATION, balanceCb);
    _subscriptions.emplace_back(MSG_REDUCE_DATA, balanceCb);
    _subscriptions.emplace_back(MSG_BROADCAST_DATA, balanceCb);

    _subscriptions.emplace_back(MSG_ANSWER_ADOPTION_OFFER,
        [&](auto& h) {handleAnswerToAdoptionOffer(h);});
    _subscriptions.emplace_back(MSG_NOTIFY_JOB_ABORTING, 
        [&](auto& h) {handleJobInterruption(h);});
    _subscriptions.emplace_back(MSG_NOTIFY_JOB_TERMINATING, 
        [&](auto& h) {
            IntPair idRev = Serializable::get<IntPair>(h.getRecvData());
            interruptJob(idRev.first, idRev.second, /*terminate=*/true, /*reckless=*/false);
        }
    );
    _subscriptions.emplace_back(MSG_NOTIFY_RESULT_FOUND, 
        [&](auto& h) {handleJobResultFound(h);});
    _subscriptions.emplace_back(MSG_INCREMENTAL_JOB_FINISHED,
        [&](auto& h) {handleIncrementalJobFinished(h);});
    _subscriptions.emplace_back(MSG_INTERRUPT,
        [&](auto& h) {
            IntPair idRev = Serializable::get<IntPair>(h.getRecvData());
            interruptJob(idRev.first, idRev.second, /*terminate=*/false, /*reckless=*/false);
        });
    _subscriptions.emplace_back(MSG_NOTIFY_NODE_LEAVING_JOB, 
        [&](auto& h) {handleLeavingChild(h);});
    _subscriptions.emplace_back(MSG_NOTIFY_RESULT_OBSOLETE, 
        [&](auto& h) {handleObsoleteJobResult(h);});
    _subscriptions.emplace_back(MSG_NOTIFY_VOLUME_UPDATE, 
        [&](auto& h) {handleExplicitVolumeUpdate(h);});
    _subscriptions.emplace_back(MSG_OFFER_ADOPTION, 
        [&](auto& h) {handleAdoptionOffer(h);});
    _subscriptions.emplace_back(MSG_QUERY_JOB_RESULT, 
        [&](auto& h) {handleQueryForJobResult(h);});
    _subscriptions.emplace_back(MSG_QUERY_VOLUME, 
        [&](auto& h) {handleQueryForExplicitVolumeUpdate(h);});
    _subscriptions.emplace_back(MSG_REJECT_ONESHOT, 
        [&](auto& h) {handleRejectionOfDirectedRequest(h);});
    _subscriptions.emplace_back(MSG_REQUEST_NODE, 
        [&](auto& h) {handleIncomingJobRequest(h, SchedulingManager::JobRequestMode::NORMAL);});
    _subscriptions.emplace_back(MSG_REQUEST_NODE_ONESHOT, 
        [&](auto& h) {handleIncomingJobRequest(h, SchedulingManager::JobRequestMode::TARGETED_REJOIN);});
    _subscriptions.emplace_back(MSG_SEND_APPLICATION_MESSAGE, 
        [&](auto& h) {handleApplicationMessage(h);});
    _subscriptions.emplace_back(MSG_JOB_TREE_REDUCTION, 
        [&](auto& h) {handleApplicationMessage(h);});
    _subscriptions.emplace_back(MSG_JOB_TREE_BROADCAST, 
        [&](auto& h) {handleApplicationMessage(h);});
    _subscriptions.emplace_back(MSG_SEND_JOB_DESCRIPTION, 
        [&](auto& h) {handleIncomingJobDescription(h, false);});
    _subscriptions.emplace_back(MSG_SEND_JOB_DESCRIPTION_SKELETON, 
        [&](auto& h) {handleIncomingJobDescription(h, false);});
    _subscriptions.emplace_back(MSG_DEPLOY_NEW_REVISION,
        [&](auto& h) {handleIncomingJobDescription(h, true);});
    _subscriptions.emplace_back(MSG_NOTIFY_ASSIGNMENT_UPDATE, 
        [&](auto& h) {_req_matcher->handle(h);});
    _subscriptions.emplace_back(MSG_SCHED_RELEASE_FROM_WAITING, 
        [&](auto& h) {handleJobReleasedFromWaitingForReactivation(h);});
    _subscriptions.emplace_back(MSG_SEND_CLIENT_DIRECTIVE_TO_JOB_TREE_ROOT,
        [&](auto& h) {handleClientDirectiveForJobTreeRoot(h);});

    // Local scheduler message handling
    auto localSchedulerCb = [&](MessageHandle& handle) {
        _reactivation_scheduler.handle(handle);
    };
    _subscriptions.emplace_back(MSG_SCHED_INITIALIZE_CHILD_WITH_NODES, localSchedulerCb);
    _subscriptions.emplace_back(MSG_SCHED_RETURN_NODES, localSchedulerCb);

    // Initialize conditional callbacks
    MyMpi::getMessageQueue().initializeConditionalCallbacks(MSG_JOB_TREE_MODULAR_REDUCE);
    MyMpi::getMessageQueue().initializeConditionalCallbacks(MSG_JOB_TREE_MODULAR_BROADCAST);
}

RequestMatcher* SchedulingManager::createRequestMatcher() {

    auto cbReceiveRequest = [&](const JobRequest& req, int rank) {
        MessageHandle handle;
        handle.tag = MSG_REQUEST_NODE;
        handle.receiveSelfMessage(req.serialize(), rank);
        handleIncomingJobRequest(handle, SchedulingManager::NORMAL);
    };
    if (_params.prefixSumMatching()) {
        // Prefix sum based request matcher
        return new PrefixSumRequestMatcher(_job_registry, _comm, cbReceiveRequest);
    } else if (_params.hopsUntilCollectiveAssignment() >= 0) {
        return new RoutingTreeRequestMatcher(
            _job_registry, _comm, _routing_tree, cbReceiveRequest
        );
    }
    return (RequestMatcher*) nullptr;
}

void SchedulingManager::execute(Job& job, int source) {

    // Remove commitment
    auto req = uncommit(job, /*leaving=*/false);

    // Execute job
    int jobId = job.getId();
    setLoad(1, jobId);
    LOG_ADD_SRC(V3_VERB, "EXECUTE %s", source, job.toStr());
    if (job.getState() == INACTIVE) {
        // Execute job for the first time
        job.start();
    } else {
        // Restart job
        job.resume();
    }

    int demand = job.getDemand();
    _balancer.onActivate(job, demand);
    job.setLastDemand(demand);

    // execute post-execution hooks once, then delete them
    if (_job_execution_hooks.count(jobId)) {
        auto funs = std::move(_job_execution_hooks[jobId]);
        _job_execution_hooks.erase(jobId);
        for (auto& fun : funs) fun();
    }
}

void SchedulingManager::preregisterJobInBalancer(Job& job) {
    int demand = std::max(1, job.getJobTree().isRoot() ? 0 : job.getDemand());
    _balancer.onActivate(job, demand);
    if (job.getJobTree().isRoot()) job.setLastDemand(demand);
}

void SchedulingManager::unregisterJobFromBalancer(Job& job) {
    _balancer.onTerminate(job);
}

void SchedulingManager::handleDemandUpdate(Job& job, int demand) {
    _balancer.onDemandChange(job, demand);
    job.setLastDemand(demand);
}

void SchedulingManager::checkActiveJob() {

    Job &job = _job_registry.getActive();
    int id = job.getId();
    bool isRoot = job.getJobTree().isRoot();

    bool abort = false;
    if (isRoot) abort = checkComputationLimits(id);
    if (abort) {
        // Timeout (CPUh or wallclock time) hit
        
        // "Virtual self message" aborting the job
        IntVec payload({id, job.getRevision(), JobInterruptReason::LIMIT});
        MessageHandle handle;
        handle.tag = MSG_NOTIFY_JOB_ABORTING;
        handle.receiveSelfMessage(payload.serialize(), MyMpi::rank(MPI_COMM_WORLD));
        handleJobInterruption(handle);

    } else if (job.getState() == ACTIVE) {
        
        // Check if a result was found
        int result = job.appl_solved();
        if (result >= 0) {
            // Solver done!
            // Signal notification to root -- may be a self message
            int jobRootRank = job.getJobTree().getRootNodeRank();
            IntVec payload;
            {
                auto& resultStruct = job.getResult();
                assert(resultStruct.id == id);
                payload = IntVec({id, resultStruct.revision, result});
                LOG_ADD_DEST(V4_VVER, "%s rev. %i: sending finished info", jobRootRank, job.toStr(), resultStruct.revision);
                _result_store.store(id, resultStruct.revision, std::move(resultStruct));
            }
            MyMpi::isend(jobRootRank, MSG_NOTIFY_RESULT_FOUND, payload);
        }

        // Update demand as necessary
        if (isRoot) {
            int demand = job.getDemand();
            if (demand != job.getLastDemand()) {
                // Demand updated
                handleDemandUpdate(job, demand);
            }
        }

        _desc_interface.forwardDescriptionToWaitingChildren(job);

        // Job communication (e.g. clause sharing)
        job.communicate();
    }
}

void SchedulingManager::checkSuspendedJobs() {

    // Try to resume deferred root nodes in the process of suspending their tree
    auto [deferredRootId, source] = _id_and_source_of_deferred_root_to_reactivate;
    if (deferredRootId >= 0) {
        if (_reactivation_scheduler.checkResumeDeferredRoot(deferredRootId)) {
            _id_and_source_of_deferred_root_to_reactivate = {-1, -1};
            handleJobAfterArrivedJobDescription(deferredRootId, source);
        }
    }

    for (auto& [id, job] : _job_registry.getJobMap()) {
        if (job->getState() == SUSPENDED) job->communicate();
    }
}

void SchedulingManager::checkOldJobs() {
    _job_registry.checkOldJobs();
}

void SchedulingManager::advanceBalancing() {
    _balancer.advance();

    // Advance collective assignment of nodes
    if (_req_matcher) {
        _req_matcher->advance(getGlobalBalancingEpoch());
    }
}

bool SchedulingManager::checkComputationLimits(int jobId) {

    auto& job = get(jobId);
    if (!job.getJobTree().isRoot()) return false;
    return job.checkResourceLimit(_wcsecs_per_instance, _cpusecs_per_instance);
}

void SchedulingManager::handleIncomingJobRequest(MessageHandle& handle, JobRequestMode mode) {

    JobRequest req = Serializable::get<JobRequest>(handle.getRecvData());
    int source = handle.source;

    LOG(V5_DEBG, "handle incoming request %s\n", req.toStr().c_str());

    // Root request for the first revision of a new job?
    if (req.requestedNodeIndex == 0 && req.numHops == 0 && req.revision == 0) {
        _req_mgr.addRootRequest(req);
        // Probe balancer for a free spot.
        _balancer.onProbe(req.jobId);
        return;
    }

    if (req.balancingEpoch > getGlobalBalancingEpoch()) {
        // Job request is "from the future": defer it until it is from the present
        LOG(V4_VVER, "Defer future req. %s\n", req.toStr().c_str());
        _req_mgr.addFutureRequestMessage(req.balancingEpoch, std::move(handle));
        return;
    }

    if (req.multiplicity > 1) {
        // Make sure that the destruction of this request leads to sending a
        // notification to processes waiting for child requests of this one
        _req_mgr.installDiscardCallback(req, RequestManager::BOTH);
    }

    // Discard request if it has become obsolete
    if (isRequestObsolete(req)) {
        LOG_ADD_SRC(V3_VERB, "DISCARD %s mode=%i", source, 
                req.toStr().c_str(), mode);
        if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::DISCARD_REQUEST);
        return;
    }

    // Explicit rejoin request from reactivation-based scheduling?
    if (_params.reactivationScheduling() && mode == SchedulingManager::TARGETED_REJOIN) {
        // Mark job as having been notified of the current scheduling and that it is not further needed.
        if (has(req.jobId)) get(req.jobId).getJobTree().stopWaitingForReactivation(req.balancingEpoch);
        if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::STOP_WAIT_FOR_REACTIVATION);
    }

    // Decide whether to adopt the job.
    SchedulingManager::AdoptionResult adoptionResult;
    if (_params.reactivationScheduling() && mode != SchedulingManager::TARGETED_REJOIN 
            && _job_registry.hasInactiveJobsWaitingForReactivation() && req.requestedNodeIndex > 0) {
        // In reactivation-based scheduling, block incoming requests if you are still waiting
        // for a notification from some job of which you have an inactive job node.
        // Does not apply for targeted requests!
        adoptionResult = SchedulingManager::REJECT;
    } else {
        adoptionResult = tryAdopt(req, mode, source);
    }

    // Do I adopt the job?
    if (adoptionResult == SchedulingManager::ADOPT) {

        // Adoption takes place
        LOG_ADD_SRC(V3_VERB, "ADOPT %s mode=%i", source, req.toStr().c_str(), mode);
        assert(!_job_registry.isBusyOrCommitted() || LOG_RETURN_FALSE("Adopting a job, but not idle!\n"));

        // Commit on the job, send a request to the parent
        if (!has(req.jobId)) {
            // Job is not known yet: create instance
            _job_registry.create(req.jobId, req.applicationId, req.incremental);
        }
        Job& job = get(req.jobId);
        if (req.requestedNodeIndex == 0) {
            MyMpi::isend(req.requestingNodeRank, MSG_OFFER_ADOPTION_OF_ROOT, req);
        } else {
            JobAdoptionOffer offer(req, job.getContextId());
            MyMpi::isend(req.requestingNodeRank, MSG_OFFER_ADOPTION, offer);
        }
        commit(job, req);

    } else if (adoptionResult == SchedulingManager::REJECT) {
        
        // Job request was rejected
        if (req.requestedNodeIndex == 0 && has(req.jobId) && get(req.jobId).getJobTree().isRoot()) {
            // I have the dormant root of this request, but cannot adopt right now:
            // defer until I can (e.g., until a made commitment can be broken)
            LOG(V4_VVER, "Defer pending root reactivation %s\n", req.toStr().c_str());
            _req_mgr.setPendingRootReactivationRequest(std::move(req));
        } else if (mode == SchedulingManager::TARGETED_REJOIN) {
            // Send explicit rejection message
            OneshotJobRequestRejection rej(req, _job_registry.hasDormantJob(req.jobId));
            LOG_ADD_DEST(V5_DEBG, "REJECT %s myepoch=%i", source, 
                        req.toStr().c_str(), getGlobalBalancingEpoch());
            MyMpi::isend(source, MSG_REJECT_ONESHOT, rej);
        } else if (mode == SchedulingManager::NORMAL) {
            // Continue job finding procedure somewhere else
            _req_mgr.deflectJobRequest(req, source);
        }
        if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::REJECT_REQUEST);
    }
}

void SchedulingManager::handleAdoptionOffer(MessageHandle& handle) {

    JobAdoptionOffer offer = Serializable::get<JobAdoptionOffer>(handle.getRecvData());
    auto& req = offer.request;
    LOG_ADD_SRC(V4_VVER, "Adoption offer for %s", handle.source, 
                    Job::toStr(req.jobId, req.requestedNodeIndex).c_str());

    bool reject = false;
    if (!has(req.jobId)) {
        // Job is not present, so I cannot become a parent!
        reject = true;

    } else {
        // Retrieve concerned job
        Job &job = get(req.jobId);

        // Adoption offer is obsolete if it's internally obsolete or the job's scheduler declines it
        bool obsolete = isAdoptionOfferObsolete(req);
        if (!obsolete) {
            obsolete = _params.reactivationScheduling()
            && _reactivation_scheduler.hasReactivatorBlockingChild(
                job.getId(), job.getIndex(), req.requestedNodeIndex);
            if (obsolete) LOG(V3_VERB, "reactivator does not accept child\n");
        }

        // Check if node should be adopted or rejected
        if (obsolete) {
            // Obsolete request
            LOG_ADD_SRC(V3_VERB, "REJECT %s", handle.source, req.toStr().c_str());
            reject = true;

        } else {
            // Adopt the job.
            // Child will start / resume its job solvers.
            // Mark new node as one of the node's children
            auto relative = job.getJobTree().setChild(handle.source, req.requestedNodeIndex, offer.contextId);
            if (relative == JobTree::TreeRelative::NONE) assert(req.requestedNodeIndex == 0);
        }
    }

    // Answer the adoption offer
    MyMpi::isend(handle.source, MSG_ANSWER_ADOPTION_OFFER, 
        IntVec({req.jobId, req.requestedNodeIndex, reject ? 0 : 1}));

    // Triggers for reactivation-based scheduling
    if (_params.reactivationScheduling() && has(req.jobId)) {
        _reactivation_scheduler.processAdoptionOffer(handle.source, req, get(req.jobId), reject);
    }
}

void SchedulingManager::handleRejectionOfDirectedRequest(MessageHandle& handle) {

    OneshotJobRequestRejection rej = Serializable::get<OneshotJobRequestRejection>(handle.getRecvData());
    JobRequest& req = rej.request;
    LOG_ADD_SRC(V5_DEBG, "%s rejected by dormant child", handle.source, 
            Job::toStr(req.jobId, req.requestedNodeIndex).c_str());

    if (!has(req.jobId)) return;

    Job& job = get(req.jobId);
    if (_params.reactivationScheduling() && 
            _reactivation_scheduler.processRejectionOfDirectedRequest(handle.source, rej, job)) {        
        return;
    }

    if (isAdoptionOfferObsolete(req)) return;

    if (!rej.isChildStillDormant) {
        job.getJobTree().removeDormantChild(handle.source);
    }

    bool doNormalHopping = false;
    if (req.numHops > std::max(_params.jobCacheSize(), 2)) {
        // Oneshot node finding exceeded
        doNormalHopping = true;
    } else {
        // Attempt another oneshot request
        // Get dormant children without the node that just declined
        int rank = job.getJobTree().getRankOfNextDormantChild();
        if (rank < 0 || rank == handle.source) {
            // No fitting dormant children left
            doNormalHopping = true;
        } else {
            // Pick a dormant child, forward request
            req.numHops++;
            _sys_state.addLocal(SYSSTATE_NUMHOPS, 1);
            MyMpi::isend(rank, MSG_REQUEST_NODE_ONESHOT, req);
            LOG_ADD_DEST(V4_VVER, "%s : query dormant child", rank, job.toStr());
            _sys_state.addLocal(SYSSTATE_SPAWNEDREQUESTS, 1);
        }
    }

    if (doNormalHopping) {
        LOG(V4_VVER, "%s : switch to normal hops\n", job.toStr());
        req.numHops = -1;
        _req_mgr.deflectJobRequest(req, handle.source);
    }
}

void SchedulingManager::handleAnswerToAdoptionOffer(MessageHandle& handle) {

    IntVec vec = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = vec[0];
    int requestedNodeIndex = vec[1];
    bool accepted = vec[2] == 1;

    // Retrieve according job commitment
    if (!_job_registry.hasCommitment(jobId)) {
        LOG(V4_VVER, "Job commitment for #%i not present despite adoption accept msg\n", jobId);
        return;
    }
    const JobRequest& req = _job_registry.getCommitment(jobId);

    if (req.requestedNodeIndex != requestedNodeIndex || req.requestingNodeRank != handle.source) {
        // Adoption offer answer from invalid rank and/or index
        LOG_ADD_SRC(V4_VVER, "Ignore invalid adoption offer answer concerning #%i:%i\n", 
            handle.source, jobId, requestedNodeIndex);
        return;
    }

    // Retrieve job
    assert(has(jobId));
    Job& job = get(jobId);

    if (accepted) {
        // Adoption offer accepted
    
        // Check and apply (if possible) the job's current volume
        initiateVolumeUpdate(job);
        if (!job.hasCommitment()) {
            // Job shrunk: Commitment cancelled, abort job adoption
            return;
        }

        // Set new revision, request next revision as needed
        _desc_interface.updateRevisionAndDescription(job, req.revision, handle.source);

        int missingRev;
        if (job.hasDescription() && (job.hasAllDescriptionsForSolving(missingRev) || missingRev > 0)) {
            // At least the initial description is present: Begin to execute job
            if (job.getState() == SUSPENDED) {
                resume(job, req, handle.source);
            } else {
                execute(job, handle.source);
            }
        }
        
    } else {
        // Rejected
        LOG_ADD_SRC(V4_VVER, "Rejected to become %s : uncommitting", handle.source, job.toStr());
        uncommit(job, /*leaving=*/true);
    }
}

void SchedulingManager::handleIncomingJobDescription(MessageHandle& handle, bool deployNewRevision) {

    // Append revision description to job
    int jobId;
    if (!_desc_interface.handleIncomingJobDescription(handle, jobId)) return;
    if (deployNewRevision) {
        Job& job = get(jobId);
        if (!job.getJobTree().isRoot()) return;
        assert(job.getRevision() > 0);
        auto req = _req_mgr.getIncrementalRootJobRequest(jobId, job.getRevision());
        commit(job, req);
    }
    if (_reactivation_scheduler.checkResumeDeferredRoot(jobId)) {
        handleJobAfterArrivedJobDescription(jobId, handle.source);
    } else if (has(jobId) && get(jobId).getJobTree().isRoot()) {
        // This root node cannot be resumed yet
        // since its suspension protocol is not done yet!
        // Remember the id and source to resume later.
        _id_and_source_of_deferred_root_to_reactivate = {jobId, handle.source};
    }
}

void SchedulingManager::handleJobAfterArrivedJobDescription(int jobId, int source) {

    // If job has not started yet, execute it now IF the description is complete
    Job& job = get(jobId);
    if (_job_registry.hasCommitment(jobId)) {
        {
            const auto& req = _job_registry.getCommitment(jobId);
            _desc_interface.updateRevisionAndDescription(job, req.revision, source);
        }
        int missingRev;
        if (job.hasAllDescriptionsForSolving(missingRev)) {
            execute(job, source);
            initiateVolumeUpdate(job);
        }
    }
    
    if (job.getState() == ACTIVE)
        _desc_interface.queryNextRevisionIfNeeded(job, source);
}

void SchedulingManager::handleQueryForExplicitVolumeUpdate(MessageHandle& handle) {

    IntVec payload = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = payload[0];

    // Unknown job? -- ignore.
    if (!has(jobId)) return;

    Job& job = get(jobId);
    int volume = job.getVolume();
    
    // Volume is unknown right now? Query parent recursively. 
    // (Answer will flood back to the entire subtree)
    if (job.getState() == ACTIVE && volume == 0) {
        assert(!job.getJobTree().isRoot());
        MyMpi::isendCopy(job.getJobTree().getParentNodeRank(), MSG_QUERY_VOLUME, handle.getRecvData());
        return;
    }

    // Send response
    IntVec response({jobId, volume, getGlobalBalancingEpoch()});
    LOG_ADD_DEST(V4_VVER, "Answer #%i volume query with v=%i", handle.source, jobId, volume);
    MyMpi::isend(handle.source, MSG_NOTIFY_VOLUME_UPDATE, response);
}

void SchedulingManager::handleExplicitVolumeUpdate(MessageHandle& handle) {

    IntVec recv = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = recv[0];
    int volume = recv[1];
    int balancingEpoch = recv[2];
    if (!has(jobId)) {
        LOG(V1_WARN, "[WARN] Volume update for unknown #%i\n", jobId);
        return;
    }

    // Update volume assignment in job instance (and its children)
    updateVolume(jobId, volume, balancingEpoch, 0);
}

void SchedulingManager::handleLeavingChild(MessageHandle& handle) {

    // Retrieve job
    IntVec recv = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = recv.data[0];
    int index = recv.data[1];
    int rootRank = recv.data[2];

    if (!has(jobId)) {
        MyMpi::isend(rootRank, MSG_NOTIFY_NODE_LEAVING_JOB, handle.moveRecvData());
        return;
    }
    Job& job = get(jobId);

    // Prune away the respective child if necessary
    auto pruned = job.getJobTree().prune(handle.source, index);

    // If necessary, find replacement
    if (pruned != JobTree::TreeRelative::NONE && index < job.getVolume()) {
        LOG(V4_VVER, "%s : look for replacement for %s\n", job.toStr(), Job::toStr(jobId, index).c_str());
        _req_mgr.spawnJobRequest(job, pruned==JobTree::LEFT_CHILD, getGlobalBalancingEpoch());
    }

    // Initiate communication if the job now became willing to communicate
    job.communicate();
}

void SchedulingManager::handleJobInterruption(MessageHandle& handle) {

    IntVec vec = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = vec[0];
    int rev = vec[1];
    JobInterruptReason reason = static_cast<JobInterruptReason>(vec[2]);

    // if we are dealing with an interruption of some revision of a (possibly) incremental job ...
    if (handle.tag == MSG_INTERRUPT && (!has(jobId) || get(jobId).isIncremental()) &&
            (!has(jobId) || get(jobId).getState() != ACTIVE || get(jobId).getRevision() < rev)) {
        // ... defer the interruption message until the job is present and ACTIVE in that revision.
        _job_execution_hooks[jobId].push_back([&, h = std::move(handle)]() mutable {
            LOG(V4_VVER, "#%i post-exec hook : interrupt\n", Serializable::get<IntVec>(h.getRecvData())[0]);
            handleJobInterruption(h);
        });
        return;
    }
    if (!has(jobId)) return;
    auto& job = get(jobId);
    if (rev >= 0 && job.getRevision() > rev) {
        LOG(V3_VERB, "#%i interrupt concerns old revision %i (rev. %i now)\n",
            jobId, rev, job.getRevision());
        return;
    }
    LOG(V4_VVER, "Acknowledge #%i interrupt\n", jobId);
    // Information should be sent to the client only if this process is the job's root
    // and if it's either a one-shot job or the interruption has been an explicit event
    // (i.e., due to a hit limit or a user interruption and not due to normal termination).
    if (job.getJobTree().isRoot() && reason != SILENT_YIELD
            && (!job.isIncremental() || reason == USER || reason == LIMIT)) {
        // Forward information on aborted job to client
        // Starts with sfixed number of metadata ints.
        assert(vec.data.size() == INTERRUPT_METADATA_SIZE);
        // Plus optionally an appended feedback vector by the job (containing for example collected units)
        auto feedback = job.getInterruptFeedback();
        // Hacky warning & fallback because I don't want to touch these piping edge cases
        const int ps = _params.pipeSolutions();
        if (!feedback.empty() && (ps == MALLOB_PIPE_SOLUTIONS_ALL || (ps == MALLOB_PIPE_SOLUTIONS_LARGE && feedback.size() > 65536))) {
            LOG(V1_WARN, "[WARN] #%i : dropping %lu ints of interrupt feedback, would be piped without listener (-ps=%i)\n", jobId, feedback.size(), ps);
            feedback.clear();
        }
        vec.data.insert(vec.data.end(), feedback.begin(), feedback.end());
        MyMpi::isend(job.getJobTree().getParentNodeRank(),
            MSG_NOTIFY_CLIENT_JOB_ABORTING, vec); //start of vec is the same as handle.moveRecvData()
        LOG(V4_VVER, "#%i sent feedback of interrupt to client\n", jobId);
    }

    if (job.isIncremental()) {
        interruptJob(jobId, rev, /*terminate=*/false, /*reckless=*/false);
    } else {
        interruptJob(jobId, rev, /*terminate=*/true, /*reckless=*/true);
    }
}

void SchedulingManager::handleIncrementalJobFinished(MessageHandle& handle) {
    int jobId = Serializable::get<int>(handle.getRecvData());

    auto [defId, defSource] = _id_and_source_of_deferred_root_to_reactivate;
    if (defId == jobId) {
        // This is still a deferred root! Accordingly defer the interruption until the root is re-initialized.
        _job_execution_hooks[jobId].push_back([&, h = std::move(handle)]() mutable {
            handleIncrementalJobFinished(h);
        });
        return;
    }

    if (has(jobId)) {
        LOG(V3_VERB, "Incremental job %s done\n", get(jobId).toStr());
        IntPair idRev = Serializable::get<IntPair>(handle.getRecvData());
        interruptJob(idRev.first, idRev.second, /*terminate=*/true, /*reckless=*/false);
    }
}

void SchedulingManager::handleApplicationMessage(MessageHandle& handle) {
    
    // Deserialize job-specific message
    JobMessage msg = Serializable::get<JobMessage>(handle.getRecvData());
    _job_registry.processAppMessage(handle.source, handle.tag, msg);
}

void SchedulingManager::handleJobResultFound(MessageHandle& handle) {

    // Retrieve job
    IntVec res = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = res[0];
    int revision = res[1];

    // Is the job result invalid or obsolete?
    bool obsolete = false;
    if (!has(jobId) || !get(jobId).getJobTree().isRoot()) {
        obsolete = true;
        LOG(V1_WARN, "[WARN] Invalid adressee for job result of #%i\n", jobId);
    } else if (get(jobId).getRevision() > revision || get(jobId).getState() != ACTIVE) {
        obsolete = true;
        LOG_ADD_SRC(V4_VVER, "Discard obsolete result for job #%i rev. %i", handle.source, jobId, revision);
    }
    if (obsolete) {
        MyMpi::isendCopy(handle.source, MSG_NOTIFY_RESULT_OBSOLETE, handle.getRecvData());
        return;
    }
    
    LOG_ADD_SRC(V3_VERB, "#%i rev. %i solved", handle.source, jobId, revision);
    auto& job = get(jobId);
    job.setRevisionSolved(revision);

    // Notify client
    int clientRank = job.getDescription().getClientRank();
    LOG_ADD_DEST(V4_VVER, "%s : inform client job is done", clientRank, job.toStr());
    job.updateVolumeAndUsedCpu(job.getVolume());
    JobStatistics stats;
    stats.jobId = jobId;
    stats.revision = revision;
    stats.successfulRank = handle.source;
    stats.usedWallclockSeconds = job.getAgeSinceActivation();
    stats.usedCpuSeconds = job.getUsedCpuSeconds();
    stats.latencyOf1stVolumeUpdate = job.getLatencyOfFirstVolumeUpdate();

    // Send "Job done!" with statistics to client
    MyMpi::isend(clientRank, MSG_NOTIFY_JOB_DONE, stats);

    // Terminate job and propagate termination message
    if (get(jobId).getDescription().isIncremental()) {
        // Need to re-build the handle to feature the job ID 
        // and whether interruption came from the user (it didn't)
        std::vector<int> dataInts {jobId, revision, JobInterruptReason::DONE};
        std::vector<uint8_t> data(3*sizeof(int));
        memcpy(data.data(), dataInts.data(), 3*sizeof(int));
        handle.setReceive(std::move(data));
        handle.tag = MSG_INTERRUPT;
        handleJobInterruption(handle);
    } else {
        IntPair idRev = Serializable::get<IntPair>(handle.getRecvData());
        interruptJob(idRev.first, idRev.second, /*terminate=*/true, /*reckless=*/false);
    }
}

void SchedulingManager::handleQueryForJobResult(MessageHandle& handle) {

    // Receive acknowledgement that the client received the advertised result size
    // and wishes to receive the full job result
    JobStatistics stats; stats.deserialize(handle.getRecvData());
    int jobId = stats.jobId;
    LOG_ADD_DEST(V3_VERB, "Send result of #%i rev. %i to client", handle.source, jobId, stats.revision);
    MyMpi::isend(handle.source, MSG_SEND_JOB_RESULT, _result_store.retrieveSerialization(jobId, stats.revision));
}

void SchedulingManager::handleObsoleteJobResult(MessageHandle& handle) {

    IntVec res = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = res[0];
    int revision = res[1];
    LOG_ADD_SRC(V4_VVER, "job result for #%i rev. %i unwanted", handle.source, jobId, revision);
    _result_store.discard(jobId, revision);
}

void SchedulingManager::handleJobReleasedFromWaitingForReactivation(MessageHandle& handle) {
    IntVec vec = Serializable::get<IntVec>(handle.getRecvData());
    int jobId = vec[0];
    int index = vec[1];
    int epoch = vec[2];
    if (has(jobId) && 
            (get(jobId).getState() != INACTIVE || get(jobId).hasCommitment())) {
        // Job present: release this worker from waiting for that job
        get(jobId).getJobTree().stopWaitingForReactivation(epoch);
        if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::STOP_WAIT_FOR_REACTIVATION);
    } else {
        // Job not present any more: Let sender know
        MyMpi::isend(handle.source, MSG_SCHED_NODE_FREED, 
            IntVec({jobId, MyMpi::rank(MPI_COMM_WORLD), index, epoch}));
    }
}

void SchedulingManager::handleClientDirectiveForJobTreeRoot(MessageHandle& handle) {
    ClientDirective dir = Serializable::get<ClientDirective>(handle.getRecvData());
    if (dir.type == ClientDirective::NONE || !has(dir.jobId)) return;

    Job& job = get(dir.jobId);
    if (!job.getJobTree().isRoot()) {
        LOG(V1_WARN, "[WARN] Non-root worker %s received client directive\n", job.toStr());
        return;
    }

    if (dir.type == ClientDirective::SHRINK) {
        job.applyShrinkDirective(dir.getDataAsFloat());
        LOG(V4_VVER, "%s received shrink directive (time span %.3f)\n", job.toStr(), dir.getDataAsFloat());
    }
}




bool SchedulingManager::isRequestObsolete(const JobRequest& req) {

    // Requests for a job root never become obsolete
    if (req.requestedNodeIndex == 0) return false;

    if (req.balancingEpoch < getGlobalBalancingEpoch()) {
        // Request from a past balancing epoch
        LOG(V4_VVER, "%s : past epoch\n", req.toStr().c_str());
        return true;
    }

    if (!has(req.jobId)) return false;

    Job& job = get(req.jobId);
    if (job.getState() == ACTIVE) {
        // Does this node KNOW that the request is already completed?
        if (req.requestedNodeIndex == job.getIndex()
        || (job.getJobTree().hasLeftChild() && req.requestedNodeIndex == job.getJobTree().getLeftChildIndex())
        || (job.getJobTree().hasRightChild() && req.requestedNodeIndex == job.getJobTree().getRightChildIndex())) {
            // Request already completed!
            LOG(V4_VVER, "%s : already completed\n", req.toStr().c_str());
            return true;
        }
    }
    return false;
}

bool SchedulingManager::isAdoptionOfferObsolete(const JobRequest& req, bool alreadyAccepted) {

    // Requests for a job root never become obsolete
    if (req.requestedNodeIndex == 0) return false;

    if (!has(req.jobId)) {
        // Job not known anymore: obsolete
        LOG(V4_VVER, "%s : job unknown\n", req.toStr().c_str());
        return true;
    }

    Job& job = get(req.jobId);
    if (job.getState() != ACTIVE && !_job_registry.hasCommitment(req.jobId)) {
        // Job is not active
        LOG(V4_VVER, "%s : job inactive (%s)\n", req.toStr().c_str(), job.jobStateToStr());
        return true;
    }
    if (req.requestedNodeIndex != job.getJobTree().getLeftChildIndex() 
            && req.requestedNodeIndex != job.getJobTree().getRightChildIndex()) {
        // Requested node index is not a valid child index for this job
        LOG(V4_VVER, "%s : not a valid child index (any more)\n", job.toStr());
        return true;
    }
    if (req.revision < job.getRevision()) {
        // Job was updated in the meantime
        LOG(V4_VVER, "%s : rev. %i not up to date\n", req.toStr().c_str(), req.revision);
        return true;
    }
    if (alreadyAccepted) {
        return false;
    }
    if (req.requestedNodeIndex == job.getJobTree().getLeftChildIndex() && job.getJobTree().hasLeftChild()) {
        // Job already has a left child
        LOG(V4_VVER, "%s : already has left child\n", req.toStr().c_str());
        return true;

    }
    if (req.requestedNodeIndex == job.getJobTree().getRightChildIndex() && job.getJobTree().hasRightChild()) {
        // Job already has a right child
        LOG(V4_VVER, "%s : already has right child\n", req.toStr().c_str());
        return true;
    }
    return false;
}

void SchedulingManager::leaveJobTree(Job& job, bool notifyParent) {

    LOG(V3_VERB, "%s shrinking\n", job.toStr());
    if (job.getState() == ACTIVE) {
        suspend(job);
    } else {
        uncommit(job, /*leaving=*/true);
    }
    if (notifyParent) {
        // Send explicit leaving message if not doing reactivation-based scheduling
        MyMpi::isend(job.getJobTree().getParentNodeRank(), MSG_NOTIFY_NODE_LEAVING_JOB, 
            IntVec({job.getId(), job.getIndex(), job.getJobTree().getRootNodeRank()}));
    }
}

void SchedulingManager::initiateVolumeUpdate(Job& job) {
    
    int jobId = job.getId();
    if (_params.explicitVolumeUpdates()) {
        // Volume updates are propagated explicitly
        if (job.getJobTree().isRoot()) {
            // Root worker: update volume (to trigger growth if desired)
            if (job.getVolume() > 1) updateVolume(jobId, job.getVolume(), getGlobalBalancingEpoch(), 0);
        } else {
            // Non-root worker: query parent for the volume of this job
            IntVec payload({jobId});
            MyMpi::isend(job.getJobTree().getParentNodeRank(), MSG_QUERY_VOLUME, payload);
        }
    } else {
        // Volume updates are recognized by each job node independently
        if (getGlobalBalancingEpoch() < job.getBalancingEpochOfLastCommitment()) {
            // Balancing epoch which caused this job node is not present yet
            return;
        }
        // Apply current volume
        if (_balancer.hasVolume(jobId)) {
            updateVolume(jobId, _balancer.getVolume(jobId), getGlobalBalancingEpoch(), 0);
        }
    }
}

void SchedulingManager::updateVolume(int jobId, int volume, int balancingEpoch, float eventLatency) {

    // If the job is not in the database, there might be a root request to activate 
    if (!has(jobId)) {
        _req_mgr.tryActivateRootRequest(jobId);
        return;
    }

    Job &job = get(jobId);
    int thisIndex = job.getIndex();
    int prevVolume = job.getVolume();
    auto& tree = job.getJobTree();

    // Print out volume update with a certain verbosity
#define LOG_VOL_UPDATE(verb) LOG(verb, "%s : update v=%i epoch=%i lastreqsepoch=%i evlat=%.5f\n", \
job.toStr(), volume, balancingEpoch, tree.getBalancingEpochOfLastRequests(), eventLatency);
    if (job.getState() == ACTIVE && prevVolume != volume && thisIndex == 0) {
        LOG_VOL_UPDATE(V3_VERB)
    } else if (job.getState() == ACTIVE) {
        LOG_VOL_UPDATE(V4_VVER)
    } else {
        LOG_VOL_UPDATE(V5_DEBG)
    }
#undef LOG_VOL_UPDATE

    // Apply volume update to local job structure
    job.updateJobBalancingEpoch(balancingEpoch);
    job.updateVolumeAndUsedCpu(volume);
    tree.stopWaitingForReactivation(balancingEpoch-1);
    
    if (job.getState() == ACTIVE || job.hasCommitment()) {

        // Root of a job updated for the 1st time
        if (tree.isRoot()) {
            if (tree.getBalancingEpochOfLastRequests() == -1) {
                // Job's volume is updated for the first time
                job.setTimeOfFirstVolumeUpdate(Timer::elapsedSeconds());
            }
        }
        
        // Apply volume update to the job's local scheduler
        if (_params.reactivationScheduling()) {
            _reactivation_scheduler.processBalancingUpdate(jobId, job.getIndex(), balancingEpoch, 
                volume, tree.hasLeftChild(), tree.hasRightChild());
        }

        // Handle child relationships with respect to the new volume
        propagateVolumeUpdate(job, volume, balancingEpoch);

        // Update balancing epoch
        tree.setBalancingEpochOfLastRequests(balancingEpoch);
        
        // Shrink (and pause solving) yourself, if necessary
        if (thisIndex > 0 && thisIndex >= volume) {
            leaveJobTree(job, /*notifyParent=*/!_params.reactivationScheduling());
        }

    } else if (job.getState() == SUSPENDED) {
        
        bool wasWaiting = tree.isWaitingForReactivation();
        // If the volume WAS and IS larger than my index and I WAS waiting,
        // then I will KEEP waiting.
        if (job.getIndex() < prevVolume && job.getIndex() < volume && wasWaiting) {
            tree.setWaitingForReactivation(balancingEpoch);
        }
        // If the volume WASN'T but now IS larger than my index,
        // then I will START waiting
        if (job.getIndex() >= prevVolume && job.getIndex() < volume) {
            tree.setWaitingForReactivation(balancingEpoch);
        }
    }
}

void SchedulingManager::propagateVolumeUpdate(Job& job, int volume, int balancingEpoch) {

    // Prepare volume update to propagate down the job tree
    int jobId = job.getId();
    auto& tree = job.getJobTree();
    IntVec payload{jobId, volume, balancingEpoch};

    // Handle existing and potential children
    struct ChildPosition {bool has; int rank; int index; bool left;};
    std::vector<ChildPosition> children{
        {tree.hasLeftChild(), tree.getLeftChildIndex(), tree.getLeftChildNodeRank(), true},
        {tree.hasRightChild(), tree.getRightChildIndex(), tree.getRightChildNodeRank(), false}
    };
    for (auto [has, index, rank, left] : children) {
        if (has) {
            if (_params.explicitVolumeUpdates()) {
                // Propagate volume update
                MyMpi::isend(rank, MSG_NOTIFY_VOLUME_UPDATE, payload);
            }
            if (_params.reactivationScheduling() && index >= volume) {
                // Child leaves
                tree.prune(rank, index);
            }
        } else {
            if (index < volume 
                    && tree.getBalancingEpochOfLastRequests() < balancingEpoch) {
                if (!tree.isRoot() && _job_registry.hasDormantRoot()) {
                    // Becoming an inner node is not acceptable
                    // because then the dormant root cannot be restarted seamlessly
                    LOG(V4_VVER, "%s cannot grow due to dormant root\n", job.toStr());
                    leaveJobTree(job, /*notifyParent=*/true);
                    break;
                }
                if (!_params.reactivationScheduling()) {
                    // Try to grow immediately
                    _req_mgr.spawnJobRequest(job, left, balancingEpoch);
                }
            } else {
                // Job does not want to grow - any more (?) - so unset any previous desire
                if (left) tree.unsetDesireLeft();
                else tree.unsetDesireRight();
                _req_mgr.onNoRequestEmitted(job, left);
            }
        }
    }
}

void SchedulingManager::commit(Job& job, JobRequest& req) {

    LOG(V3_VERB, "COMMIT %s -> #%i:%i\n", job.toStr(), req.jobId, req.requestedNodeIndex);
    job.commit(req);

    // Forward discard callback from the one "commitment" job request
    // to *two* requests (representing potential children) within the Job instance
    req.dismissMultiplicityData();
    if (req.multiplicity > 1) {
        LOG(V4_VVER, "store request to multiply: %s\n", req.toStr().c_str());
        {
            JobRequest reqLeft(req);
            _req_mgr.installDiscardCallback(reqLeft, RequestManager::LEFT);
            job.storeRequestToMultiply(std::move(reqLeft), /*left=*/true);
        }
        {
            JobRequest reqRight(req);
            _req_mgr.installDiscardCallback(reqRight, RequestManager::RIGHT);
            job.storeRequestToMultiply(std::move(reqRight), /*left=*/false);
        }
    }
    
    _job_registry.setCommitted();

    // Subscribe for volume updates for this job, even if the job is not active yet
    // Also reserves a PE of space for this job in case this is a root node
    preregisterJobInBalancer(job);

    if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::COMMIT_JOB);

    if (_params.reactivationScheduling()) {
        _reactivation_scheduler.initializeReactivator(req, job);
    }

    // For root nodes of incremental jobs, remember the job request
    // to later instantiate it when a new revision is deployed
    if (job.getJobTree().isRoot() && req.revision == 0 && job.isIncremental()) {
        _req_mgr.putIncrementalRootJobTemplate(req);
    }
}

JobRequest SchedulingManager::uncommit(Job& job, bool leaving) {
    if (!job.hasCommitment()) return JobRequest();
    LOG(V3_VERB, "UNCOMMIT %s\n", job.toStr());
    
    auto optReq = job.uncommit();
    assert(optReq.has_value());

    _job_registry.unsetCommitted();
    if (leaving) {
        if (_req_matcher) _req_matcher->setStatusDirty(RequestMatcher::UNCOMMIT_JOB_LEAVING);
        unregisterJobFromBalancer(job);
        _reactivation_scheduler.suspendReactivator(job);
        LOG(V4_VVER, "destruct request(s) to multiply\n");
        job.getRequestToMultiply(/*left=*/true).reset();
        job.getRequestToMultiply(/*left=*/false).reset();
    }
    return optReq.value();
}

SchedulingManager::AdoptionResult SchedulingManager::tryAdopt(JobRequest& req, JobRequestMode mode, int sender) {
    
    // Already have another commitment?
    if (_job_registry.committed()) {
        return REJECT;
    }

    // Does this node have a dormant root which is NOT this job?
    if (_job_registry.hasDormantRoot() && (
        !has(req.jobId)
        || !get(req.jobId).getJobTree().isRoot() 
        || get(req.jobId).getState() != SUSPENDED
    )) {
        LOG(V4_VVER, "Reject %s : dormant root present\n", req.toStr().c_str());
        return REJECT;
    }

    if (req.requestedNodeIndex > 0 && _reactivation_scheduler.isCommitBlocked(req.jobId, req.requestedNodeIndex)) {
        LOG(V1_WARN, "%s : still have an active scheduler of this node!\n", req.toStr().c_str());
        return REJECT;
    }

    bool isThisDormantRoot = has(req.jobId) && get(req.jobId).getJobTree().isRoot();
    if (isThisDormantRoot) {
        if (req.requestedNodeIndex > 0) {
            // Explicitly avoid to adopt a non-root node of the job of which I have a dormant root
            // (commit would overwrite job index!)
            return REJECT;
        }
    } else {
        if (_job_registry.hasDormantRoot() && req.requestedNodeIndex == 0) {
            // Cannot adopt a root node while there is still another dormant root here
            return REJECT;
        }
    }

    // Is node idle and not committed to another job?
    if (!_job_registry.isBusyOrCommitted()) {
        if (mode != TARGETED_REJOIN) return ADOPT;
        // Oneshot request: Job must be present and suspended
        else if (_job_registry.hasDormantJob(req.jobId)) {
            return ADOPT;
        } else {
            return REJECT;
        }
    }
    // -- node is busy in some form

    // Request for a root node:
    // Possibly adopt the job while dismissing the active job
    if (req.requestedNodeIndex == 0 && req.revision == 0 && !_params.reactivationScheduling()) {

        // Adoption only works if this node does not yet compute for that job
        if (!has(req.jobId) || get(req.jobId).getState() != ACTIVE) {

            // Current job must be a non-root leaf node
            Job& job = _job_registry.getActive();
            if (job.getState() == ACTIVE && !job.getJobTree().isRoot() && job.getJobTree().isLeaf()) {
                
                // Inform parent node of the original job  
                LOG(V4_VVER, "Suspend %s ...\n", job.toStr());
                LOG(V4_VVER, "... to adopt starving %s\n", 
                                Job::toStr(req.jobId, req.requestedNodeIndex).c_str());
                leaveJobTree(job, /*notifyParent=*/true);
                return ADOPT;
            }
        }

        // Adoption did not work out: Defer the request if a certain #hops is reached
        if (req.numHops > 0 && req.numHops % std::max(32, MyMpi::size(_comm)) == 0) {
            _req_mgr.defer(std::move(req), sender);
            return DEFER;
        }
    }

    return REJECT;
}

void SchedulingManager::resume(Job& job, const JobRequest& req, int source) {

    // Remove commitment
    uncommit(job, /*leaving=*/false);

    // Already has job description: Directly resume job (if not terminated yet)
    job.updateJobTree(req.requestedNodeIndex, req.rootRank, req.rootContextId, 
        req.requestingNodeRank, req.requestingNodeContextId);
    setLoad(1, req.jobId);
    LOG_ADD_SRC(V3_VERB, "RESUME %s", source, 
                Job::toStr(req.jobId, req.requestedNodeIndex).c_str());
    job.resume();

    int demand = job.getDemand();
    _balancer.onActivate(job, demand);
    job.setLastDemand(demand);
}

void SchedulingManager::suspend(Job& job) {
    assert(job.getState() == ACTIVE);
    // Suspend (and possibly erase) job scheduler
    _reactivation_scheduler.suspendReactivator(job);    
    job.suspend();
    setLoad(0, job.getId());
    LOG(V3_VERB, "SUSPEND %s\n", job.toStr());
    _balancer.onSuspend(job);
}

void SchedulingManager::terminate(Job& job) {

    int jobId = job.getId();
    bool wasTerminatedBefore = job.getState() == JobState::PAST;
    if (_job_registry.hasActiveJob() && _job_registry.getActive().getId() == jobId) {
        setLoad(0, jobId);
    }

    job.terminate();
    if (job.hasCommitment()) uncommit(job, /*leaving=*/true);
    if (!wasTerminatedBefore) _balancer.onTerminate(job);

    LOG(V4_VVER, "Forget %s\n", job.toStr());
    eraseJobAndQueueForDeletion(job);
}

void SchedulingManager::interruptJob(int jobId, int revision, bool doTerminate, bool reckless) {

    int msgTag;
    if (doTerminate && reckless) msgTag = MSG_NOTIFY_JOB_ABORTING;
    else if (doTerminate) msgTag = MSG_NOTIFY_JOB_TERMINATING;
    else msgTag = MSG_INTERRUPT;
    LOG(V4_VVER, "Interrupt msg for #%i - term=%i reckl=%i\n", jobId, doTerminate?1:0, reckless?1:0);

    if (doTerminate && _orphaned_child_nodes.count(jobId)) {
        // We are terminating a job for which we know some orphaned child nodes:
        // Forward the termination message to them
        for (int rank : _orphaned_child_nodes.at(jobId)) {
            if (rank == MyMpi::rank(MPI_COMM_WORLD) || rank < 0) continue;
            MyMpi::isend(rank, msgTag, IntVec({jobId, revision, JobInterruptReason::DONE}));
            LOG_ADD_DEST(V4_VVER, "Propagate termination of #%i ...", rank, jobId);
        }
        _orphaned_child_nodes.erase(jobId);
    }

    if (_id_and_source_of_deferred_root_to_reactivate.first == jobId) {
        // Has deferred root of this job. This is not the right place to interrupt or terminate it.
        return;
    }

    if (!has(jobId)) return;
    Job& job = get(jobId);

    // Avoid ping-pong of an old interruption signal back to the root for the next revision
    if (!doTerminate && revision >= 0 && revision < job.getRevision()) {
        LOG(V4_VVER, "Interruption of %s : old revision %i (now %i)\n", job.toStr(), revision, job.getRevision());
        return;
    }

    // Ignore if this job node is already in the goal state
    // (also implying that it already forwarded such a request downwards if necessary)
    if (!doTerminate && !job.hasCommitment() && (job.getState() == SUSPENDED || job.getState() == INACTIVE)) 
        return;

    // Propagate message down the job tree
    auto destinations = job.getJobTree().getPastChildren();
    if (job.getJobTree().hasLeftChild()) destinations.insert(job.getJobTree().getLeftChildNodeRank());
    if (job.getJobTree().hasRightChild()) destinations.insert(job.getJobTree().getRightChildNodeRank());
    for (auto childRank : destinations) {
        if (childRank < 0) continue;
        MyMpi::isend(childRank, msgTag, IntVec({jobId, revision, JobInterruptReason::DONE}));
        LOG_ADD_DEST(V4_VVER, "Propagate interruption of %s ...", childRank, job.toStr());
    }
    if (doTerminate) job.getJobTree().getPastChildren().clear();

    // Uncommit job if committed
    if (job.hasCommitment()) uncommit(job, /*leaving=*/true);

    // Suspend or terminate the job
    if (doTerminate) terminate(job);
    else if (job.getState() == ACTIVE) suspend(job);
}

void SchedulingManager::tryAdoptPendingRootActivationRequest() {
    auto optHandle = _req_mgr.tryGetPendingRootActivationRequest();
    if (optHandle) {
        handleIncomingJobRequest(optHandle.value(), SchedulingManager::NORMAL);
    }
}

void SchedulingManager::forgetOldJobs() {
    _reactivation_scheduler.forgetInactives();
    auto jobsToForget = _job_registry.findJobsToForget();
    // Perform forgetting of jobs
    for (int jobId : jobsToForget) eraseJobAndQueueForDeletion(get(jobId));
}

void SchedulingManager::eraseJobAndQueueForDeletion(Job& job) {
    LOG(V4_VVER, "FORGET %s\n", job.toStr());
    if (job.getState() != PAST) {
        job.terminate();
        // We need to remember the job's past child nodes.
        // If the job itself gets terminated later on, we need to be able
        // to forward the termination message to them.
        LOG(V4_VVER, "keeping %i orphaned children of #%i\n", job.getJobTree().getPastChildren().size(), job.getId());
        _orphaned_child_nodes[job.getId()].insert(job.getJobTree().getPastChildren().begin(), job.getJobTree().getPastChildren().end());
    }
    assert(job.getState() == PAST);
    _job_registry.erase(&job);
}

bool SchedulingManager::has(int id) const {return _job_registry.has(id);}
Job& SchedulingManager::get(int id) const {return _job_registry.get(id);}
void SchedulingManager::setLoad(int load, int jobId) {
    _job_registry.setLoad(load, jobId);
    if (load == 0 && _req_matcher) _req_matcher->setStatusDirty(RequestMatcher::BECOME_IDLE);
}

int SchedulingManager::getGlobalBalancingEpoch() const {
    return _balancer.getGlobalEpoch();
}

void SchedulingManager::triggerMemoryPanic() {
    // Aggressively remove inactive cached jobs
    _job_registry.setMemoryPanic(true);
    forgetOldJobs();
    _job_registry.setMemoryPanic(false);
    // Trigger memory panic in the active job
    if (_job_registry.hasActiveJob()) _job_registry.getActive().appl_memoryPanic();
}

SchedulingManager::~SchedulingManager() {

    // Suspend current job (if applicable) to compute last slice of busy time
    if (_job_registry.hasActiveJob()) 
        setLoad(0, _job_registry.getActive().getId());

    // Setup a watchdog to get feedback on hanging destructors
    Watchdog watchdog(/*enabled=*/_params.watchdog(), /*checkIntervMillis=*/300, false);
    watchdog.setWarningPeriod(1100);
    watchdog.setAbortPeriod(60*1000);
    
    // Forget each job, move raw pointer to destruct queue
    for (int jobId : _job_registry.collectAllJobs()) {
        eraseJobAndQueueForDeletion(get(jobId));
        watchdog.reset();
    }
    // For the corner case where a new job gets created during the below loop,
    // we allow the job registry to clean it up immediately regardless of the
    // job cache size and the job's age.
    _job_registry.setTerminating();

    // Empty destruct queue into garbage for janitor to clean up.
    // We also need to make sure that any remaining open sends
    // and fragmented receives are completed before returning
    // (otherwise we might prevent another node from terminating).
    auto& q = MyMpi::getMessageQueue();
    while (_job_registry.hasJobsLeftToDelete() || q.hasOpenSends() || q.hasOpenRecvFragments()) {
        q.advance();
        checkOldJobs();
        forgetOldJobs();
        //_janitor_cond_var.notify(); // TODO needed?
        watchdog.reset();
        usleep(1*1000); // 1 ms
    }
    LOG(V4_VVER, "all jobs deleted\n");
}
