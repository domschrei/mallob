
#include "historic_clause_storage.hpp"

// Intervals are half-open: [begin, end)
bool areIntervalsOverlapping(int begin1, int end1, int begin2, int end2) {
    return begin1 < end2 && begin2 < end1;
}
