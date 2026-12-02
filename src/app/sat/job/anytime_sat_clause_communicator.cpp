
#include "anytime_sat_clause_communicator.hpp"

#include <assert.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include <utility>

#include "app/sat/data/clause_metadata.hpp"
#include "app/sat/job/historic_clause_storage.hpp"
#include "app/sat/job/inplace_sharing_aggregation.hpp"
#include "app/sat/job/inter_job_clause_sharer.hpp"
#include "app/sat/sharing/buffer/buffer_builder.hpp"
#include "app/sat/sharing/buffer/buffer_reducer.hpp"
#include "comm/job_tree_snapshot.hpp"
#include "comm/msgtags.h"
#include "data/app_configuration.hpp"
#include "data/job_transfer.hpp"
#include "util/logger.hpp"
#include "comm/mympi.hpp"
#include "clause_sharing_session.hpp"
#include "base_sat_job.hpp"
#include "app/job_tree.hpp"
#include "comm/mpi_base.hpp"
#include "data/job_state.h"
#include "util/option.hpp"
#include "util/sys/timer.hpp"

void advanceCollective(BaseSatJob* job, JobMessage& msg, int broadcastTag) {
    if (job->getJobTree().isRoot() && msg.tag != broadcastTag) {
        // Self message: Switch from reduce to broadcast
        int oldTag = msg.tag;
        msg.tag = broadcastTag;
        job->getJobTree().sendToSelf(msg);
        msg.tag = oldTag;
    } else if (msg.tag == broadcastTag) {
        // Broadcast to children
        job->getJobTree().sendToAnyChildren(msg);
    } else {
        // Reduce to parent
        job->getJobTree().sendToParent(msg);
    }
}

AnytimeSatClauseCommunicator::AnytimeSatClauseCommunicator(const Parameters& params, BaseSatJob* job, bool internalSharing) :
    _params(params), _job(job),
    _cls_history(!params.collectClauseHistory() ? nullptr :
        new HistoricClauseStorage([&]() {
            AdaptiveClauseStore::Setup setup;
            setup.maxEffectiveClauseLength = _params.strictClauseLengthLimit();
            setup.maxLbdPartitionedSize = _params.maxLbdPartitioningSize();
            setup.slotsForSumOfLengthAndLbd = _params.groupClausesByLengthLbdSum();
            setup.numLiterals = _job->getBufferLimit(MyMpi::size(MPI_COMM_WORLD), false);
            return setup;
        }(), _job)
    ),
    _cross_job_clause_sharer(_job->getDescription().getGroupId() > 0 && _job->getJobTree().isRoot() ?
        new InterJobClauseSharer(_params, job->getDescription().getGroupId(), job->getContextId(), job->toStr()) : nullptr),
    _sent_cert_unsat_ready_msg(!params.proofOutputFile.isSet() && !params.deterministicSolving()),
    _sub_incoming_crossshared_clauses(MSG_SEND_APP_DATA_TO_JOB_TREE_ROOT, [&](MessageHandle& h) {
        JobMessage msg = Serializable::get<JobMessage>(h.getRecvData());
        if (msg.jobId != _job->getId()) return;
        if (!_job->getJobTree().isRoot()) return;
        LOG(V2_INFO, "MAXSAT XXS #%i root rank received clauses (buflen=%i)\n", msg.jobId, msg.payload.size());
        _incoming_crossshared_clauses.push_back(std::move(msg.payload));
    }) {

    _time_of_last_epoch_initiation = Timer::elapsedSecondsCached();
    if (_cross_job_clause_sharer) initCrossSharer();
}

void AnytimeSatClauseCommunicator::initCrossSharer() {
    int nbOrigVars = _job->getDescription().getAppConfiguration().fixedSizeEntryToInt("__NV");
    int minVar = -1;
    if (_job->getDescription().getAppConfiguration().map.count("__XL"))
        minVar = _job->getDescription().getAppConfiguration().fixedSizeEntryToInt("__XL");
    int maxVar = -1;
    if (_job->getDescription().getAppConfiguration().map.count("__XU"))
        maxVar = _job->getDescription().getAppConfiguration().fixedSizeEntryToInt("__XU");
    _cross_job_clause_sharer->setOriginalNbVariables(nbOrigVars);
    _cross_job_clause_sharer->setAdmissibleVariableRange(minVar, maxVar);
}

