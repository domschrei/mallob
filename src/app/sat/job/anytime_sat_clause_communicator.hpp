
#pragma once

#include <stddef.h>
#include <future>
#include <memory>
#include <list>
#include <vector>

#include "app/sat/data/clause.hpp"
#include "app/sat/job/inter_job_clause_sharer.hpp"
#include "comm/msg_queue/message_subscription.hpp"
#include "util/params.hpp"
#include "util/hashing.hpp"
#include "data/job_transfer.hpp"
#include "app/job.hpp"
#include "comm/job_tree_basic_all_reduction.hpp"
#include "clause_sharing_session.hpp"
#include "app/sat/proof/proof_producer.hpp"
#include "app/sat/job/historic_clause_storage.hpp"

class BaseSatJob; // fwd decl
class HistoricClauseStorage; // fwd decl

class AnytimeSatClauseCommunicator {

private:
    const Parameters _params;
    BaseSatJob* _job = NULL;
    bool _suspended = false;

    std::unique_ptr<HistoricClauseStorage> _cls_history;

    std::unique_ptr<ClauseSharingSession> _current_session;
    std::list<std::unique_ptr<ClauseSharingSession>> _cancelled_sessions;

    std::unique_ptr<InterJobClauseSharer> _cross_job_clause_sharer;
    std::unique_ptr<ClauseSharingSession> _cross_sharing_session;

    int _current_epoch = 0;
    float _time_of_last_epoch_initiation = 0;
    float _time_of_last_epoch_conclusion = 0;
    int _xtcs_epoch = 0;

    float _solving_time = 0;

    bool _sent_cert_unsat_ready_msg;
    int _num_ready_msgs_from_children = 0;

    JobMessage _msg_unsat_found;
    std::list<std::pair<int, JobMessage>> _deferred_sharing_initiation_msgs;
    std::list<std::pair<int, JobMessage>> _deferred_cross_sharing_initiation_msgs;

    bool _initiated_proof_assembly = false;
    std::unique_ptr<ProofProducer> _proof_producer;

    int _last_skipped_epochs_warning {0};

    bool _internal_sharing = true;
    MessageSubscription _sub_incoming_crossshared_clauses;
    std::list<std::vector<int>> _incoming_crossshared_clauses;

    robin_hood::unordered_set<int> _found_unit_set; // all collected units (deduplicated)
    // std::vector<int> _units_to_stream; // new units not yet streamed to the client

public:
    AnytimeSatClauseCommunicator(const Parameters& params, BaseSatJob* job, bool internalSharing = true);
    void initCrossSharer();

    void communicate();
    bool handle(int source, int mpiTag, JobMessage& msg);

    bool isDestructible();
    int getCurrentEpoch() const {return _current_epoch;}

    bool isDoneAssemblingProof() const {return _proof_producer && _proof_producer->isDoneAssemblingProof();}

    // Need to guard against a mono job with no group (getGroupId() <= 0), where  _cross_job_clause_sharer is initialized to nullptr
    bool hasLocalClausesLeftToShare() const {return _cross_job_clause_sharer && _cross_job_clause_sharer->hasClausesToBroadcastInternally();}
    //Somehow this needed to be public now to have access
    void feedLocalClausesIntoCrossSharing(std::vector<int>& clauses, ClauseSharingSession* session);

    size_t getNbFoundUnits() const {return _found_unit_set.size();}
    std::vector<int> getFoundUnits() const { return std::vector<int>(_found_unit_set.begin(), _found_unit_set.end());}

private:
    bool handleClauseHistoryMessage(int source, int mpiTag, JobMessage& msg);
    bool handleProofProductionMessage(int source, int mpiTag, JobMessage& msg);
    bool handleClauseSharingMessage(int source, int mpiTag, JobMessage& msg);

    void addToClauseHistory(std::vector<int>& clauses, int epoch);

    void initiateClauseSharing(JobMessage& msg, int source, bool fromDeferredQueue);
    void initiateCrossSharing(JobMessage& msg, int source, bool fromDeferredQueue);
    void tryActivateDeferredSharingInitiation();
    
    void checkCertifiedUnsatReadyMsg();
    void setupProofProducer(JobMessage& msg);
    bool tryInitiateSharing();
};
