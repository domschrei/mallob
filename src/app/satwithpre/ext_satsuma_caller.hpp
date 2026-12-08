
#pragma once

#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <sstream>
#include <asm/termbits.h>  /* Definition of constants */
#include <sys/ioctl.h>

#include "app/satwithpre/sat_preprocess_actor.hpp"
#include "data/job_description.hpp"
#include "scheduling/core_allocator.hpp"
#include "util/logger.hpp"
#include "util/params.hpp"
#include "util/string_utils.hpp"
#include "util/sys/subprocess.hpp"
#include "util/sys/thread_pool.hpp"
#include <fstream>
#include <future>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

class ExtSatsumaCaller : public SatPreprocessActor {

private:
    std::string _in_path;
    std::string _out_path;

    pid_t _pid {0};

    std::future<void> _fut_in;
    std::future<void> _fut_out;

    int _orig_nb_vars;
    int _orig_nb_cls;
    volatile bool _received_empty_clause {false};
    volatile bool _simplification_achieved {false};

public:
    ExtSatsumaCaller(const Parameters& params, const JobDescription& desc, const std::string& name, const std::vector<int>* formula) :
        SatPreprocessActor(params, name, formula) {

        _proof_format = "sr";

        std::string basePath = TmpDir::getMachineLocalTmpDir() + "/edu.kit.iti.mallob."
            + std::to_string(Proc::getPid()) + "."
            + std::to_string(desc.getId()) + "." + name + ".";
        std::ostringstream oss;
        oss << static_cast<const void*>(this);
        basePath += oss.str() + ".";

        _in_path = basePath + "in.pipe.cnf";
        _out_path = basePath + "out.pipe.cnf";

        int res;
        res = mkfifo(_in_path.c_str(), 0666);
        if (res == -1) abort();
        res = mkfifo(_out_path.c_str(), 0666);
        if (res == -1) abort();
        LOG(V4_VVER, "%s pipes created\n", getName());
    }
    ~ExtSatsumaCaller() {
        if (_fut_prepro.valid()) _fut_prepro.get();
    }

    void preprocessAsync() override {

        _fut_in = ProcessWideThreadPool::get().addTask([&]() {
            loadFormulaToPipe();
        });
        _fut_out = ProcessWideThreadPool::get().addTask([&]() {
            readPreprocessedFormula();
        });

        CoreAllocator::Allocation ca(1);
        std::string cmd = std::string("run-satsuma.sh ")
            + MALLOB_SUBPROC_DISPATCH_PATH + " " + _in_path + " " + _out_path + " "
            + (_params.logDirectory.isSet() ? (_params.logDirectory() + "/satsuma.txt") : "/dev/null")
            + (_params.savePreprocessingProofs() ? " " + _params.proofDirectory() + "/tmp/" + _name + ".sr" : "");
        Subprocess subSatsuma(_params, cmd, false);

        LOG(V4_VVER, "%s Calling Satsuma: %s\n", getName(), cmd.c_str());
        _pid = subSatsuma.start();
        LOG(V4_VVER, "%s started, pid %i\n", getName(), _pid);

        _fut_prepro = ProcessWideThreadPool::get().addTask([&]() {
            _fut_in.get();
            _fut_out.get();
            if (_pid < 0) _result = ERROR;
            else if (_received_empty_clause) _result = UNSAT;
            else if (_simplification_achieved) _result = SIMPLIFIED;
            else _result = NONE;
            LOG(V4_VVER, "%s result %i\n", getName(), _result);
        });
    }

    std::vector<int>&& getPreprocessedFormula() override {
        assert(!_output_cnf.empty());
        assert(_output_cnf[0] != 0);
        LOG(V4_VVER, "%s Returning preprocessed formula of size %lu : %s\n", getName(),
            _output_cnf.size(), StringUtils::getSummary(_output_cnf).c_str());
        return std::move(_output_cnf);
    }

    void reconstructSolution(std::vector<int>& sol) override {
        sol.resize(nbInputVars() + 1);
    }