void AnytimeSatClauseCommunicator::communicate() {

    if (_proof_producer) _proof_producer->advanceFileMerger();

    // inactive?
    if (!_suspended && _job->getState() != ACTIVE) {
        // suspended!
        _suspended = true;
    }
    if (_suspended) {
        if (_job->getState() == ACTIVE) _suspended = false;
    }

    // if doing certified UNSAT, advance the establishing communication
    checkCertifiedUnsatReadyMsg();

    // Advance and/or clean up current clause sharing session
    if (_current_session) {
        _current_session->advanceSharing();
        if (_current_session->isDone()) {
            _time_of_last_epoch_conclusion = Timer::elapsedSecondsCached();
            _cancelled_sessions.emplace_back(_current_session.release());
        }
    }

    // if (!_units_to_stream.empty()) {
        // assert(_job->getJobTree().isRoot());
        // IntVec msg {_job->getId()};
        // msg.data.insert(msg.data.end(), _units_to_stream.begin(), _units_to_stream.end());
        // LOG(V2_INFO, "%s Stream %lu units to client orchestrator [%i] \n", _job->toStr(), _units_to_stream.size(), _job->getJobTree().getParentNodeRank());
        // _units_to_stream.clear();
        // MyMpi::isend(_job->getJobTree().getParentNodeRank(), MSG_SEND_UNITS_TO_CLIENT_JOB, msg);
    // }

    if (_cross_sharing_session) {
        _cross_job_clause_sharer->setClauseBufferRevision(_job->getClausesRevision());
        _cross_sharing_session->advanceSharing();
        if (_cross_sharing_session->isDone()) {
            if (_job->getState() != PAST) {
                assert(_cross_job_clause_sharer->hasClausesToBroadcastInternally());
                JobMessage msg;
                msg.payload = _cross_job_clause_sharer->getClausesToBroadcastInternally();
                InplaceClauseAggregation agg(msg.payload);
                agg.maxRevision() = _job->getRevisionToReachForGroupId();
                msg.treeIndexOfDestination = msg.treeIndexOfSender = 0;
                msg.contextIdOfDestination = msg.contextIdOfSender = _job->getActorContextId();
                advanceCollective(_job, msg, MSG_BROADCAST_CLAUSES_STATELESS);
            }
            _cancelled_sessions.emplace_back(_cross_sharing_session.release());
        }
    }

    // clean up old sessions
    while (!_cancelled_sessions.empty()) {
        auto& session = *_cancelled_sessions.front();
        if (!session.isDestructible()) break;
        _cancelled_sessions.pop_front();
    }

    // If a previous sharing initiation message has been deferred,
    // try to activate it now (if no sessions are active any more)
    tryActivateDeferredSharingInitiation();

    // Distributed proof assembly methods
    if (_proof_producer) _proof_producer->advanceProofAssembly();

    if (!_cross_job_clause_sharer && _job->getDescription().getGroupId() > 0 && _job->getJobTree().isRoot()) {
        _cross_job_clause_sharer.reset(new InterJobClauseSharer(_params,
            _job->getDescription().getGroupId(), _job->getContextId(), _job->toStr()));
        initCrossSharer();

        if (_current_session) _current_session->setAdditionalClauseListener(
            [&, session = _current_session.get()](std::vector<int>& clauses) {
                if (_params.crossShareAll()) {
                    feedLocalClausesIntoCrossSharing(clauses, session);
                } else {
                    // Forward an empty set of clauses so that XTCS is still performed.
                    BufferBuilder bb(_cross_job_clause_sharer->getBufferBuilder(-1));
                    auto cls = bb.extractBuffer();
                    feedLocalClausesIntoCrossSharing(cls, session);
                }
            }
        );
    }

    // root: initiate sharing
    if (_job->getJobTree().isRoot() && tryInitiateSharing()) return;

    // Fetch result of clause history preparing a re-sharing
    if (_cls_history) {
        _cls_history->handleFinishedTasks();
    }
}

