
#pragma once

#include "app/sat/execution/solver_setup.hpp"
#include "app/sat/proof/trusted_inc_parser_process_adapter.hpp"
#include "app/sat/stream/internal_sat_job_stream_processor.hpp"
#include "app/sat/stream/mallob_sat_job_stream_processor.hpp"
#include "app/sat/stream/sat_job_stream_processor.hpp"
#include "app/sat/stream/wrapped_sat_job_stream.hpp"
#include "comm/msgtags.h"
#include "core/dtask_tracker.hpp"
#include "data/job_description.hpp"
#include "data/job_result.hpp"
#include "data/job_transfer.hpp"
#include "interface/api/api_connector.hpp"
#include "util/logger.hpp"
#include "util/params.hpp"
#include "util/sys/terminator.hpp"
#include "util/sys/thread_pool.hpp"
#include "util/sys/tmpdir.hpp"
#include <string>
#include <sys/stat.h>

class IncSatController {

private:
    const Parameters& _params;
    APIConnector& _api;
    JobDescription& _desc;
    std::string _problem_file;
    const bool _use_incremental_sat;

    int _rev {-1};
    std::unique_ptr<TrustedIncParserProcessAdapter> _tppa;

    static int getNextStreamId() {
        static int _stream_id = 1;
        return _stream_id++;
    }
    int _stream_id;
    std::string _name;

    float _start_time = -1;
    DTaskTracker& _dtask_tracker;
    std::unique_ptr<WrappedSatJobStream> _stream;

    std::function<bool()> _cb_terminate;
    bool _replace_default_terminator {false};

    Mutex _mtx_terminate;
    volatile bool _terminators_invalidated {false};

public:
    IncSatController(const Parameters& params, APIConnector& api, JobDescription& desc, DTaskTracker& dTaskTracker,
                bool useIncrementalSatSolving) :
            _params(params), _api(api), _desc(desc), _use_incremental_sat(useIncrementalSatSolving), _stream_id(getNextStreamId()),
            _name("#" + std::to_string(desc.getId()) + "(ISAT):" + std::to_string(_stream_id)),
            _dtask_tracker(dTaskTracker) {

        LOG(V4_VVER, "+IncSat %s\n", _name.c_str());
    }
    ~IncSatController() {
        LOG(V4_VVER, "-IncSat %s\n", _name.c_str());
        finalize();
    }

    JobResult solveFromIncrementalFile(const std::string& problemFile) {
        _problem_file = problemFile;
        assert(!_stream);
        initStream(false);

        JobResult res;
        while (!isTimeoutHit(&_params, &_desc, _start_time)
                && parseNextRevision()
                && !isTimeoutHit(&_params, &_desc, _start_time)) {
            LOG(V3_VERB, "Parsed next revision\n");
            std::vector<int> payload(_desc.getFormulaPayload(_rev), _desc.getFormulaPayload(_rev)+_desc.getFormulaPayloadSize(_rev));
            auto [resCode, sol] = _stream->stream.solve({SatJobStreamProcessor::SatTask::Type::RAW, std::move(payload)});
            res.result = resCode;
            if (resCode == 0) break;
            res.setSolution(std::move(sol));
        }

        LOG(V4_VVER, "%s finalizing stream\n", _name.c_str());
        finalize();
        LOG(V3_VERB, "%s done\n", _name.c_str());

        res.id = _desc.getId();
        res.revision = 0;
        return res;
    }

    void initInteractiveSolving() {
        if (_stream) return;
        if (_params.onTheFlyChecking())
            _problem_file = TmpDir::getMachineLocalTmpDir() + "/edu.kit.iti.mallob.incsattparse."
                + std::to_string(_desc.getId()) + "." + std::to_string(_stream_id);
        initStream(true);
    }

