
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <utility>

#include "util/sys/process.hpp"
#include "util/sys/thread_pool.hpp"
#include "util/random.hpp"
#include "util/logger.hpp"
#include "util/sys/timer.hpp"
#include "app/sat/sharing/store/adaptive_clause_store.hpp"
#include "app/sat/sharing/buffer/buffer_merger.hpp"
#include "app/sat/sharing/buffer/buffer_reducer.hpp"
#include "app/sat/data/clause.hpp"
#include "app/sat/data/clause_comparison.hpp"
#include "app/sat/sharing/buffer/buffer_iterator.hpp"
#include "app/sat/sharing/buffer/buffer_reader.hpp"
#include "app/sat/sharing/store/bucket_label.hpp"
#include "util/hashing.hpp"

bool insertUntilSuccess(AdaptiveClauseStore& cdb, size_t prodId, Clause& c) {
    return cdb.addClause(c);
}

void testSumBucketLabel() {
    LOG(V2_INFO, "Testing sum-mode bucket label ...\n");
    BucketLabel l(BucketLabel::MINIMIZE_SUM_OF_SIZE_AND_LBD, /*maxLbdPartitionedSize=*/5);
    int maxClauseSize = 20;
    while (l.size+l.lbd <= maxClauseSize+2) {
        LOG(V2_INFO, "size=%i lbd=%i\n", l.size, l.lbd);
        l.next();
    }
}

void testMinimal() {
    LOG(V2_INFO, "Minimal test ...\n");

    AdaptiveClauseStore::Setup setup;
    setup.maxEffectiveClauseLength = 10;
    setup.maxLbdPartitionedSize = 5;
    setup.numLiterals = 1500;
    setup.slotsForSumOfLengthAndLbd = false; // default (-gclls=0)

    AdaptiveClauseStore cdb(setup);
    bool success = true;
    int numAttempted = 0;
    cdb.checkTotalLiterals();

    while (success && numAttempted < 10000) {
        std::vector<int> lits = {100+numAttempted, 200+numAttempted, 300+numAttempted, 400+numAttempted};
        LOG(V2_INFO, "%i\n", numAttempted);
        Clause c{lits.data(), (int)lits.size(), 2};
        success = cdb.addClause(c);
        numAttempted++;
        cdb.checkTotalLiterals();
    }
    assert(numAttempted > 1);
    assert(numAttempted < 10000);

    int numExportedClauses, numExportedLits;
    auto buf = cdb.exportBuffer(100000, numExportedClauses, numExportedLits);

    std::string out = "";
    for (int lit : buf) out += std::to_string(lit) + " ";
    LOG(V2_INFO, "BUF: %s\n", out.c_str());

    cdb.checkTotalLiterals();
}

void testMerge() {
    LOG(V2_INFO, "Testing merge of clause buffers ...\n");

    AdaptiveClauseStore::Setup setup;
    setup.maxEffectiveClauseLength = 3;
    setup.maxLbdPartitionedSize = 5;
    setup.numLiterals = 1'500'000;
    setup.slotsForSumOfLengthAndLbd = false; // default (-gclls=0)
    int numBuffers = 4;
    int numClausesPerBuffer = 100000;

    std::vector<std::vector<int>> buffers;
    std::vector<std::vector<int>> clauseLits;
    for (int i = 0; i < numBuffers; i++) {

        AdaptiveClauseStore cdb(setup);
        for (int j = 0; j < numClausesPerBuffer; j++) {
            std::vector<int> lits;
            int clauseSize = 1 + (int)std::round(Random::rand() * (setup.maxEffectiveClauseLength-1));
            for (int l = 0; l < clauseSize; l++) {
                lits.push_back((Random::rand() < 0.5 ? -1 : 1) * (1 + Random::rand()*1000000));
            }
            clauseLits.push_back(std::move(lits));
            int glue = (int)std::round(2 + Random::rand()*(clauseSize-2));
            glue = std::min(glue, clauseSize);
            Clause c{clauseLits.back().data(), clauseSize, glue};
            //log(V5_DEBG, "CLS #%i %s\n", j, c.toStr().c_str());
            insertUntilSuccess(cdb, 0, c);
        }
        
        int numExportedClauses, numExportedLits;
        auto buf = cdb.exportBuffer(100000, numExportedClauses, numExportedLits);
        cdb.checkTotalLiterals();

        auto reader = cdb.getBufferReader(buf.data(), buf.size());
        Clause lastClause;
        ClauseComparator compare(setup.slotsForSumOfLengthAndLbd ?
            (AbstractClauseThreewayComparator*) new LengthLbdSumClauseThreewayComparator(setup.maxEffectiveClauseLength+2) :
            (AbstractClauseThreewayComparator*) new LexicographicClauseThreewayComparator()
        );;
        int clsIdx = 0;
        while (true) {
            auto cls = reader.getNextIncomingClause();
            if (cls.begin == nullptr) break;
            //log(V5_DEBG, "i=%i #%i %s\n", i, clsIdx, cls.toStr().c_str());
            if (lastClause.begin != nullptr) {
                assert(compare(lastClause, cls) || !compare(cls, lastClause) 
                    || log_return_false("%s > %s!\n", lastClause.toStr().c_str(), cls.toStr().c_str()));
            }
            lastClause = cls;
            clsIdx++;
        }
        buffers.push_back(std::move(buf));
        LOG(V2_INFO, "Buffer %i : exported %i clauses\n", i, clsIdx);
    }

    setup.numLiterals = 30'000;
    AdaptiveClauseStore cdb(setup);
    LOG(V2_INFO, "Merging ...\n");
    auto merger = cdb.getBufferMerger(300000);
    for (auto& buffer : buffers) merger.add(cdb.getBufferReader(buffer.data(), buffer.size()));
    std::vector<int> excess;
    auto merged = merger.mergePreservingExcess(excess);
    LOG(V2_INFO, "Merged into buffer of size %ld, excess buffer has size %ld\n", merged.size(), excess.size());

    auto mergedReader = cdb.getBufferReader(merged.data(), merged.size());
    std::unordered_map<std::pair<int, int>, int, IntPairHasher> lengthLbdToNumOccs;
    while (true) {
        auto& c = mergedReader.getNextIncomingClause();
        if (c.begin == nullptr) break;
        lengthLbdToNumOccs[std::pair<int, int>(c.size, c.lbd)]++;
    }
    for (auto& [pair, num] : lengthLbdToNumOccs) {
        auto [len, lbd] = pair;
        LOG(V2_INFO, "#clauses (%i,%i) : %i\n", len, lbd, num);
    }

    /*
    {
        std::string out = "";
        for (int lit : merged) out += std::to_string(lit) + " ";
        LOG(V2_INFO, "MERGED: %s\n", out.c_str());
    }
    {
        std::string out = "";
        for (int lit : excess) out += std::to_string(lit) + " ";
        LOG(V2_INFO, "EXCESS: %s\n", out.c_str());
    }*/
}