bool AnytimeSatClauseCommunicator::handle(int source, int mpiTag, JobMessage& msg) {

    if (msg.returnedToSender) {
        // Message was sent by myself but was then returned.
        // Handle individual cases.
        LOG(V1_WARN, "[WARN] %s : msg returned to sender (source %i, mpiTag %i, msg.tag %i)\n", _job->toStr(), source, mpiTag, msg.tag);

        if (msg.tag == MSG_INITIATE_CLAUSE_SHARING) {
            // Initiation of clause sharing was rejected:
            // go on without this child.
            if (_current_session) {
                _current_session->pruneChild(source);
            }
            return true;
        }
        if (msg.tag == MSG_INITIATE_CROSS_JOB_CLAUSE_SHARING) {
            if (_cross_sharing_session) {
                _cross_sharing_session->pruneChild(source);
            }
            return true;
        }

        return false;
    }

    if (handleClauseHistoryMessage(source, mpiTag, msg)) return true;
    if (handleProofProductionMessage(source, mpiTag, msg)) return true;
    if (handleClauseSharingMessage(source, mpiTag, msg)) return true;

    if (msg.tag == MSG_BROADCAST_CLAUSES_STATELESS) {
        if (_job->getState() != ACTIVE) return true;
        _job->getJobTree().sendToAnyChildren(msg);
        _job->digestSharingWithoutFilter(0, std::move(msg.payload), true);
        return true;
    }

    return false;
}

bool AnytimeSatClauseCommunicator::handleClauseHistoryMessage(int source, int mpiTag, JobMessage& msg) {
    if (msg.tag == MSG_FORWARD_HISTORIC_CLAUSES) {
        int epochEnd = msg.payload.back();
        msg.payload.pop_back();
        _cls_history->handleIncomingMissingInterval(msg.epoch, epochEnd, std::move(msg.payload));
        return true;
    }
    if (msg.tag == MSG_REQUEST_HISTORIC_CLAUSES) {
        int epochBegin = msg.payload[0];
        int epochEnd = msg.payload[1];
        _cls_history->handleRequestMissingInterval(source == _job->getJobTree().getLeftChildNodeRank(), 
            epochBegin, epochEnd);
        return true;
    }
    return false;
}

bool AnytimeSatClauseCommunicator::handleProofProductionMessage(int source, int mpiTag, JobMessage& msg) {

    if (msg.tag == MSG_NOTIFY_READY_FOR_PROOF_SAFE_SHARING) {
        _num_ready_msgs_from_children++;
        LOG(V3_VERB, "got comm ready msg (total:%i)\n", _num_ready_msgs_from_children);
        return true;
    }

    bool forwardedInitiateProofMessage = false;
    if (msg.tag == MSG_NOTIFY_UNSAT_FOUND) {
        assert(_job->getJobTree().isRoot());
        
        if (!_sent_cert_unsat_ready_msg) {
            // Job is not ready yet to reconstruct proofs.
            LOG(V2_INFO, "Deferring UNSAT notification since job is not yet ready\n");
            _msg_unsat_found = std::move(msg);
            return true;
        }

        if (_proof_producer) {
            // Obsolete message
            LOG(V2_INFO, "Obsolete UNSAT notification - already assembling a proof\n");
            return true;
        }

        // Initiate proof assembly
        msg.tag = MSG_INITIATE_PROOF_COMBINATION;
        msg.payload.push_back(_job->getGlobalNumWorkers());
        // Use *original* #threads, not adjusted #threads,
        // since proof instance IDs are assigned that way!
        msg.payload.push_back(_params.numThreadsPerProcess());
        //msg.payload.push_back(_job->getNumThreads());
        forwardedInitiateProofMessage = true;
        // vvv Advances in the next branch vvv
    }

    if (msg.tag == MSG_INITIATE_PROOF_COMBINATION) {

        // Guarantee that the proof combination is not initiated more than once
        if (_initiated_proof_assembly) return true;
        _initiated_proof_assembly = true;
        _job->setSolvingDone();

        if (_job->getJobTree().isRoot()) {
            _solving_time = _job->getAgeSinceActivation();
            LOG(V2_INFO, "TIMING solving %.3f\n", _solving_time);
        }
        LOG(V2_INFO, "Initiate proof assembly\n");

        // Propagate initialization message
        advanceCollective(_job, msg, MSG_INITIATE_PROOF_COMBINATION);  
        if (forwardedInitiateProofMessage) {
            // send the initiation message explicitly again
            // to ensure that the job is terminated properly
            _job->getJobTree().sendToSelf(msg);
        }

        if (!_proof_producer) setupProofProducer(msg);
        return true;
    }

    if (msg.tag == MSG_ALLREDUCE_PROOF_RELEVANT_CLAUSES) {
        _proof_producer->handle(source, mpiTag, msg);
        return true;
    }

    return false;
}

