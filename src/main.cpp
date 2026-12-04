
#include <cstdlib>
#include <stdlib.h>
#include <unistd.h>
#include <assert.h>
#include <ctype.h>
#include <iostream>
#include <string>
#include <exception>
#include <initializer_list>
#include <list>
#include <memory>
#include <thread>
#include <vector>

#include "app/sat/proof/impcheck_program_lookup.hpp"
#include "comm/distributed_termination.hpp"
#include "comm/mympi.hpp"
#include "core/mono_job.hpp"
#include "interface/api/api_registry.hpp"
#include "interface/api/rank_specific_file_fetcher.hpp"
#include "scheduling/core_allocator.hpp"
#include "util/sys/subprocess.hpp"
#include "util/sys/timer.hpp"
#include "util/logger.hpp"
#include "util/random.hpp"
#include "util/params.hpp"
#include "util/sys/process.hpp"
#include "util/sys/proc.hpp"
#include "core/worker.hpp"
#include "core/client.hpp"
#include "util/sys/thread_pool.hpp"
#include "interface/api/job_streamer.hpp"
#include "comm/host_comm.hpp"
#include "util/sys/tmpdir.hpp"
#include "comm/msg_queue/message_queue.hpp"
#include "interface/api/api_connector.hpp"
#include "interface/json_interface.hpp"
#include "util/option.hpp"
#include "util/sys/background_worker.hpp"
#include "util/sys/fileutils.hpp"
#include "util/sys/terminator.hpp"
#include "app/.register_includes.h"

#ifndef MALLOB_VERSION
#define MALLOB_VERSION "(dbg)"
#endif

#ifndef MALLOB_SUBPROC_DISPATCH_PATH
#define MALLOB_SUBPROC_DISPATCH_PATH ""
#endif

std::unique_ptr<MonoJob> monoJob {nullptr};

inline bool doTerminate(Parameters& params, int rank) {
    
    bool terminate = false;
    if (Terminator::isTerminating(/*fromMainThread=*/true)) {
        terminate = true;
        MyMpi::broadcastExitSignal();
    }
    if ((monoJob && monoJob->done()) || (params.timeLimit() > 0 && Timer::elapsedSecondsCached() > params.timeLimit())) {
        terminate = true;
        MyMpi::broadcastExitSignal();
    }
    if (terminate) {
        if (rank == 0) {
            LOG(V2_INFO, "Terminating.\n");
        } else {
            LOG(V3_VERB, "Terminating.\n");
        }
        Terminator::setTerminating();
        return true;
    }
    return false;
}

void doMainProgram(MPI_Comm& commWorkers, MPI_Comm& commClients, Parameters& params, DistributedTermination& distTerm) {

    // Determine which role(s) this PE has
    bool isWorker = commWorkers != MPI_COMM_NULL;
    bool isClient = commClients != MPI_COMM_NULL;
    if (isWorker) LOG(V4_VVER, "I am worker #%i\n", MyMpi::rank(commWorkers));
    if (isClient) LOG(V4_VVER, "I am client #%i\n", MyMpi::rank(commClients));

    // Create worker and client as necessary
    Worker* worker = isWorker ? new Worker(commWorkers, params) : nullptr;
    Client* client = isClient ? new Client(commClients, params) : nullptr;
    
    // Initialize worker and client as necessary (background threads, callbacks, ...)
    if (isWorker) worker->init();
    if (isClient) client->init();
    int myRank = MyMpi::rank(MPI_COMM_WORLD);

    // Deposit information to coordinate the creation of an intra-machine communicator
    HostComm hostComm(commWorkers, params);
    hostComm.depositInformation();

    LOG(V5_DEBG, "Global init barrier ...\n");
    MPI_Barrier(MPI_COMM_WORLD);
    LOG(V5_DEBG, "Passed global init barrier\n");

    // Create intra-machine communicator (collective operation)
    hostComm.create();
    if (isWorker) worker->setHostComm(hostComm);

    // If job streaming is enabled, initialize a corresponding job streamer
    JobStreamer* streamer = nullptr;
    if (params.jobTemplate.isSet() && isClient) {
        streamer = new JobStreamer(params, APIRegistry::get(), client->getInternalRank());
    }

    // If a client application is provided, run this application in (a) separate thread(s)
    std::list<BackgroundWorker> clientAppWorkers;
    if (params.clientApplication.isSet() && isClient) {
        int internalClientRank = MyMpi::rank(commClients);
        int nbThreads = params.clientAppThreads();
        for (size_t i = internalClientRank*nbThreads; i < (internalClientRank+1)*nbThreads; ++i) {
            clientAppWorkers.emplace_back();
            clientAppWorkers.back().run([&, i]() {
                RankSpecificFileFetcher fetcher(i);
                assert(params.logDirectory.isSet());
                std::string appCmd = fetcher.get(params.clientApplication());
                //+ " 2>&1 > " + params.logDirectory() + "/clientapp." + std::to_string(i);
                Subprocess subproc(params, appCmd, false);
                pid_t res = subproc.start();
            });
        }
    }

    // If mono solving mode is enabled, introduce the singular job to solve
    if (params.monoFilename.isSet() && isClient && MyMpi::rank(commClients) == 0) {
        monoJob.reset(new MonoJob(params));
        monoJob->submitFirst();
    }

    // Main loop
    while (true) {

        // update cached timing
        Timer::cacheElapsedSeconds();

        // Advance worker and client logic
        if (isWorker) worker->advance();
        if (isClient) client->advance();

        // Advance message queue and run callbacks for done messages
        MyMpi::getMessageQueue().advance();

        // Check termination
        if (distTerm.triggered())
            Terminator::setTerminating();
        if (monoJob && monoJob->done() && (!worker || !worker->hasJobsLeftToDelete()))
            Terminator::setTerminating();
        if (params.timeLimit() > 0 && Timer::elapsedSecondsCached() > params.timeLimit())
            Terminator::setTerminating();
        if (Terminator::isTerminating(true)) {
            distTerm.trigger(); // if not triggered already
            // Wait until the exit signal came down from rank 0 and was forwarded to this rank's
            // children. Leaving earlier can make this rank miss the signal, leaving its children
            // (and their subtrees) running forever.
            while (!distTerm.confirmed()) {
                MyMpi::getMessageQueue().advance();
                if (params.sleepMicrosecs() > 0) usleep(params.sleepMicrosecs());
            }
            break;
        }

        // Sleep and/or yield thread
        if (params.sleepMicrosecs() > 0) usleep(params.sleepMicrosecs());
        if (params.yield()) std::this_thread::yield();
    }

    // Clean up
    if (streamer) delete streamer;
    if (isWorker) delete worker;
    if (isClient) delete client;
}

