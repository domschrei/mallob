
#include <assert.h>
#include <stdlib.h>
#include <algorithm>
#include <vector>

#include "util/hashing.hpp"
#include "app/sat/data/clause.hpp"
#include "util/logger.hpp"
#include "util/random.hpp"
#include "util/robin_hood.hpp"

void testNonCommutativeHashFunctionDistribution() {
    auto hasher = Mallob::NonCommutativeClauseHasher();

    int nbBuckets = 256;
    std::vector<int> buckets(nbBuckets);
    int nbTotal = 100'000;
    for (size_t i = 0; i < nbTotal; i++) {
        int clsLength = (int) (1 + 300*Random::rand());
        std::vector<int> lits;
        for (int k = 0; k < clsLength; k++) {
            lits.push_back((int) (-100'000 + 200'000*Random::rand()));
        }
        Mallob::Clause c(lits.data(), clsLength, 2);
        auto h = hasher(c);
        buckets[h % nbBuckets]++;
    }

    // With 100k clauses and 256 buckets, expected count per bucket is ~390.
    // Allow a wide margin: each bucket must have between 100 and 1000 entries.
    int expected = nbTotal / nbBuckets;
    for (int b = 0; b < nbBuckets; b++) {
        LOG(V2_INFO, "b=%i\tn=%i\tr=%.3f\n", b, buckets[b], buckets[b]/(float)nbTotal);
        assert(buckets[b] >= expected/4);
        assert(buckets[b] <= expected*4);
    }
}

int main() {
    Random::init(rand(), rand());
    Logger::init(0, V2_INFO);
    testNonCommutativeHashFunctionDistribution();
}
