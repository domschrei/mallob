
#include <assert.h>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <thread>
#include <unistd.h>
#include <vector>

#include "app/sat/execution/solver_setup.hpp"
#include "app/sat/solvers/tassat.hpp"
#include "util/logger.hpp"
#include "util/random.hpp"
#include "util/sys/timer.hpp"

// Random 3-SAT formula (zero-separated clauses) with a planted solution,
// i.e., each clause is satisfied by the given assignment.
std::vector<int> plantedRandom3Sat(int nbVars, int nbClauses, const std::vector<bool>& planted, SplitMix64Rng& rng) {
    std::vector<int> formula;
    int added = 0;
    while (added < nbClauses) {
        int lits[3];
        bool satisfied = false;
        for (int i = 0; i < 3; i++) {
            int var = 1 + (int) (rng() % nbVars);
            lits[i] = (rng() % 2) ? var : -var;
            satisfied |= (lits[i] > 0) == planted[var];
        }
        if (!satisfied) continue;
        formula.insert(formula.end(), {lits[0], lits[1], lits[2], 0});
        added++;
    }
    return formula;
}

SolverSetup getSetup(int nbVars, int globalId) {
    SolverSetup setup;
    setup.logger = &Logger::getMainInstance();
    setup.jobname = "test";
    setup.globalId = globalId;
    setup.numVars = nbVars;
    setup.numOriginalClauses = 0;
    return setup;
}

bool isModel(const std::vector<int>& formula, const std::vector<int>& solution) {
    bool clauseSatisfied = false;
    for (int lit : formula) {
        if (lit == 0) {
            if (!clauseSatisfied) return false;
            clauseSatisfied = false;
            continue;
        }
        assert(std::abs(lit) < (int) solution.size());
        if (solution[std::abs(lit)] == lit) clauseSatisfied = true;
    }
    return true;
}

// Solve several planted random 3-SAT formulas concurrently (one TaSSAT instance per thread)
// and verify each found assignment.
void testPlantedInstancesConcurrently() {
    const int nbThreads = 4;
    const int nbVars = 500;
    const int nbClauses = 2000; // ratio 4.0
    std::atomic_int nbSolved {0};
    std::vector<std::thread> threads;
    for (int t = 0; t < nbThreads; t++) {
        threads.emplace_back([&, t]() {
            SplitMix64Rng rng(t+1);
            std::vector<bool> planted(nbVars+1);
            for (int v = 1; v <= nbVars; v++) planted[v] = rng() % 2;
            auto formula = plantedRandom3Sat(nbVars, nbClauses, planted, rng);
            TaSSAT solver(getSetup(nbVars, t));
            solver.diversify(t+1);
            for (int lit : formula) solver.addLiteral(lit);
            auto res = solver.solve(0, nullptr);
            assert(res == SAT);
            auto solution = solver.getSolution();
            assert(solution.size() == nbVars+1);
            assert(isModel(formula, solution));
            nbSolved++;
        });
    }
    for (auto& thread : threads) thread.join();
    assert(nbSolved == nbThreads);
    LOG(V2_INFO, "%i planted instances solved concurrently\n", nbThreads);
}

// A formula with an empty clause after unit propagation is reported UNSAT.
void testTriviallyUnsat() {
    TaSSAT solver(getSetup(2, 0));
    solver.diversify(1);
    for (int lit : {1, 2, 0, -1, 0, -2, 0}) solver.addLiteral(lit);
    assert(solver.solve(0, nullptr) == UNSAT);
    LOG(V2_INFO, "trivially unsatisfiable formula recognized\n");
}

// On a (non-trivially) unsatisfiable formula, local search runs until interrupted.
void testInterrupt() {
    TaSSAT solver(getSetup(3, 0));
    solver.diversify(1);
    // all 8 clauses over variables 1, 2, 3
    for (int mask = 0; mask < 8; mask++) {
        for (int v = 1; v <= 3; v++) solver.addLiteral((mask >> (v-1)) & 1 ? v : -v);
        solver.addLiteral(0);
    }
    std::thread interrupter([&]() {
        usleep(200 * 1000);
        solver.interrupt();
    });
    float time = Timer::elapsedSeconds();
    auto res = solver.solve(0, nullptr);
    time = Timer::elapsedSeconds() - time;
    interrupter.join();
    assert(res == UNKNOWN);
    assert(time < 5);
    LOG(V2_INFO, "interrupted after %.3fs\n", time);
}

int main() {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V2_INFO);

    testTriviallyUnsat();
    testPlantedInstancesConcurrently();
    testInterrupt();
}
