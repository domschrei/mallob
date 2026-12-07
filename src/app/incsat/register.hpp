
#pragma once

#include "app/app_registry.hpp"
#include "app/incsat/inc_sat_controller.hpp"
#include "core/dtask_tracker.hpp"
#include "data/job_description.hpp"
#include "data/job_processing_statistics.hpp"
#include "interface/api/api_connector.hpp"
#include "util/static_store.hpp"

struct ClientSideIncSatProgram : public app_registry::ClientSideProgram {
    DTaskTracker dTaskTracker;
    std::unique_ptr<IncSatController> solver;
    ClientSideIncSatProgram(const Parameters& params, APIConnector& api, JobDescription& desc, const std::string& problemFile) :
        app_registry::ClientSideProgram(), dTaskTracker(params), solver(
            new IncSatController(params, api, desc, dTaskTracker, params.incrementalSatTasks())
        ) {
        function = [s=&solver, problemFile]() {return s->get()->solveFromIncrementalFile(problemFile);};
    }
    virtual ~ClientSideIncSatProgram() {}
};

void register_mallob_app_incsat() {

    app_registry::AppEntry entry;
    entry.key = "INCSAT";
    entry.type = app_registry::AppEntry::CLIENT_SIDE;

    entry.optionChecker = [&](const Parameters& params, auto& vec) {
        if (params.nonincrementalSatApp() != "SAT" && params.nonincrementalSatApp() != "SATWITHPRE") {
            vec.push_back({&params.nonincrementalSatApp,
                "Non-incremental SAT app must be SAT or SATWITHPRE."
            });
        }
        if (params.onTheFlyChecking() && params.internalStreamProcessor() && params.trivialSolverType() == 0) {
            vec.push_back({&params.trivialSolverType,
                "The internal MiniSat stream processor (-tst=0) does not support on-the-fly checking (-otfc=1); "
                "use CaDiCaL (-tst=1) or disable the internal stream processor (-isp=0)."
            });
        }
        return vec.empty(); // all good?
    };

    entry.reader = [](const Parameters& params, const std::vector<std::string>& files, JobDescription& desc) {
        const std::string NC_DEFAULT_VAL = "BMMMKKK111";
        desc.setAppConfigurationEntry("__NV", NC_DEFAULT_VAL);
        desc.setAppConfigurationEntry("__NC", NC_DEFAULT_VAL);
        desc.beginInitialization(0);
        StaticStore<std::string>::insert("incsat-jobdesc-#" + std::to_string(desc.getId()), files[0]);
        desc.endInitialization();
        return true;
    };

    entry.clientSideProgramCreator = [](const Parameters& params, APIConnector& api, JobDescription& desc) {
        std::string problemFile = StaticStore<std::string>::extract("incsat-jobdesc-#" + std::to_string(desc.getId()));
        return new ClientSideIncSatProgram(params, api, desc, problemFile);
    };

    entry.solutionFormatter = [](const Parameters& params, const JobResult& result, const JobProcessingStatistics& stat) {
        auto json = nlohmann::json::array();
        auto model = result.copySolution();
        if (result.result == SAT && params.compressModels()) {
            json = (ModelStringCompressor::compress(model));
        } else {
            json = (std::move(model));
        }
        //std::stringstream modelString;
        //modelString << "c parse_time " << stat.parseTime << "\n";
        //modelString << "c process_time " << stat.processingTime << "\n";
        //modelString << "c total_response_time " << stat.totalResponseTime << "\n";
        //json.push_back(modelString.str());
        return json;
    };

    app_registry::registerApplication(entry);
}
