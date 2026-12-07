
#pragma once

#include <atomic>
#include <set>
#include <vector>

#include "app/sat/execution/solver_setup.hpp"
#include "app/sat/solvers/portfolio_solver_interface.hpp"

struct Yals;

// TaSSAT: stochastic local search (SLS) SAT solver with weight transfer, based on YalSAT.
// https://github.com/solimul/tassat
// As an SLS solver, TaSSAT can only find satisfying assignments. (It reports UNSAT only
// if the formula trivially contains an empty clause after unit propagation.)
// It neither exports nor imports clauses and does not support incremental solving.
class TaSSAT : public PortfolioSolverInterface {

public:
	TaSSAT(const SolverSetup& setup);
	~TaSSAT() override;

	int getVariablesCount() override {return _max_var;}
	int getSplittingVariable() override {return 0;}
	void setPhase(const int var, const bool phase) override;
	SatResult solve(size_t numAssumptions, const int* assumptions) override;
	std::vector<int> getSolution() override;
	std::set<int> getFailedAssumptions() override {return {};}

	void addLiteral(int lit) override;
	void setLearnedClauseCallback(const LearnedClauseCallback& callback) override {} // no clause export
	void writeStatistics(SolverStatistics& stats) override {}

	void diversify(int seed) override;
	void addConfigurationSetting(Setting setting) override;
	int getNumOriginalDiversifications() override {return 1;}

	bool supportsIncrementalSat() override {return false;}
	bool exportsConditionalClauses() override {return false;}
	void cleanUp() override {}

protected:
	void setSolverInterrupt() override {_interrupted = true;}
	void unsetSolverInterrupt() override {_interrupted = false;}

private:
	Yals* _solver;
	int _max_var {0};
	std::atomic_bool _interrupted {false};

	friend int tassatTerminateCallback(void* state);
};
