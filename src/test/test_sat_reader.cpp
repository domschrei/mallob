
#include <assert.h>
#include <stdlib.h>
#include <fstream>
#include <string>
#include <vector>

#include "app/sat/parse/sat_reader.hpp"
#include "data/job_description.hpp"
#include "util/logger.hpp"
#include "util/params.hpp"
#include "util/random.hpp"
#include "util/sys/timer.hpp"

// Reads the given file into a fresh (non-incremental) job description
// and returns the formula payload.
std::vector<int> readFormula(Parameters& params, const std::string& file, int& nbVars, int& nbClauses) {
    SatReader reader(params, file);
    JobDescription desc(1, 1, 0);
    bool success = reader.read(desc);
    assert(success);
    nbVars = reader.getNbVars();
    nbClauses = reader.getNbClauses();
    const int* payload = desc.getFormulaPayload(0);
    return std::vector<int>(payload, payload + desc.getFormulaPayloadSize(0));
}

void testSmallFormula(Parameters& params) {
    const std::string file = "_test_sat_reader.cnf";
    {
        std::ofstream ofs(file);
        // Note: The parser expects each clause to end on the line it begins.
        ofs << "c a comment\np cnf 4 3\n1 -2 0\n2 3 -1 0\nc another comment\n-4 0\n";
    }
    int nbVars, nbClauses;
    auto formula = readFormula(params, file, nbVars, nbClauses);
    remove(file.c_str());

    std::vector<int> expected {1, -2, 0, 2, 3, -1, 0, -4, 0};
    LOG(V2_INFO, "small formula: %i vars, %i clauses, %i ints\n", nbVars, nbClauses, formula.size());
    assert(nbVars == 4);
    assert(nbClauses == 3);
    assert(formula == expected);
}

void testInstanceFile(Parameters& params) {
    const std::string file = "instances/r3unsat_300.cnf";

    // Parse the file in a straightforward manner for comparison
    std::vector<int> expected;
    {
        std::ifstream ifs(file);
        std::string token;
        while (ifs >> token) {
            if (token == "p") {ifs >> token >> token >> token; continue;} // skip "p cnf V C"
            expected.push_back(std::stoi(token));
        }
    }

    int nbVars, nbClauses;
    auto formula = readFormula(params, file, nbVars, nbClauses);
    LOG(V2_INFO, "%s: %i vars, %i clauses, %i ints\n", file.c_str(), nbVars, nbClauses, formula.size());
    assert(nbVars == 300);
    assert(nbClauses == 1280);
    assert(formula == expected);
}

int main(int argc, char *argv[]) {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V5_DEBG);

    Parameters params;
    params.init(argc, argv);

    testSmallFormula(params);
    testInstanceFile(params);
}