    bool solveNextRevisionNonblocking(std::vector<int>&& clauses, std::vector<int>&& assumptions, const std::string& descLabel = "",
            int nbVars = -1, int nbClauses = -1) {
        initInteractiveSolving();

        if (!_params.onTheFlyChecking()) {
            _stream->stream.solveNonblocking({SatJobStreamProcessor::SatTask::Type::SPLIT,
                std::move(clauses), std::move(assumptions), nbVars, nbClauses});
            return true;
        }
        auto futWrite = ProcessWideThreadPool::get().addTask([&]() {
            // Output formula increment to the pipe file
            std::ofstream& ofs = _tppa->getFormulaToParserStream();
            for (int lit : clauses) {
                if (lit == 0) ofs << "0\n";
                else ofs << lit << " ";
            }
            ofs << "a ";
            for (int lit : assumptions) ofs << lit << " ";
            ofs << "0\n";
            ofs.flush();
        });
        bool ok = parseNextRevision();
        futWrite.get();
        assumptions.clear();
        if (!ok) {
            LOG(V1_WARN, "[WARN] %s parsing revision unsuccessful\n", _name.c_str());
            return false;
        }
        std::vector<int> payload(_desc.getFormulaPayload(_rev),
            _desc.getFormulaPayload(_rev)+_desc.getFormulaPayloadSize(_rev));
        _stream->stream.solveNonblocking({SatJobStreamProcessor::SatTask::Type::RAW, std::move(payload),
            {}, nbVars, nbClauses});
        return true;
    }

    std::pair<int, std::vector<int>> solveNextRevision(std::vector<int>&& clauses, std::vector<int>&& assumptions,
            int nbVars = -1, int nbClauses = -1) {
        bool ok = solveNextRevisionNonblocking(std::move(clauses), std::move(assumptions),
            "", nbVars, nbClauses);
        assert(ok);
        return _stream->stream.getNonblockingSolveResult();
    }

    void forwardAsyncRedundantClauses(std::vector<int>& clauseBuf) {
        _stream->stream.forwardAsyncRedundantClauses(clauseBuf);
    } 

    void setInnerTerminator(std::function<bool()> cb, bool replaceDefaultTerminator) {
        _cb_terminate = cb;
        _replace_default_terminator = replaceDefaultTerminator;
    }
    void invalidateTerminators() {
        auto lock = _mtx_terminate.getLock();
        _terminators_invalidated = true;
    }

    void finalize() {
        if (!hasStream()) return;
        _stream->stream.finalize();
        _tppa.reset();
    }

