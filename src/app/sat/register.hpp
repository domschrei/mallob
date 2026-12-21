
#pragma once

#include "app/app_message_subscription.hpp"
#include "app/app_registry.hpp"
#include "app/sat/data/model_string_compressor.hpp"
#include "app/sat/proof/incremental_trusted_parser_store.hpp"
#include "app/sat/proof/trusted/trusted_utils.hpp"
#include "data/job_processing_statistics.hpp"
#include "interface/api/api_registry.hpp"
#include "job/forked_sat_job.hpp"
#include "parse/sat_reader.hpp"
#include "robin_map.h"
#include "util/logger.hpp"
#include "util/option.hpp"
#include "util/params.hpp"
#include "util/static_store.hpp"
#include "util/sys/thread_pool.hpp"
#include "app/sat/proof/gratchk_model_checker.hpp"
#include <ios>

// With real-time checking via the non-incremental ImpCake programs, which do not support
// checking models, found models are checked with GRATchk at the client instead.
inline bool checkModelsWithGratchk(const Parameters& params) {
    return params.onTheFlyChecking() && !params.onTheFlyCheckIncremental() && params.onTheFlyCheckModel();
}

void register_mallob_app_sat() {

    app_registry::AppEntry entry;
    entry.key = "SAT";
    entry.type = app_registry::AppEntry::DISTRIBUTED;
    entry.copyrightInformation = "by Dominik Schreiber and Niccolò Rigi-Luperti\n";
#if MALLOB_USE_LINGELING
    entry.copyrightInformation += "c Featuring Lingeling and YalSAT by Armin Biere\n";
#endif
#if MALLOB_USE_KISSAT
    entry.copyrightInformation += "c Featuring Kissat by Armin Biere\n";
#endif
#if MALLOB_USE_CADICAL
    entry.copyrightInformation += "c Featuring CaDiCaL by Armin Biere, Mathias Fleury, Katalin Fazekas, Florian Pollitt, Tobias Faller, and Nils Froleyks\n";
#endif
#if MALLOB_USE_TASSAT
    entry.copyrightInformation += "c Featuring TaSSAT by Md Solimul Chowdhury, Cayden Codel, and Marijn Heule (based on YalSAT by Armin Biere)\n";
#endif
#if MALLOB_USE_MINISAT
    entry.copyrightInformation += "c Featuring Minisat by Niklas Een and Niklas Sörensson\n";
#endif
#if MALLOB_USE_GRATCHK
    entry.copyrightInformation += "c Featuring GRATchk by Peter Lammich (verified model checking)\n";
#endif

    entry.optionChecker = [](const Parameters& params, auto& vec) {
        if (params.numThreadsPerProcess() == 0) {
            vec.push_back({&params.numThreadsPerProcess,
                "Set the number of threads per process according to your hardware & MPI setup."
            });
        }

        // Checks surrounding proof logging and checking
        if (params.proofOutputFile.isSet() && params.palRup()) {
            vec.push_back({&params.proofOutputFile,
                "Monolithic proof production is mutually exclusive with PalRUP proof logging (-palrup)."
            });
        }
        if ((params.proofOutputFile.isSet() || params.palRup()) && !params.monoFilename.isSet()) {
            vec.push_back({params.proofOutputFile.isSet() ? (Option*) &params.proofOutputFile : (Option*) &params.palRup,
                "Mallob was launched with certified UNSAT support, which only supports the -mono mode of operation."
            });
        }
        if ((params.proofOutputFile.isSet() || params.palRup()) && !params.proofDirectory.isSet()) {
            vec.push_back({
                params.proofOutputFile.isSet() ? (Option*) &params.proofOutputFile : (Option*) &params.palRup,
                "Provide a proof directory (-proof-dir).\n"
            });
        }
        if ((params.proofOutputFile.isSet() || params.palRup()) && params.onTheFlyChecking()) {
            vec.push_back({
                &params.onTheFlyChecking,
                "[ERROR] Mallob does not support proof writing (-proof / -palrup) "
                "and on-the-fly checking at the same time.\n"
            });
        }
        if (params.onTheFlyChecking() && params.onTheFlyCheckModel() && params.enumerateModels()) {
            vec.push_back({
                &params.enumerateModels,
                "[ERROR] Enumerated models are not checked; model enumeration (-enum) is incompatible "
                "with on-the-fly checking of models (-otfc=1 -otfcm=1).\n"
            });
        }
        if (checkModelsWithGratchk(params) && !GratchkModelChecker::isAvailable()) {
            vec.push_back({
                &params.onTheFlyCheckModel,
                "[ERROR] With the non-incremental, CakeML-based implementation of real-time "
                "checking (-otfci=0), models are checked with GRATchk, which was not found. "
                "Build Mallob with -DMALLOB_BUILD_GRATCHK=1 or disable model checking (-otfcm=0).\n"
            });
        }

        return vec.empty(); // all good?
    };

    entry.reader = [](const Parameters& params, const std::vector<std::string>& files, JobDescription& desc) {
        auto reader = SatReader(params, files, params.forceIncrementalTrustedParser());
        // For incremental real-time checking, we need to inject a persisting
        // parser adapter instance into the new SatReader object or in turn
        // extract it after the first parsing.
        bool incParser = (params.onTheFlyChecking() && params.onTheFlyCheckIncremental())
            || params.forceIncrementalTrustedParser();
        if (incParser) {
            auto lock = IncrementalTrustedParserStore::mtxMap.getLock();
            if (IncrementalTrustedParserStore::map.count(desc.getId()))
                reader.setTrustedParser(IncrementalTrustedParserStore::map.at(desc.getId()));
        }
        auto res = reader.read(desc);
        if (incParser) {
            auto lock = IncrementalTrustedParserStore::mtxMap.getLock();
            if (!IncrementalTrustedParserStore::map.count(desc.getId()))
                IncrementalTrustedParserStore::map[desc.getId()] = reader.getTrustedParser();
        }
        if (params.palRup() && !files.empty()) // could be empty if started from preprocessing actor
            StaticStore<std::string>::insert("cnf-#" + std::to_string(desc.getId()), files[0]);
        if (checkModelsWithGratchk(params) && !files.empty())
            StaticStore<std::string>::insert("gratchk-cnf-#" + std::to_string(desc.getId()), files[0]);
        return res;
    };

    entry.creator = [](const Parameters& params, const Job::JobSetup& setup, AppMessageTable& table) -> Job* {
        return new ForkedSatJob(params, setup, table);
    };

    entry.solutionFormatter = [](const Parameters& params, const JobResult& result, const JobProcessingStatistics& stat) {
        auto json = nlohmann::json::array();
        auto model = result.copySolution();
        if (result.result == SAT && params.compressModels()) {
            json = ModelStringCompressor::compress(model);
        } else {
            json = std::move(model);
        }

        //std::stringstream modelString;
        //modelString << "c parse_time " << stat.parseTime << "\n";
        //modelString << "c process_time " << stat.processingTime << "\n";
        //modelString << "c total_response_time " << stat.totalResponseTime << "\n";
        //json.push_back(modelString.str());
        return json;
    };

    entry.cleaner = [](const Parameters& params) {
        if (params.proofDirectory.isSet() && params.proofOutputFile.isSet() && !params.injectProofData.isSet()) {
            for (auto file : FileUtils::glob(params.proofDirectory() + "/proof#*/")) {
                FileUtils::rmrf(file);
            }
        }
        if (!params.extMemDiskDirectory().empty()) {
            for (auto file : FileUtils::glob(params.extMemDiskDirectory() + "/disk.*.*")) {
                FileUtils::rmrf(file);
            }
        }
    };

    entry.epilog = [](const Parameters& params, const JobResult& result) {
        // Formally verified checking of a found model (real-time checking with ImpCake)
        auto gratchkCnfPathOpt = StaticStore<std::string>::extractMaybe("gratchk-cnf-#" + std::to_string(result.id));
        if (gratchkCnfPathOpt.has_value() && result.result == SAT) {
            auto model = result.copySolution();
            Witness::extractWitnessFromSolutionVector(model); // strip witness data, if any
            bool verified = GratchkModelChecker::check(result.id, gratchkCnfPathOpt.value(), model);
            // Mark the result to be withheld (see jobResultTransformer)
            if (!verified) StaticStore<bool>::insert("gratchk-rejected-#" + std::to_string(result.id), true);
        }

        auto cnfPathOpt = StaticStore<std::string>::extractMaybe("cnf-#" + std::to_string(result.id));
        if (cnfPathOpt.has_value() && params.palRupSequence.isSet() && result.result == UNSAT) {
            auto cnfPath = cnfPathOpt.value();
            nlohmann::json jsonJob = {
                {"user", "internal"},
                {"name", "palrupchk-" + std::to_string(result.id)},
                {"files",
                    {cnfPath, 
                    params.proofDirectory() + "/proof#" + std::to_string(result.id) + "/"}},
                {"priority", 1.000},
                {"application", "PALRUP"},
                {"incremental", false}
            };
            auto jsonPalrupResult = APIRegistry::get().processBlocking(jsonJob);
        }
    };

    entry.jobResultTransformer = [](const Parameters& params, JobResult& res) {
        // Withhold a model which GRATchk rejected: report UNKNOWN without a solution instead.
        if (StaticStore<bool>::extractMaybe("gratchk-rejected-#" + std::to_string(res.id)).has_value()) {
            LOG(V0_CRIT, "[ERROR] Withholding SAT result of #%i rev. %i: model rejected by GRATchk\n",
                res.id, res.revision);
            res.result = 0; // UNKNOWN
            int noSolution;
            res.setSolutionToSerialize(&noSolution, 0);
            return;
        }
        auto sol = res.copySolution();
        Witness w = Witness::extractWitnessFromSolutionVector(sol);
        res.setSolutionToSerialize(sol.data(), sol.size());
        if (w.valid() && (params.solutionToFile.isSet() || params.logDirectory.isSet())) {
            auto dir = params.solutionToFile.isSet() ? FileUtils::getDirectory(params.solutionToFile())
                : params.logDirectory();
            std::ofstream ofs(dir + "/witness.#" + std::to_string(res.id), ios_base::app);
            ofs << w.cidx << " " << w.result << " "
                << Logger::dataToHexStr((const u8*) w.data, SIG_SIZE_BYTES);
            if (!w.asmpt.empty()) {
                for (int a : w.asmpt) ofs << " " << a;
            }
            ofs << "\n";
        }
    };

    app_registry::registerApplication(entry);
}
