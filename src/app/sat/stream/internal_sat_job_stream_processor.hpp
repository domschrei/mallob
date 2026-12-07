
#pragma once

#include <cstdlib>
#include <memory>
#include <stdlib.h>
#include <utility>
#include <vector>

#include "app/sat/execution/solver_setup.hpp"
#include "app/sat/parse/serialized_formula_parser.hpp"
#include "app/sat/proof/lrat_connector.hpp"
#if MALLOB_USE_CADICAL
#include "app/sat/solvers/cadical.hpp"
#endif
#if MALLOB_USE_MINISAT
#include "app/sat/solvers/minisat.hpp"
#endif
#include "app/sat/solvers/portfolio_solver_interface.hpp"
#include "sat_job_stream_processor.hpp"
#include "scheduling/core_allocator.hpp"
#include "util/logger.hpp"

class InternalSatJobStreamProcessor : public SatJobStreamProcessor {

public:
    enum SeqSolver {CADICAL, MINISAT};

private:
    std::unique_ptr<PortfolioSolverInterface> _solver;
    int _current_rev {-1};
    int _internal_rev {-1};
    volatile bool _pending {false};

    LratConnector* _lrat {nullptr};

    SeqSolver _solvertype;

public:
    InternalSatJobStreamProcessor(SolverSetup setup, Synchronizer& sync, SeqSolver solverType) :
        SatJobStreamProcessor(sync), _solvertype(solverType) {

        setup.logger = &Logger::getMainInstance();
        setup.localId = 0;
        setup.globalId = 0;
        setup.maxNumSolvers = 64; // just for proper diversification
        setup.solverType = 'C';
        setup.exportClauses = false;
        setup.doIncrementalSolving = true;
#if MALLOB_USE_MINISAT
        if (_solvertype == MINISAT) {
            auto minisat = new MiniSat(setup);
            minisat->setExternalTerminator([&]() {
                return _terminator(_current_rev);
            });
            _solver.reset(minisat);
        }
#endif
#if MALLOB_USE_CADICAL
        if (_solvertype == CADICAL) {
            if (setup.onTheFlyChecking) setup.certifiedUnsat = true;
            // disable pre-/inprocessing
            // setup.flavour = PortfolioSequence::PLAIN;
            auto cadical = new Cadical(setup);
            cadical->getTerminator().setExternalTerminator([&]() {
                return _terminator(_current_rev);
            });
            // phase=0 happens to improve performance
            cadical->setDefaultPhase(false);
            _solver.reset(cadical);
            _lrat = setup.onTheFlyChecking ? _solver->getLratConnector() : nullptr;
        }
#endif
        assert(_solver);

        _solver->diversify(0);
        _solver->setLearnedClauseCallback([&](const Mallob::Clause&, int) {});
        if (_lrat) _lrat->init(".seq");
    }

    ~InternalSatJobStreamProcessor() override {
        finalize(); // interrupt solving, prepare cleanup
        if (_lrat) _lrat->stop(); // blocks until checker is stopped
        while (_pending) {usleep(1000);} // blocks until solver returned
    }

    virtual void setName(const std::string& baseName) override {
        _name = baseName + ":seq";
    }

    virtual void process(SatTask& task) override {
        CoreAllocator::Allocation ca(1);
        _current_rev = task.rev;
        _internal_rev++;
        _pending = true;
        LOG(V3_VERB, "%s rev. %i process payload of size %lu, %lu assumptions\n", _name.c_str(), task.rev, task.lits.size(), task.assumptions.size());
        if (task.type == SatJobStreamProcessor::SatTask::RAW) {
            SerializedFormulaParser parser(Logger::getMainInstance(), task.lits.data(), task.lits.size(), true);
            assert(task.assumptions.empty());
            if (_lrat) _lrat->initiateRevision(_internal_rev, parser);
            int lit;
            while (parser.getNextLiteral(lit)) _solver->addLiteral(lit);
            while (parser.getNextAssumption(lit)) task.assumptions.push_back(lit);
        } else {
            for (int lit : task.lits) _solver->addLiteral(lit);
        }
        _solver->unsetSolverInterrupt();
        int res = _solver->solve(task.assumptions.size(), task.assumptions.data());
        std::vector<int> solution;
        if (res == 10) {
            solution = _solver->getSolution();
            if (_lrat) {
                LOG(V3_VERB, "%s Validating SAT ...\n", _name.c_str());
                // omit first "0" in solution vector
                _lrat->push(LratOp(solution.data()+1, solution.size()-1), true, _internal_rev);
                // Whether or not this was successful (another thread might have been earlier),
                // wait until SAT was validated.
                while (!_lrat->checkForConclusion(_internal_rev) && !_terminator(_current_rev)) {usleep(1000);}
                if (_terminator(_current_rev) || !hasValidWitness(SAT)) res = 0;
            }
        }
        if (res == 20) {
            auto failed = _solver->getFailedAssumptions();
            auto failedVec = std::vector<int>(failed.begin(), failed.end());
            if (_lrat) {
                LOG(V3_VERB, "%s Validating UNSAT ...\n", _name.c_str());
                auto id = _solver->getUnsatConclusionId();
                assert(id != 0);
                _lrat->push(LratOp(id, failedVec.data(), failedVec.size()), true, _internal_rev);
                while (!_lrat->checkForConclusion(_internal_rev) && !_terminator(_current_rev)) {usleep(1000);}
                if (_terminator(_current_rev) || !hasValidWitness(UNSAT)) res = 0;
            }
            solution = std::move(failedVec);
        }
        bool winner = concludeRevision(task.rev, res, std::move(solution));
        if (winner) LOG(V3_VERB, "%s rev. %i won with res=%i\n", _name.c_str(), task.rev, res);
        _pending = false;
    }

    // Whether the checker validated the result of the current revision (and not, e.g., rejected it).
    // To be called only after the revision has concluded.
    bool hasValidWitness(int resultCode) {
        Witness w = _lrat->waitForConclusion(_internal_rev); // returns immediately
        if (w.valid() && w.result == resultCode) return true;
        LOG(V0_CRIT, "[ERROR] %s result %i for rev. %i not validated by ImpCheck - withholding it\n",
            _name.c_str(), resultCode, _internal_rev);
        return false;
    }

    void forwardAsyncRedundantClauses(std::vector<int>& clauseBuf) override {
        BufferReader reader(clauseBuf.data(), clauseBuf.size(), 255);
        _solver->addLearnedClauses(reader, 0);
    }

    virtual void finalize() override {
        SatJobStreamProcessor::finalize();
        _solver->setSolverInterrupt();
        if (_lrat) _lrat->prepareStop(); // does not block
    }
};