    bool hasStream() const {
        return _stream && !_stream->stream.finalizing();
    }
    SatJobStream& getStream() {
        assert(_stream);
        return _stream->stream;
    }
    std::list<MallobSatJobStreamProcessor*> getMallobProcessors() {
        assert(_stream);
        return _stream->mallobProcessors;
    }

private:
    void initStream(bool createProblemFileAsPipe) {
        _start_time = Timer::elapsedSeconds();
        _stream.reset(new WrappedSatJobStream(_name));

        auto mallobProcessor = new MallobSatJobStreamProcessor(_params, _api, _desc,
            _name, _stream_id, _use_incremental_sat, _stream->stream.getSynchronizer());
        mallobProcessor->setDTaskTracker(_dtask_tracker);
        _stream->stream.addProcessor(mallobProcessor);
        _stream->mallobProcessors.push_back(mallobProcessor);

        if (_params.nonincrementalSolvingDelay() > 0) {
            auto mallobProcessor = new MallobSatJobStreamProcessor(_params, _api, _desc,
            _name + ":ni", _stream_id, false, _stream->stream.getSynchronizer());
            mallobProcessor->setDTaskTracker(_dtask_tracker);
            mallobProcessor->overrideSolvingDelays(_params.nonincrementalSolvingDelay());
            _stream->stream.addProcessor(mallobProcessor);
            _stream->mallobProcessors.push_back(mallobProcessor);
        }

        if (_params.internalStreamProcessor()) {
            SolverSetup setup;
            setup.baseSeed = _params.seed();
            setup.jobId = _desc.getId();
            setup.jobname = _name + ".int";
            setup.isJobIncremental = true; // always use incremental SAT here (smallest overhead)
            setup.onTheFlyChecking = _params.onTheFlyChecking();
            setup.onTheFlyCheckModel = _params.onTheFlyChecking() && _params.onTheFlyCheckModel()
                && _params.onTheFlyCheckIncremental();
            setup.incrementalImpCheck = _params.onTheFlyCheckIncremental();
            auto internalProcessor = new InternalSatJobStreamProcessor(
                setup, _stream->stream.getSynchronizer(), _params.trivialSolverType() == 0 ?
                    InternalSatJobStreamProcessor::MINISAT : InternalSatJobStreamProcessor::CADICAL);
            _stream->stream.addProcessor(internalProcessor);
        }

        _stream->stream.setTerminator([&, str=&_stream->stream, params=&_params, desc=&_desc, startTime=_start_time]() {
            if (str->finalizing()) {
                return true;
            }
            {
                auto lock = _mtx_terminate.getLock();
                if (_terminators_invalidated) {
                    return true;
                }
                if (_cb_terminate && _cb_terminate()) {
                    return true;
                }
            }
            if (_replace_default_terminator) return false; // skip default terminator
            if (isTimeoutHit(params, desc, startTime)) {
                return true;
            }
            return false;
        });

        if (!_problem_file.empty()) {
            _tppa.reset(new TrustedIncParserProcessAdapter(_params.seed(), _name));
            _tppa->setup(_problem_file.c_str(), createProblemFileAsPipe);
        }
    }
    bool parseNextRevision() {
        _rev = 0;
        const std::string NC_DEFAULT_VAL = "BMMMKKK111";
        _desc.setAppConfigurationEntry("__NC", NC_DEFAULT_VAL);
        _desc.setAppConfigurationEntry("__NV", NC_DEFAULT_VAL);
        _desc.beginInitialization(_rev);

        uint8_t* sig;
        std::vector<unsigned char>* out;
        out = _desc.getRevisionData(_desc.getRevision()).get();

        assert(_tppa);
        bool ok = _tppa->parseAndSign(*out, sig);
        if (!ok) return false;

        std::string sigStr = Logger::dataToHexStr(sig, SIG_SIZE_BYTES);
        int _max_var = _tppa->getNbVars();
        int _num_read_clauses = _tppa->getNbClauses();
        _desc.setFSize(_tppa->getFSize());
        LOG(V2_INFO, "IMPCHK parser -key-seed=%lu read %i vars, %i cls, %i asmpt - sig %s\n",
            ImpCheck::getKeySeed(_params.seed()), _max_var, _num_read_clauses, _tppa->getNbAssumptions(), sigStr.c_str());

        // Store # variables and # clauses in app config
        std::vector<std::pair<int, std::string>> fields {
            {_num_read_clauses, "__NC"},
            {_max_var, "__NV"}
        };
        for (auto [nbRead, dest] : fields) {
            std::string nbStr = std::to_string(nbRead);
            assert(nbStr.size() < NC_DEFAULT_VAL.size());
            while (nbStr.size() < NC_DEFAULT_VAL.size())
                nbStr += ".";
            _desc.setAppConfigurationEntry(dest, nbStr);
        }

        _desc.endInitialization();
        return true;
    }

    bool isTimeoutHit(const Parameters* params, JobDescription* desc, float startTime) const {
        if (Terminator::isTerminating())
            return true;
        if (params->timeLimit() > 0 && Timer::elapsedSeconds() >= params->timeLimit())
            return true;
        if (desc->getWallclockLimit() > 0 && (Timer::elapsedSeconds() - startTime) >= desc->getWallclockLimit())
            return true;
        return false;
    }
};