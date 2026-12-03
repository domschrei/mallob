
#include <assert.h>
#include <cstdio>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "app/maxsat/encoding/cardinality_encoding.hpp"
#include "app/maxsat/encoding/generalized_totalizer.hpp"
#include "app/maxsat/encoding/polynomial_watchdog.hpp"
#include "app/maxsat/encoding/warners_adder.hpp"
#include "app/maxsat/maxsat_instance.hpp"
#include "app/maxsat/parse/maxsat_reader.hpp"
#include "app/sat/solvers/kissat.hpp"
#include "data/job_description.hpp"
#include "util/logger.hpp"
#include "util/params.hpp"
#include "util/random.hpp"
#include "util/sys/process.hpp"
#include "util/sys/thread_pool.hpp"
#include "util/sys/timer.hpp"

// Returns 10 (SAT) or 20 (UNSAT) for the given formula and unit clauses.
int solve(int nbVars, const std::vector<int>& formula, const std::vector<int>& units) {
    SolverSetup setup;
    setup.logger = &Logger::getMainInstance();
    setup.numVars = nbVars;
    setup.numOriginalClauses = 0;
    Kissat kissat(setup);
    for (int lit : formula) kissat.addLiteral(lit);
    for (int lit : units) {
        kissat.addLiteral(lit);
        kissat.addLiteral(0);
    }
    return kissat.solve(0, nullptr);
}

// For each cardinality encoding, checks for each bound b and each assignment to the
// objective literals that (encoding + assumptions for "cost <= b" + assignment)
// is satisfiable if and only if the assignment's cost is at most b.
void testEncodings(Parameters& params, const std::string& filename) {

    JobDescription desc(1, 1, 0);
    MaxSatReader reader(params, filename);
    bool ok = reader.read(desc);
    assert(ok);

    // Re-map objective literals to a compact domain from 1 to |O|
    MaxSatInstance instance(desc, false, params.maxSatIntervalSkew());
    int nbBaseVars = 0;
    for (auto& [weight, lit] : instance.objective) {
        lit = (lit>0 ? 1 : -1) * (++nbBaseVars);
    }
    const size_t max = instance.upperBound;
    LOG(V2_INFO, "%s: %i objective terms, upper bound %lu\n", filename.c_str(), nbBaseVars, max);
    assert(nbBaseVars <= 10); // exhaustive check below is exponential

    int nbVars;
    std::vector<std::pair<std::string, std::function<CardinalityEncoding*()>>> encs = {
        {"dpw", [&]() {return new PolynomialWatchdog(nbVars, instance.objective);}},
        {"gte", [&]() {return new GeneralizedTotalizer(nbVars, instance.objective);}},
        {"add", [&]() {return new WarnersAdder(nbVars, instance.objective);}},
    };

    for (auto& [label, encfunc] : encs) {
        nbVars = nbBaseVars;
        std::vector<int> formula;
        std::vector<std::vector<int>> assumptionsPerBound(max);
        size_t bound;

        auto enc = encfunc();
        enc->setClauseCollector([&](int lit) {
            formula.push_back(lit);
            nbVars = std::max(nbVars, std::abs(lit));
        });
        enc->setAssumptionCollector([&](int lit) {
            assumptionsPerBound[bound].push_back(lit);
            nbVars = std::max(nbVars, std::abs(lit));
        });
        // Encode and enforce bounds in decreasing order, as done during MaxSAT search.
        // The search only ever enforces bounds strictly below the upper bound "max".
        for (bound = max; bound-- > 0; ) {
            enc->encode(0, bound, max);
            enc->enforceBound(bound);
        }
        nbVars = std::max(nbVars, enc->getNbVars());
        delete enc;

        int nbChecks = 0;
        for (size_t b = 0; b < max; b++) {
            for (int mask = 0; mask < (1 << nbBaseVars); mask++) {
                // Assignment to the objective literals and its cost
                std::vector<int> units = assumptionsPerBound[b];
                size_t cost = 0;
                for (size_t i = 0; i < instance.objective.size(); i++) {
                    auto [weight, lit] = instance.objective[i];
                    bool litTrue = (mask >> i) & 1;
                    units.push_back(litTrue ? lit : -lit);
                    if (litTrue) cost += weight;
                }
                int res = solve(nbVars, formula, units);
                bool expectSat = cost <= b;
                if (res != (expectSat ? 10 : 20)) {
                    LOG(V0_CRIT, "[ERROR] %s, bound %lu, assignment of cost %lu: result %i\n",
                        label.c_str(), b, cost, res);
                    assert(false);
                }
                nbChecks++;
            }
        }
        LOG(V2_INFO, "%s: %i checks passed\n", label.c_str(), nbChecks);
    }
}

int main() {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V2_INFO);
    Process::init(0);
    ProcessWideThreadPool::init(4);
    Parameters params;
#if MALLOB_USE_MAXPRE == 1
    params.maxPre.set(false);
#endif

    // Small self-contained instances, written to files for the MaxSAT reader
    std::vector<std::pair<std::string, std::string>> instances {
        // two soft literals, each with weight 1, plus one hard clause
        {"_test_card_enc_trivial.wcnf", "1 -1 0\n1 -2 0\nh 1 0\n"},
        // soft literals with distinct weights
        {"_test_card_enc_weighted.wcnf", "3 -1 0\n5 -2 0\n2 -3 0\n7 -4 0\nh 1 2 0\n"},
    };
    for (auto& [filename, content] : instances) {
        {
            std::ofstream ofs(filename);
            ofs << content;
        }
        testEncodings(params, filename);
        remove(filename.c_str());
    }
}
