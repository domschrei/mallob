
#pragma once

#include "app/sat/data/clause_metadata.hpp"
#include "util/assert.hpp"

struct BufferIterator {

int maxEffClauseLength;

int clauseLength;
int lbd;

BufferIterator() : maxEffClauseLength(0) {}
BufferIterator(int maxEffClauseLength) : maxEffClauseLength(maxEffClauseLength) {

    clauseLength = 1;
    lbd = 1;
}
BufferIterator(const BufferIterator& other) : maxEffClauseLength(other.maxEffClauseLength), 
    clauseLength(other.clauseLength), lbd(other.lbd) {}

void reset() {
    clauseLength = 1;
    lbd = 1;
}

bool storeWithExplicitLbd(int maxLbdPartitionedSize) const {
    if (clauseLength > maxLbdPartitionedSize) {
        // Slot for all clauses of this length
        return true;
    } else {
        // Exclusive slot for this length-lbd combination
        return false;
    }
}

void nextLengthLbdGroup() {
    // Order clauses by size primary, by LBD secondary
    const int effectiveClauseLength = clauseLength - ClauseMetadata::numInts();
    if (lbd == std::max(1, effectiveClauseLength)) {
        clauseLength++;
        lbd = effectiveClauseLength+1 <= 1 ? 1 : 2;
    } else {
        lbd++;
    }
}

bool operator==(const BufferIterator& other) const {
    return clauseLength == other.clauseLength && lbd == other.lbd;
}

};