void testReduce() {

    LOG(V2_INFO, "Test in-place buffer reduction ...\n");

    AdaptiveClauseStore::Setup setup;
    setup.maxEffectiveClauseLength = 10;
    setup.maxLbdPartitionedSize = 5;
    setup.numLiterals = 1500;
    setup.slotsForSumOfLengthAndLbd = false; // default (-gclls=0)

    AdaptiveClauseStore cdb(setup);
    bool success = true;
    
    const int nbMaxClausesPerSlot = 10;
    int nbClausesThisSlot = 0;
    BufferIterator it(setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);

    while (success) {
        std::vector<int> lits(it.clauseLength);
        for (size_t i = 0; i < lits.size(); i++) {
            lits[i] = 100*nbClausesThisSlot + i + 1;
        }
        Clause c{lits.data(), (int)lits.size(), it.lbd};
        success = cdb.addClause(c);
        nbClausesThisSlot++;
        if (nbClausesThisSlot == nbMaxClausesPerSlot) {
            it.nextLengthLbdGroup();
            nbClausesThisSlot = 0;
        }
    }

    cdb.checkTotalLiterals();
    int numExportedClauses, numExportedLits;
    auto buf = cdb.exportBuffer(100000, numExportedClauses, numExportedLits);
    cdb.checkTotalLiterals();

    {
        auto copiedBuf = buf;
        BufferReducer reducer(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int newSize = reducer.reduce([&](const Mallob::Clause& c) {
            return true;
        });
        copiedBuf.resize(newSize);
        assert(copiedBuf == buf);

        BufferReader reader(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int nbClauses = 0;
        while (reader.getNextIncomingClause().begin != nullptr) nbClauses++;
        assert(nbClauses == numExportedClauses);
    }
    {
        auto copiedBuf = buf;
        BufferReducer reducer(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int newSize = reducer.reduce([&](const Mallob::Clause& c) {
            return false;
        });
        copiedBuf.resize(newSize);

        BufferReader reader(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int nbClauses = 0;
        while (reader.getNextIncomingClause().begin != nullptr) nbClauses++;
        assert(nbClauses == 0);
    }
    {
        auto copiedBuf = buf;
        BufferReducer reducer(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        auto reductor = [&](const Mallob::Clause& c) {
            return c.size == 4 && c.lbd == 3 && c.begin[0] == 1 && c.begin[1] == 2 && c.begin[2] == 3 && c.begin[3] == 4;
        };
        int newSize = reducer.reduce(reductor);
        copiedBuf.resize(newSize);

        BufferReader reader(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int nbClauses = 0;
        while (reader.getNextIncomingClause().begin != nullptr) {
            nbClauses++;
            assert(reductor(*reader.getCurrentClausePointer()));
        }
        assert(nbClauses == 1);
    }
    {
        auto copiedBuf = buf;
        BufferReducer reducer(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        auto reductor = [&](const Mallob::Clause& c) {
            return c.size >= 4;
        };
        int newSize = reducer.reduce(reductor);
        copiedBuf.resize(newSize);

        BufferReader reader(copiedBuf.data(), copiedBuf.size(), setup.maxEffectiveClauseLength, setup.slotsForSumOfLengthAndLbd);
        int nbClauses = 0;
        while (reader.getNextIncomingClause().begin != nullptr) {
            nbClauses++;
            assert(reductor(*reader.getCurrentClausePointer()));
        }
        assert(nbClauses == numExportedClauses - 40);
    }

    //std::string out = "";
    //for (int lit : buf) out += std::to_string(lit) + " ";
    //LOG(V2_INFO, "BUF: %s\n", out.c_str());
}

int main() {
    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V5_DEBG);
    Process::init(0);
    ProcessWideThreadPool::init(1);

    testSumBucketLabel();
    testMinimal();
    testMerge();
    testReduce();
}