    void interrupt() override {
        if (!_fut_prepro.valid() || _result != PENDING) return;
        if (_pid > 0) {
            LOG(V2_INFO, "%s TERMINATE pid=%i\n", getName(), _pid);
            Process::terminate(_pid);
            Process::resume(_pid);
            return;
        }
    }

private:
    void loadFormulaToPipe() {

        LOG(V4_VVER, "%s Loading formula (%i,%i) to Satsuma pipe ...\n", getName(), nbInputVars(), nbInputClauses());

        assert(nbInputVars() > 0 && nbInputVars() < 1'000'000'000);

        std::ofstream ofs(_in_path.c_str());

        _orig_nb_vars = nbInputVars();
        _orig_nb_cls = nbInputClauses();
        LOG(V4_VVER, "%s Writing p cnf %i %i\n", getName(), _orig_nb_vars, _orig_nb_cls);

        ofs << "p cnf " << _orig_nb_vars << " " << _orig_nb_cls << "\n";
        for (int i = 0; i+2 < _input_cnf->size(); i++) {
            int lit = _input_cnf->at(i);
            ofs << lit << (lit==0 ? "\n" : " ");
        }
        // ofs << "X";
        ofs.flush();

        LOG(V4_VVER, "%s Forwarded %lu lits to Satsuma\n", getName(), _input_cnf->size()-2);
    }

    static int firstValueAfterEq(const std::string& s) {
        std::size_t pos = s.find('=');
        if (pos == std::string::npos)
            throw std::runtime_error("no '=' found");
        return std::stoi(s.substr(pos + 1));   // throws std::invalid_argument if no number follows
    }

    void readPreprocessedFormula() {

        LOG(V2_INFO, "%s opening results pipe\n", getName());
        std::ifstream ifs(_out_path);
        
        std::string line;
        bool lastLitZero = true;
        int outputLits = 0;
        int nbVars, nbClauses;
        while (std::getline(ifs, line)) {
            if (line.empty() || line[0] == 'c') continue;

            if (line[0] == 'p') {
                std::istringstream iss(line);
                std::string p, cnf;
                iss >> p >> cnf >> nbVars >> nbClauses;
                continue;
            }

            std::istringstream iss(line);
            int lit;
            while (iss >> lit) {
                _output_cnf.push_back(lit);
                if (lit == 0 && lastLitZero) {
                    LOG(V4_VVER, "%s reported empty clause\n", getName());
                    _received_empty_clause = true;
                }
                lastLitZero = lit == 0;
                outputLits++;
            }
        }
        _output_cnf.push_back(nbVars);
        _output_cnf.push_back(nbClauses);
        ifs.close();
        _simplification_achieved = (nbVars != _orig_nb_vars || nbClauses != _orig_nb_cls
            || _output_cnf.size() != _input_cnf->size());

        // These is the actual formula returned by Satsuma, but we won't necessarily forward it to the next actor
        // if we determine that Satsuma didn't (sufficiently) simplify
        LOG(V2_INFO, "Satsuma found vars %i\n", nbVars);
        LOG(V2_INFO, "Satsuma found cls  %i\n", nbClauses);

        if (_params.logDirectory.isSet() && _params.preprocessSolverDeterminesSimplification()) {
            LOG(V2_INFO, "Satsuma symmetry report being written...\n");
            // We need to wait until satsuma has fully written its report, and not cut in early
            if (_pid >0) {
                while (!Process::didChildExit(_pid)) {
                    usleep(100);
                }
            }
            std::string satsuma_logfile = _params.logDirectory() + "/satsuma.txt";
            std::ifstream ifs_logfile(satsuma_logfile.c_str());
            LOG(V2_INFO, "Satsuma symmetry report opened\n");
            std::string logline;
            int symm_units = -1;
            int symm_binary = -1;
            while (std::getline(ifs_logfile, logline)) {
                if (logline.find("c symmetry_units") != std::string::npos) {
                    symm_units = firstValueAfterEq(logline);
                    LOG(V2_INFO, "Satsuma found symm_units %i\n", symm_units);
                }
                if (logline.find("c symmetry_binary") != std::string::npos) {
                    symm_binary = firstValueAfterEq(logline);
                    LOG(V2_INFO, "Satsuma found symm_binary %i\n", symm_binary);
                }
                // LOG(V2_INFO, "NOW READING FROM SATSUMA.TXT: %s\n", logline.c_str());
            }
            // Overwrite the previous rough decision on whether simplification was achived
            // with the more detailed information from satsuma itself
            _simplification_achieved = (symm_units > 0 || symm_binary > 0);
            if (symm_units == -1  || symm_binary == -1) {
                LOG(V0_CRIT, "[ERROR] Could not read symmetry metrics in Satsumas report!\n");
                _simplification_achieved = false;
            }
        }
        LOG(V4_VVER, "%s Received %i lits from Satsuma; simplification: %s\n", getName(), outputLits,
            _simplification_achieved ? "yes" : "no");
    }
};
