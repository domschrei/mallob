#include <assert.h>
#include <stdlib.h>
#include <fstream>
#include <string>
#include <vector>

#include "app/sat/proof/gratchk_model_checker.hpp"
#include "util/logger.hpp"
#include "util/random.hpp"
#include "util/sys/process.hpp"
#include "util/sys/timer.hpp"

// Checks a few models against a small formula with GRATchk.
int main() {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V5_DEBG);
    Process::init(0);

    assert(GratchkModelChecker::isAvailable());

    const std::string file = "_test_gratchk_model_checker.cnf";
    {
        std::ofstream ofs(file);
        ofs << "c a comment\np cnf 3 3\n1 2 0\n-1 3 0\n-2 -3 0\n";
    }

    // Satisfying assignment (model[0] is a placeholder)
    assert(GratchkModelChecker::check(1, file, {0, 1, -2, 3}));
    // Clause "-2 -3" is falsified
    assert(!GratchkModelChecker::check(2, file, {0, 1, 2, 3}));
    // Variables not in the assignment do not satisfy any clause
    assert(!GratchkModelChecker::check(3, file, {0, 1}));
    // Non-existent formula file
    assert(!GratchkModelChecker::check(4, file + ".nonexistent", {0, 1, -2, 3}));

    remove(file.c_str());
    LOG(V2_INFO, "All GRATchk model checker tests passed\n");
}
