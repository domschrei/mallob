
#include <assert.h>
#include <vector>

#include "app/sat/data/clause.hpp"
#include "app/sat/job/historic_clause_storage.hpp"
#include "app/sat/sharing/store/adaptive_clause_store.hpp"
#include "util/logger.hpp"
#include "util/random.hpp"
#include "util/sys/process.hpp"
#include "util/sys/thread_pool.hpp"
#include "util/sys/timer.hpp"

void testIntervalOverlap() {
    // identical intervals
    assert(areIntervalsOverlapping(2, 5, 2, 5));
    // partial overlaps (either side)
    assert(areIntervalsOverlapping(1, 4, 3, 6));
    assert(areIntervalsOverlapping(3, 6, 1, 4));
    // one interval strictly contained in the other (either side)
    assert(areIntervalsOverlapping(3, 4, 2, 5));
    assert(areIntervalsOverlapping(2, 5, 3, 4));
    // same begin or same end, different lengths
    assert(areIntervalsOverlapping(2, 3, 2, 5));
    assert(areIntervalsOverlapping(2, 5, 4, 5));
    // disjoint and adjacent intervals (half-open semantics)
    assert(!areIntervalsOverlapping(1, 2, 3, 4));
    assert(!areIntervalsOverlapping(3, 4, 1, 2));
    assert(!areIntervalsOverlapping(1, 3, 3, 5));
    assert(!areIntervalsOverlapping(3, 5, 1, 3));
    LOG(V2_INFO, "Interval overlap tests passed\n");
}

std::vector<int> buildClauseBuffer(const AdaptiveClauseStore::Setup& setup, int epoch, int nbClauses) {
    AdaptiveClauseStore store(setup);
    auto builder = store.getBufferBuilder(nullptr);
    std::vector<int> lits(3);
    for (int i = 0; i < nbClauses; i++) {
        // half of the clauses are re-shared in each epoch (duplicates for the filter),
        // the other half are new
        int base = (i % 2 == 0) ? 1 + 3*i : 1 + 3*(i + 1000*epoch);
        for (int k = 0; k < 3; k++) lits[k] = base + k;
        Mallob::Clause clause(lits.data(), lits.size(), 2);
        bool ok = builder.append(clause);
        assert(ok);
    }
    return builder.extractBuffer();
}

void testConsecutiveImports() {
    AdaptiveClauseStore::Setup setup;
    setup.numLiterals = 1500;
    setup.maxEffectiveClauseLength = 20;
    setup.maxLbdPartitionedSize = 2;
    setup.useChecksums = false;

    // No job is needed as long as no epochs go missing
    // and no requests from children are handled.
    HistoricClauseStorage storage(setup, nullptr);

    for (int epoch = 1; epoch <= 100; epoch++) {
        storage.importSharing(epoch, buildClauseBuffer(setup, epoch, 20));
        storage.handleFinishedTasks();
    }
    // Give the background worker some time to process the remaining tasks
    float deadline = Timer::elapsedSeconds() + 1.0f;
    while (Timer::elapsedSeconds() < deadline) storage.handleFinishedTasks();
    LOG(V2_INFO, "Consecutive import test passed\n");
}

int main() {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V5_DEBG);
    Process::init(0);
    ProcessWideThreadPool::init(1);

    testIntervalOverlap();
    testConsecutiveImports();
}
