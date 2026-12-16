# AGENTS.md

This file provides guidance to Claude Code and other agents when working with code in this repository.

## Overview

Mallob is a distributed, malleable load balancer and automated reasoning platform written in C++17. It uses MPI for inter-process communication and supports parallel SAT, incremental SAT, MaxSAT, and SMT solving. The build system is CMake; all dependencies are fetched and built under `lib/` via `fetch-and-build.sh` scripts.

Mallob is developed as long-living research software with the aim of benefitting both scientists as well as industrial actors. Its code must be readable and maintainable by humans.

## Build

Always run from the Mallob root directory.

**Full build (all features):**
```bash
bash scripts/setup/cmake-make.sh build
```

**Minimal build (SAT only, no optional deps):**
```bash
MALLOB_MINIMAL=1 bash scripts/setup/cmake-make.sh build
```

**Debug build:**
```bash
bash scripts/setup/cmake-make.sh build -DCMAKE_BUILD_TYPE=DEBUG
```

Useful CMake flags (append to the build command):
- `-DMALLOB_USE_ASAN=1` — AddressSanitizer
- `-DMALLOB_LOG_VERBOSITY=5` — compile in maximum log verbosity
- `-DMALLOB_APP_<APP>=0` — exclude an application engine (e.g., `SMT`, `MAXSAT`)
- `-DMALLOB_USE_<DEP>=0` — exclude a solver backend (e.g., `CADICAL`, `KISSAT`)

After changing libraries under `lib/`, remove old binaries and rebuild:
```bash
rm build/*mallob* && bash scripts/setup/cmake-make.sh build
```

## Running

**Single machine (auto-detects hardware):**
```bash
scripts/run/mallob_local.sh -mono=path/to/problem.cnf
```

**With preset (e.g., SAT competition config):**
```bash
scripts/run/mallob_local.sh $(config/presets/sat-cascading-quick) -mono=instances/r3unsat_300.cnf
```

**Single process, explicit threads:**
```bash
build/mallob -mono=path/to/problem.cnf -t=12 -satsolver=k
```

**Service mode (multi-process, jobs via `.api/`):**
```bash
RDMAV_FORK_SAFE=1 mpirun --bind-to core --map-by ppr:8:node:pe=4 -np 8 build/mallob -t=4
```

All options: `build/mallob --help`

## Tests

**System tests (basic functionality, takes a few minutes):**
```bash
bash scripts/run/systest.sh mono drysched sched osc
```
Prepend `nocleanup=1` to retain logs on failure. Prepend `mpiimpl=mpich` if not using OpenMPI.

**Unit tests** are built as `build/test_<name>` executables and can be run individually:
```bash
build/test_clause_database
build/test_lrat_checker
# etc.
```

## Architecture

### Process roles

Each MPI rank is either a **Worker** (`src/core/worker.cpp`) or a **Client** (`src/core/client.cpp`), initialized in `src/main.cpp`. Workers execute the scheduling and job computation; clients submit jobs and collect results. With `-mono`, rank 0 acts as both.

### Job scheduling

`src/core/scheduling_manager.cpp` drives malleable job scheduling on each worker. Load balancing messages flow through `src/balancing/event_driven_balancer.cpp`. Job trees are built dynamically; job requests propagate via a randomized routing tree (`src/comm/randomized_routing_tree.*`).

### Application engines

Each application lives under `src/app/<appkey>/` and must provide:
- `setup.cmake` — CMake build rules for the app
- `options.hpp` — app-specific program options (extends `src/optionslist.hpp`)
- `register.hpp` — defines `register_mallob_app_<appkey>()` which registers the app via `app_registry::AppEntry`

Applications are registered in `CMakeLists.txt` via `register_mallob_app("appkey")`. The app registry is auto-generated into `src/app/.register_includes.h` and `src/app/.register_commands.h` at cmake time.

**Distributed apps** (e.g., `sat`, `kmeans`, `dummy`): logic runs on all processes where the job is scheduled.
**Client-side apps** (e.g., `maxsat`, `satwithpre`): run only at the client process, but can submit sub-tasks (e.g., SAT queries) to the distributed system.

### SAT engine internals

The SAT application uses a **subprocess model**: the main Mallob process spawns a separate `mallob_sat_process` subprocess per job via shared memory (`src/app/sat/job/sat_shared_memory.hpp`). The dispatcher `mallob_process_dispatcher` manages this. Within the subprocess, `src/app/sat/execution/engine.cpp` runs the solver portfolio; individual solvers run in `SolverThread` instances. Clause sharing between threads is handled by `src/app/sat/sharing/sharing_manager.cpp`.

### MPI communication

All MPI sends go through `MyMpi::isend` (`src/comm/mympi.cpp`). Receiving is event-driven: register a callback via `MessageSubscription` or `CondMessageSubscription` RAII objects (`src/comm/msg_queue/`). MPI communication **must only happen on the main thread**. Message tags are defined in `src/comm/msgtags.h`; always add new tags there.

### Key extension points

| Task | Location |
|---|---|
| Add a new SAT solver | Subclass `PortfolioSolverInterface`; register in `src/app/sat/execution/engine.cpp` |
| Add a program option | `src/optionslist.hpp` (global) or `src/app/<app>/options.hpp` (app-specific) |
| Add a unit test | Create `src/test/test_<name>.cpp`; add `new_test(...)` at the bottom of `CMakeLists.txt` |
| Add a system test | Extend `scripts/run/systest.sh` using helpers from `scripts/run/systest_commons.sh` |
| Add a new application engine | Follow `docs/application_engines.md` |

### Logging and threading utilities

- Use `LOG(V<n>, ...)` for logging; non-main threads should hold their own `Logger` instance (via `Logger::copy`) and use `LOGGER(logger, ...)`.
- Background work: `ProcessWideThreadPool::addTask` or `BackgroundWorker`.
- Synchronization: `Mutex` and `ConditionVariable` in `src/util/sys/threading.hpp`.
- Watchdog: `src/util/sys/watchdog.hpp` — the main thread is watched; barking indicates it was stuck for too long.

## Debugging

- Thread trace files (`mallob_thread_trace_of_*`) are auto-generated on SIGSEGV/SIGABRT; check them first on crashes.
- Sorted log inspection: `cat LOG/*/* | awk 'NF > 1' | sort -s -g | less`
- Look for `[ERROR]` and `[WARN]` in logs; `sysstate` lines appear every second with utilization info.
- Run with valgrind by inserting `valgrind OPTS` between `mpirun OPTS` and `build/mallob OPTS`.