bool AnytimeSatClauseCommunicator::handleClauseSharingMessage(int source, int mpiTag, JobMessage& msg) {

    // Initial signal to initiate a sharing epoch
    if (msg.tag == MSG_INITIATE_CLAUSE_SHARING) {
        initiateClauseSharing(msg, source, false);
        return true;
    }
    if (msg.tag == MSG_INITIATE_CROSS_JOB_CLAUSE_SHARING) {
        initiateCrossSharing(msg, source, false);
        return true;
    }

    // Advance all-reductions
    bool success = false;
    if (_current_session) {
        success = _current_session->advanceClauseAggregation(source, mpiTag, msg)
                || _current_session->advanceFilterAggregation(source, mpiTag, msg);
    }
    if (!success && _cross_sharing_session) {
        success = _cross_sharing_session->advanceClauseAggregation(source, mpiTag, msg)
                || _cross_sharing_session->advanceFilterAggregation(source, mpiTag, msg);
    }
    return success;
}

void AnytimeSatClauseCommunicator::initiateClauseSharing(JobMessage& msg, int source, bool fromDeferredQueue) {

    const auto snapshot = _job->getJobTree().getSnapshot();

    // Non-root: reject the clause sharing initiation if you are not active right now
    // or if the initiation message expects a different tree shape than what you have
    if (snapshot.index > 0 && (_job->getState() != ACTIVE
            || snapshot.index != msg.treeIndexOfDestination
            || snapshot.parentNodeRank != source)) {
        msg.returnToSender(source, MSG_SEND_APPLICATION_MESSAGE);
        return;
    }

    // This pre-check before the next block ensures that a worker never defers a sharing session
    // where it is already involved with another role (which can happen as a race condition during a re-scheduling).
    bool waitingForSelf = (_current_session && _current_session->getEpoch() == msg.epoch);
    if (!waitingForSelf && !fromDeferredQueue && !_deferred_sharing_initiation_msgs.empty())
        for (auto& def : _deferred_sharing_initiation_msgs)
            if (def.second.epoch == msg.epoch)
                waitingForSelf = true;
    if (snapshot.index > 0 && waitingForSelf) {
        msg.returnToSender(source, MSG_SEND_APPLICATION_MESSAGE);
        return;
    }

    // defer message until all past sessions are done
    // and all earlier deferred initiation messages have been processed
    if (_current_session || (!fromDeferredQueue && !_deferred_sharing_initiation_msgs.empty())) {
        LOG(V3_VERB, "%s : deferring CS initiation\n", _job->toStr());
        _deferred_sharing_initiation_msgs.push_back({source, std::move(msg)});
        return;
    }

    // no current sessions active - can start new session
    _current_epoch = msg.epoch;
    LOG(V4_VVER, "%s : INIT COMM e=%i nc=%i\n", _job->toStr(), _current_epoch, snapshot.nbChildren);

    // extract compensation factor for this session from the message
    float compensationFactor;
    static_assert(sizeof(float) == sizeof(int));
    memcpy(&compensationFactor, msg.payload.data(), sizeof(float));
    assert(compensationFactor >= 0.1 && compensationFactor <= 10);

    _current_session.reset(
        new ClauseSharingSession(_params, _job, snapshot, _cls_history.get(), _current_epoch, compensationFactor)
    );

    if (_job->getJobTree().isRoot() && _params.returnUnitsOnInterrupt()) {
        _current_session->setUnitSinkCb([&](int unit) {
            // Always try to insert units, because we also want them at the end of the job.
            // Additionally, we can also stream them directly somewhere, e.g. the Cascading Orchestrator
            // if (_found_unit_set.insert(unit).second && _params.preprocessStreamUnits()) {
                // _units_to_stream.push_back(unit);
            // }
            _found_unit_set.insert(unit);
        });
    }

    // register listener to grab final, filtered shared clauses and share them with other jobs
    _current_session->setAdditionalClauseListener(
        [&, session = _current_session.get()](std::vector<int>& clauses) {
            if (!_cross_job_clause_sharer) return;
            while (!_incoming_crossshared_clauses.empty()) {
                auto clauseBuf = std::move(_incoming_crossshared_clauses.back());
                _incoming_crossshared_clauses.pop_back();
                if (_cross_job_clause_sharer->getLocalRank() != 0) {
                    LOG(V2_INFO, "MAXSAT XXS #%i ignoring clauses: not the root of XTCS group %i\n",
                        _job->getId(), _job->getDescription().getGroupId());
                    continue;
                }
                LOG(V2_INFO, "MAXSAT XXS #%i feeding clauses into XTCS group %i\n",
                    _job->getId(), _job->getDescription().getGroupId());
                _cross_job_clause_sharer->addInternalSharedClauses(clauseBuf);
            }
            feedLocalClausesIntoCrossSharing(clauses, session);
        }
    );

    // advance broadcast of initiation message
    msg.contextIdOfSender = snapshot.contextId;
    msg.treeIndexOfSender = snapshot.index;
    if (snapshot.leftChildContextId != 0) {
        msg.contextIdOfDestination = snapshot.leftChildContextId;
        msg.treeIndexOfDestination = snapshot.leftChildIndex;
        MyMpi::isend(snapshot.leftChildNodeRank, MSG_SEND_APPLICATION_MESSAGE, msg);
    }
    if (snapshot.rightChildContextId != 0) {
        msg.contextIdOfDestination = snapshot.rightChildContextId;
        msg.treeIndexOfDestination = snapshot.rightChildIndex;
        MyMpi::isend(snapshot.rightChildNodeRank, MSG_SEND_APPLICATION_MESSAGE, msg);
    }
}