void longStartupWarnMsg(int rank, const char* msg) {
    if (Timer::elapsedSeconds() >= 10) 
        std::cout << Timer::elapsedSeconds() << " " << rank << " " << std::string(msg) << std::endl;
}

void printBanner() {
    // Output program banner (only the PE of rank zero)
    LOG_OMIT_PREFIX(V2_INFO, "c \nc Mallob - Malleable Load Balancer - Massively Parallel Logic Backend\n"
        "c \nc Core system:\n"
        "c (C) 2018-2026 Dominik Schreiber, Karlsruhe Institute of Technology\n"
        "c (C) 2025-2026 Niccolò Rigi-Luperti, Karlsruhe Institute of Technology\n");
    auto copyrightInfo = app_registry::getCombinedCopyrightInformation();
    if (!copyrightInfo.empty()) {
        LOG_OMIT_PREFIX(V2_INFO, "%s", copyrightInfo.c_str());
    }
}

int main(int argc, char *argv[]) {
    
    MyMpi::init();
    Timer::init();
    Proc::nameThisThread("MainThread");

    // cout << "Ex 2 Branch" << endl;

    int numNodes = MyMpi::size(MPI_COMM_WORLD);
    int rank = MyMpi::rank(MPI_COMM_WORLD);

    longStartupWarnMsg(rank, "Init'd MPI");

    // Register all applications which were compiled into Mallob
    #include "app/.register_commands.h"

    Parameters params;
    params.init(argc, argv);
    if (rank == 0 && !params.quiet()) printBanner();

    longStartupWarnMsg(rank, "Init'd params");

    // Initialize bookkeeping of child processes and signals
    Process::init(rank, params.traceDirectory());
    TmpDir::init(rank, params.tmpDirectory());

    longStartupWarnMsg(rank, "Init'd process");

    Logger::LoggerConfig logConfig;
    logConfig.rank = rank;
    logConfig.verbosity = params.verbosity();
    logConfig.coloredOutput = params.coloredOutput();
    logConfig.flushFileImmediately = params.immediateFileFlush();
    logConfig.quiet = params.quiet();
    if (params.zeroOnlyLogging() && rank > 0) logConfig.quiet = true;
    logConfig.cPrefix = params.monoFilename.isSet();
    std::string logDirectory = params.logDirectory();
    std::string logFilename = "log." + std::to_string(rank);
    logConfig.logDirOrNull = logDirectory.empty() ? nullptr : &logDirectory;
    logConfig.logFilenameOrNull = &logFilename;
    Logger::init(logConfig);

    longStartupWarnMsg(rank, "Init'd logger");

    MyMpi::setOptions(params);

    longStartupWarnMsg(rank, "Init'd message queue");

    if (rank == 0)
        LOG(V2_INFO, "Program options: %s\n", params.getParamsAsString().c_str());
    if (params.help()) {
        // Help requested or no job input provided
        if (rank == 0) {
            params.printUsage();
        }
        MPI_Finalize();
        Process::doExit(0);
    }

    char hostname[1024];
	gethostname(hostname, 1024);
    LOG(V3_VERB, "Mallob %s pid=%lu on host %s\n", MALLOB_VERSION, Proc::getPid(), hostname);

    // Global and local seed, such that all nodes have access to a synchronized randomness
    // as well as to an individual randomness that differs among nodes
    Random::init(numNodes+params.seed(), rank+params.seed());

    // Perform pre-execution cleanup of any previous runs
    if (params.preCleanup()) {
        LOG(V2_INFO, "Cleaning up pre-execution\n");

        for (std::string subprocName : {
            std::string(MALLOB_SUBPROC_DISPATCH_PATH"mallob_sat_process"),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetParserExecutablePath(true),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetParserExecutablePath(false),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetCheckerExecutablePath(true),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetCheckerExecutablePath(false),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetConfirmerExecutablePath(true),
            MALLOB_SUBPROC_DISPATCH_PATH + ImpCheckProgramLookup::tryGetConfirmerExecutablePath(false)
        }) {
            std::string cmd = "killall -9 " + subprocName + " 2>/dev/null";
            LOG(V5_DEBG, "Killing old subprocesses: \"%s\"\n", cmd.c_str());
            (void) system(cmd.c_str());
        }

        auto doRemove = [&](const std::string& fileOrDir) {
            LOG(V2_INFO, "Remove %s\n", fileOrDir.c_str());
            FileUtils::rmrf(fileOrDir);
        };
        for (auto cleaner : app_registry::getCleaners()) cleaner(params);
        if (!params.traceDirectory().empty()) {
            for (auto file : FileUtils::glob(params.traceDirectory() + "/mallob_thread_trace_of_*")) {
                doRemove(file);
            }
        }
        std::string cmd = "find /dev/shm/ -name 'edu.kit.iti.mallob.*' -print0 | xargs -0 rm 2>/dev/null";
        (void) system(cmd.c_str());
        TmpDir::wipe(true);

        // Wait for all processes to have cleaned up before proceeding
        // (creating new files which shouldn't be cleaned up!)
        MPI_Barrier(MPI_COMM_WORLD);
        LOG(V4_VVER, "Passed cleanup barrier\n");
    }

    std::unique_ptr<DistributedTermination> distTerm (new DistributedTermination()); // RAII

    auto isWorker = [&](int rank) {
        if (params.numWorkers() == -1) return true; 
        return rank < params.numWorkers();
    };
    auto isClient = [&](int rank) {
        if (params.numClients() == -1) return true;
        if (params.monoFilename.isSet()) return rank < params.numClients();
        return rank >= numNodes - params.numClients();
    };

    // Create communicators for clients and for workers
    std::vector<int> clientRanks;
    std::vector<int> workerRanks;
    for (int i = 0; i < numNodes; i++) {
        if (isWorker(i)) workerRanks.push_back(i);
        if (isClient(i)) clientRanks.push_back(i);
    }
    if (rank == 0) LOG(V3_VERB, "%i workers, %i clients\n", workerRanks.size(), clientRanks.size());

    // Initialize thread pool
    int threadPoolSize = 4;
    if (isClient(rank) && isWorker(rank)) threadPoolSize *= 2;
    ProcessWideThreadPool::init(threadPoolSize);
    ProcessWideCoreAllocator::init(params.numThreadsPerProcess());

    MPI_Comm clientComm, workerComm;
    {
        MPI_Group worldGroup;
        MPI_Comm_group(MPI_COMM_WORLD, &worldGroup);
        MPI_Group clientGroup;
        MPI_Group_incl(worldGroup, clientRanks.size(), clientRanks.data(), &clientGroup);
        MPI_Comm_create(MPI_COMM_WORLD, clientGroup, &clientComm);
    }
    if (rank == 0) LOG(V3_VERB, "Created client communicator\n");
    {
        MPI_Group worldGroup;
        MPI_Comm_group(MPI_COMM_WORLD, &worldGroup);
        MPI_Group workerGroup;
        MPI_Group_incl(worldGroup, workerRanks.size(), workerRanks.data(), &workerGroup);
        MPI_Comm_create(MPI_COMM_WORLD, workerGroup, &workerComm);
    }
    if (rank == 0) LOG(V3_VERB, "Created worker communicator\n");
    
    // Execute main program
    try {
        doMainProgram(workerComm, clientComm, params, *distTerm.get());
    } catch (const std::exception& ex) {
        LOG(V0_CRIT, "[ERROR] uncaught \"%s\"\n", ex.what());
        Process::doExit(1);
    } catch (...) {
        LOG(V0_CRIT, "[ERROR] uncaught exception\n");
        Process::doExit(1);
    }

    // Exit properly
    MyMpi::getMessageQueue().close();
    distTerm.reset();
    MPI_Barrier(MPI_COMM_WORLD);
    APIRegistry::close();
    delete &MyMpi::getMessageQueue();
    if (clientComm != MPI_COMM_NULL) MPI_Comm_free(&clientComm);
    if (workerComm != MPI_COMM_NULL) MPI_Comm_free(&workerComm);
    MPI_Finalize();
    TmpDir::wipe(false);
    Process::removeDelayedExitWatchers();
    LOG(V2_INFO, "Exiting happily\n");
}
