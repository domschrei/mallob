#pragma once

#include "util/logger.hpp"
#include "util/params.hpp"
#include "util/sys/fileutils.hpp"
#include "util/sys/proc.hpp"
#include "util/sys/process.hpp"
#include "util/sys/subprocess.hpp"
#include "util/sys/timer.hpp"
#include "util/sys/tmpdir.hpp"

#include <fstream>
#include <sys/wait.h>
#include <string>
#include <vector>

#ifndef MALLOB_SUBPROC_DISPATCH_PATH
#define MALLOB_SUBPROC_DISPATCH_PATH ""
#endif

// Verifies a satisfying assignment against a CNF file using GRATchk by Peter Lammich,
// a checker formally verified in Isabelle/HOL. This complements real-time checking with the
// non-incremental ImpCake programs (-otfc=1 -otfci=0), which only validate UNSAT results.
// GRATchk runs in a subprocess at the process which holds the formula file (i.e., the client).
class GratchkModelChecker {

public:
    static std::string getWrapperExecutable() {
        return "gratchk_sat.sh";
    }
    static bool isAvailable() {
#if MALLOB_USE_GRATCHK
        const std::string base = std::string(MALLOB_SUBPROC_DISPATCH_PATH);
        return FileUtils::isRegularFile(base + getWrapperExecutable())
            && FileUtils::isRegularFile(base + "gratchk");
#else
        return false;
#endif
    }

    // model: assignment as provided by a SAT job result, i.e., model[0] is a placeholder
    // and model[i] is the literal of variable i (with any trailing witness data removed).
    // Returns true iff GRATchk reported "s VERIFIED SAT".
    static bool check(int jobId, const std::string& cnfPath, const std::vector<int>& model) {
        const float time = Timer::elapsedSeconds();
        const std::string basePath = TmpDir::getMachineLocalTmpDir() + "/edu.kit.iti.mallob."
            + std::to_string(Proc::getPid()) + ".gratchk." + std::to_string(jobId);
        const std::string modelPath = basePath + ".model";
        const std::string outputPath = basePath + ".out";

        // Write the model as a plain list of literals. Note that GRATchk's parser treats
        // a line beginning with a letter as a comment, so no "v" prefix may be written.
        {
            std::ofstream ofs(modelPath);
            for (size_t i = 1; i < model.size(); i++) {
                if (model[i] != 0) ofs << model[i] << "\n";
            }
            ofs << "0\n";
        }

        LOG(V3_VERB, "GRATCHK #%i checking model of %lu vars against %s\n",
            jobId, model.size() > 0 ? model.size()-1 : 0, cnfPath.c_str());
        Subprocess subproc(Parameters(), getWrapperExecutable(),
            cnfPath + " " + modelPath + " " + outputPath, false);
        pid_t pid = subproc.start();
        int exitStatus;
        Process::waitForChildToExit(pid, &exitStatus);

        // GRATchk exits with code 0 even if it rejects the model:
        // only the explicit status line counts as success.
        bool verified = false;
        std::string statusLine = "(no output)";
        {
            std::ifstream ifs(outputPath);
            std::string line;
            while (std::getline(ifs, line)) {
                if (line.rfind("s ", 0) == 0 || line.find("exception") != std::string::npos)
                    statusLine = line;
                if (line == "s VERIFIED SAT") verified = true;
            }
        }
        FileUtils::rm(modelPath);
        FileUtils::rm(outputPath);

        const float elapsed = Timer::elapsedSeconds() - time;
        if (verified) {
            LOG(V2_INFO, "GRATCHK #%i VERIFIED SAT in %.3fs\n", jobId, elapsed);
        } else {
            LOG(V0_CRIT, "[ERROR] GRATCHK #%i did not verify the model (exit code %i): %s\n",
                jobId, WIFEXITED(exitStatus) ? WEXITSTATUS(exitStatus) : -1, statusLine.c_str());
        }
        return verified;
    }
};