void AnytimeSatClauseCommunicator::feedLocalClausesIntoCrossSharing(std::vector<int>& clauses, ClauseSharingSession* session) {
    if (session)
        _cross_job_clause_sharer->updateBestFoundSolutionCost(session->getBestFoundSolutionCost());
    if (!_params.crossJobCommunication()) return;
    _cross_job_clause_sharer->addInternalSharedClauses(clauses);
    auto& comm = _job->getGroupComm();
    if (comm.getCommSize() > 1 && comm.getMyLocalRank() == 0 && _job->getState() == ACTIVE) {
        // build a cross-job clause sharing initiation message
        LOG(V4_VVER, "XTCS build cross-job initiation msg\n");
        JobMessage msg;
        msg.tag = MSG_INITIATE_CROSS_JOB_CLAUSE_SHARING;
        auto packedComm = comm.serialize();
        msg.payload.resize(packedComm.size() / sizeof(int));
        memcpy(msg.payload.data(), packedComm.data(), packedComm.size());
        _job->getJobTree().sendToSelf(msg); // will be deferred if cross-comm is already ongoing
    } else if (comm.getCommSize() == 1) {
        LOG(V4_VVER, "XTCS #%i comm-size 1 (group ID %i)\n", _job->getId(), _job->getDescription().getGroupId());
    } else if (comm.getCommSize() == 0) {
        LOG(V4_VVER, "XTCS communicator not ready yet\n");
    }
}

