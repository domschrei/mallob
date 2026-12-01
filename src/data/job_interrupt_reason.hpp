
#pragma once

enum JobInterruptReason {
    DONE = 9, USER = 10, LIMIT = 11, SILENT_YIELD = 12
};

constexpr int INTERRUPT_METADATA_SIZE = 3;