void AnytimeSatClauseCommunicator::initiateCrossSharing(JobMessage& msg, int source, bool fromDeferredQueue) {

    if (_cross_sharing_session || !_cross_job_clause_sharer ||
            (!fromDeferredQueue && !_deferred_cross_sharing_initiation_msgs.empty())) {
        LOG(V3_VERB, "%s XTCS deferring initiation\n", _job->toStr());
        _deferred_cross_sharing_initiation_msgs.push_back({source, msg});
        return;
    }

    // reject the cross-sharing initiation if the job is already terminated
    if (_job->getState() == PAST) {
        msg.returnToSender(source, MSG_SEND_APPLICATION_MESSAGE);
        return;
    }

    std::vector<uint8_t> bytesOfComm;
    bytesOfComm.resize(msg.payload.size() * sizeof(int));
    memcpy(bytesOfComm.data(), msg.payload.data(), bytesOfComm.size());
    auto comm = Serializable::get<GroupComm>(bytesOfComm);
    comm.localize(_job->getActorContextId());
    JobTreeSnapshot snapshot = comm.getTreeSnapshot();
    LOG(V4_VVER, "XTCS init: %s\n", comm.toStr().c_str());
    _cross_job_clause_sharer->updateCommunicator(comm.getCommSize(), comm.getMyLocalRank());
    _cross_sharing_session.reset(
        new ClauseSharingSession(_params, _cross_job_clause_sharer.get(), snapshot, nullptr, 0, 1)
    );
    if (snapshot.index == 0 && _params.crossJobCommToClient()) {
        // root of XTCS: export cross-shared clauses to client parent
        LOG(V4_VVER, "XTCS export to client parent [%i]\n", _job->getJobTree().getParentNodeRank());
        _cross_sharing_session->setAdditionalClauseListener([&](std::vector<int>& clauses) {
            JobMessage resultMsg(_job->getId(), _job->getId(), _job->getRevision(), _xtcs_epoch++, MSG_SEND_APP_DATA_TO_CLIENT_JOB);
            resultMsg.treeIndexOfDestination = 0;
            resultMsg.contextIdOfDestination = _job->getDescription().getGroupId();
            resultMsg.payload = clauses;
            _job->getJobTree().send(_job->getJobTree().getParentNodeRank(), MSG_SEND_APP_DATA_TO_CLIENT_JOB, resultMsg);
        });
    }

    msg.contextIdOfSender = snapshot.contextId;
    msg.treeIndexOfSender = snapshot.index;
    if (snapshot.leftChildNodeRank >= 0) {
        msg.contextIdOfDestination = snapshot.leftChildContextId;
        msg.treeIndexOfDestination = snapshot.leftChildIndex;
        MyMpi::isend(snapshot.leftChildNodeRank, MSG_SEND_APPLICATION_MESSAGE, msg);
    }
    if (snapshot.rightChildNodeRank >= 0) {
        msg.contextIdOfDestination = snapshot.rightChildContextId;
        msg.treeIndexOfDestination = snapshot.rightChildIndex;
        MyMpi::isend(snapshot.rightChildNodeRank, MSG_SEND_APPLICATION_MESSAGE, msg);
    }
    return;
}

void AnytimeSatClauseCommunicator::tryActivateDeferredSharingInitiation() {
    
    if (!_deferred_sharing_initiation_msgs.empty() && !_current_session) {
        // sessions are empty -> WILL succeed to initiate sharing
        // -> initiation message CAN be deleted afterwards.
        auto [source, msg] = std::move(_deferred_sharing_initiation_msgs.front());
        _deferred_sharing_initiation_msgs.pop_front();
        initiateClauseSharing(msg, source, true);
    }

    if (!_deferred_cross_sharing_initiation_msgs.empty() && !_cross_sharing_session) {
        auto [source, msg] = std::move(_deferred_cross_sharing_initiation_msgs.front());
        _deferred_cross_sharing_initiation_msgs.pop_front();
        initiateCrossSharing(msg, source, true);
    }
}

bool AnytimeSatClauseCommunicator::tryInitiateSharing() {

    if (_job->getState() != ACTIVE) return false;
    if (_proof_producer || !_sent_cert_unsat_ready_msg) return false;
    if (!_internal_sharing) return false;

    auto time = Timer::elapsedSecondsCached();
    bool nextEpochDue = _params.appCommPeriod() > 0 &&
        time - _time_of_last_epoch_initiation >= _params.appCommPeriod();
    if (_params.deterministicSolving()) {
        nextEpochDue &= _time_of_last_epoch_conclusion == 0 ||
            time - _time_of_last_epoch_conclusion >= _params.appCommPeriod();
    }
    if (!nextEpochDue) return false;

    bool lastEpochDone = !_current_session;
    if (!lastEpochDone) {
        if (!_params.deterministicSolving()) {
            // Warn that a new epoch is over-due, but only once for each skipped epoch ...
            int nbSkippedEpochs = (int) std::floor((time - _time_of_last_epoch_initiation) / _params.appCommPeriod()) - 1;
            if (nbSkippedEpochs > _last_skipped_epochs_warning) {
                LOG(V1_WARN, "[WARN] %s : Next epoch over-due -- %i periods skipped\n", _job->toStr(), nbSkippedEpochs);
                _last_skipped_epochs_warning = nbSkippedEpochs;
            }
        }
        return false;
    }

    _current_epoch++;
    _last_skipped_epochs_warning = 0;

    // Assemble job message
    JobMessage msg(_job->getId(), _job->getContextId(), _job->getRevision(), 
        _current_epoch, MSG_INITIATE_CLAUSE_SHARING);
    msg.payload.push_back(0);
    float compensationFactor = _job->updateSharingCompensationFactor();
    static_assert(sizeof(float) == sizeof(int));
    memcpy(msg.payload.data(), &compensationFactor, sizeof(float));

    // Advance initiation time exactly by the specified period 
    // in order to lose no time for the subsequent epoch
    _time_of_last_epoch_initiation += _params.appCommPeriod();
    // If an epoch has already been skipped, just set the initiation to the current time
    if (time - _time_of_last_epoch_initiation >= _params.appCommPeriod())
        _time_of_last_epoch_initiation = time;

    // Self message to initiate clause sharing
    _job->getJobTree().sendToSelf(msg);
    LOG(V5_DEBG, "%s CS init\n", _job->toStr());
    return true;
}

bool AnytimeSatClauseCommunicator::isDestructible() {
    if (_current_session) return false;
    if (_cross_sharing_session) return false;
    for (auto& session : _cancelled_sessions) if (!session->isDestructible()) return false;
    if (!_deferred_sharing_initiation_msgs.empty()) return false;
    if (!_deferred_cross_sharing_initiation_msgs.empty()) return false;
    return true;
}

void AnytimeSatClauseCommunicator::checkCertifiedUnsatReadyMsg() {

    if (_sent_cert_unsat_ready_msg || !_job->isInitialized()) return;

    int numExpectedReadyMsgs = 0;
    if (2*_job->getIndex()+1 < _job->getGlobalNumWorkers())
        numExpectedReadyMsgs++;
    if (2*_job->getIndex()+2 < _job->getGlobalNumWorkers())
        numExpectedReadyMsgs++;
    if (_num_ready_msgs_from_children < numExpectedReadyMsgs) return;

    _sent_cert_unsat_ready_msg = true;
    if (!_job->getJobTree().isRoot()) {
        LOG(V3_VERB, "sending comm ready msg\n");
        JobMessage msg(_job->getId(), 0,
            _job->getRevision(), 0, MSG_NOTIFY_READY_FOR_PROOF_SAFE_SHARING);
        _job->getJobTree().sendToParent(msg);
    } else {
        LOG(V3_VERB, "sharing enabled (%i/%i ready)\n", _num_ready_msgs_from_children, numExpectedReadyMsgs);
        if (!_proof_producer && !_msg_unsat_found.payload.empty()) {
            // A solver has already found UNSAT which was deferred then.
            // Now the message can be processed properly
            LOG(V3_VERB, "Now processing deferred UNSAT notification\n");
            _job->getJobTree().sendToSelf(_msg_unsat_found);
        }
    }
}

void AnytimeSatClauseCommunicator::setupProofProducer(JobMessage& msg) {

    ProofProducer::ProofSetup setup;
    setup.jobId = _job->getId();
    setup.revision = _job->getRevision();
    setup.finalEpoch = msg.epoch;
    setup.numWorkers = msg.payload[3];
    setup.threadsPerWorker = msg.payload[4];
    setup.thisJobNumThreads = _job->getNumThreads();
    setup.thisWorkerIndex = _job->getJobTree().getIndex();
    setup.winningInstance = msg.payload[0];
    memcpy(&setup.globalStartOfSuccessEpoch, msg.payload.data()+1, 2*sizeof(int));
    setup.solvingTime = _solving_time;
    setup.jobAgeSinceActivation = _job->getAgeSinceActivation();

    if (_params.injectProofData.isSet()) {
        // Read proof information (final epoch) from injected proof data
        std::ifstream ifs(_params.injectProofData() + "/final-epoch.txt");
        std::string content( (std::istreambuf_iterator<char>(ifs)),
            (std::istreambuf_iterator<char>()));
        setup.finalEpoch = atoi(content.c_str());

    } else if (_job->getJobTree().isRoot()) {
        // Write proof information to proof directory (so that it can be injected in a later run)
        std::string dir = _params.proofDirectory() + "/proof#" + std::to_string(setup.jobId) + "/";
        {
            std::ofstream ofs(dir + "winning-id.txt");
            ofs << setup.winningInstance;
        }
        {
            std::ofstream ofs(dir + "global-start-of-success-epoch.txt");
            ofs << setup.globalStartOfSuccessEpoch;
        }
        {
            std::ofstream ofs(dir + "final-epoch.txt");
            ofs << setup.finalEpoch;
        }
    }

    _proof_producer.reset(new ProofProducer(_params, _job->getDescription(), setup, _job->getJobTree()));
}
