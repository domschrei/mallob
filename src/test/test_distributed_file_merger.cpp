
#include <assert.h>
#include <stdlib.h>
#include <cstdio>
#include <fstream>
#include <vector>
#include <functional>

#include "comm/msg_queue/message_queue.hpp"
#include "data/job_description.hpp"
#include "util/random.hpp"
#include "util/logger.hpp"
#include "util/sys/timer.hpp"
#include "comm/mympi.hpp"
#include "util/params.hpp"
#include "app/sat/proof/merging/distributed_proof_merger.hpp"
#include "util/sys/watchdog.hpp"
#include "app/sat/proof/lrat_line.hpp"
#include "app/sat/proof/merging/merge_message.hpp"
#include "app/sat/proof/serialized_lrat_line.hpp"
#include "comm/mpi_base.hpp"
#include "comm/msg_queue/message_handle.hpp"
#include "comm/msgtags.h"
#include "util/merge_source_interface.hpp"
#include "util/sys/process.hpp"
#include "util/sys/thread_pool.hpp"
#include "util/sys/buffered_io.hpp"
#include "app/sat/proof/lrat_utils.hpp"

template<typename T>
class LambdaMergeSource : public MergeSourceInterface<T> {
private:
    std::function<bool(T&)> source;
public:
    LambdaMergeSource(std::function<bool(T&)> source) : source(source) {}
    bool pollBlocking(T& output) override {
        return source(output);
    }
    size_t getCurrentSize() const override {
        return 0;
    }
};

const std::string outputFile = "_test_distributed_file_merger.lrat";
const int maxLineCounter = 10000;

void testMerge(int myRank) {

    int lineCounter = 0;

    Parameters params;
    JobDescription desc;
    auto merger = DistributedProofMerger(params, desc, MPI_COMM_WORLD, 5, new LambdaMergeSource<SerializedLratLine>(
        [&](SerializedLratLine& out) {
            if (lineCounter == maxLineCounter) {
                return false;
            }
            lineCounter++;
            LratLine line;
            line.id = MyMpi::size(MPI_COMM_WORLD)*(maxLineCounter - lineCounter + 1) + myRank + 1;
            line.literals.push_back(lineCounter);
            line.hints.push_back(myRank+1);
            out = SerializedLratLine(line);
            return true;
        }
    ), outputFile);
    merger.setNumOriginalClauses(1);

    MyMpi::getMessageQueue().registerCallback(MSG_ADVANCE_DISTRIBUTED_FILE_MERGE, [&](MessageHandle& h) {
        MergeMessage msg; msg.deserialize(h.getRecvData());
        merger.handle(h.source, msg);
    });

    while (!merger.readyToMerge());
    merger.beginMerge();

    Watchdog watchdog(true, 1000, Timer::elapsedSeconds());
    while (true) {
        MyMpi::getMessageQueue().advance();
        merger.advance();
        if (merger.finished() && merger.allProcessesFinished()) break;
        watchdog.reset(Timer::elapsedSeconds());
    }
    LOG(V2_INFO, "Done, exiting\n");
}

// Reads the merged proof at rank 0 and checks that it contains each produced line
// exactly once, in increasing order of IDs, with unchanged content.
void verifyOutput(int nbRanks) {
    std::ifstream ifs(outputFile, std::ios_base::binary);
    assert(ifs.good());
    BufferedFileReader bufread(ifs);
    lrat_utils::ReadBuffer buf(bufread);
    LratLine line;
    long nbAdditions = 0;
    long lastId = 0;
    while (lrat_utils::readLine(buf, line)) {
        if (line.isDeletionStatement()) continue;
        // ID = nbRanks*(maxLineCounter - counter + 1) + rank + 1, see testMerge()
        assert(line.id > lastId || log_return_false("[ERROR] ID %ld after %ld\n", line.id, lastId));
        lastId = line.id;
        int rank = (line.id - 1) % nbRanks;
        int counter = maxLineCounter + 1 - (line.id - 1) / nbRanks;
        assert(line.literals.size() == 1 && line.literals[0] == counter);
        assert(line.hints.size() == 1 && line.hints[0] == rank+1);
        nbAdditions++;
    }
    LOG(V2_INFO, "%ld clause additions read, last ID %ld\n", nbAdditions, lastId);
    assert(nbAdditions == (long) nbRanks * maxLineCounter);
    remove(outputFile.c_str());
}

int main(int argc, char *argv[]) {

    MyMpi::init();
    Timer::init();
    int rank = MyMpi::rank(MPI_COMM_WORLD);

    Process::init(rank);

    Random::init(rand(), rand());
    Logger::init(rank, V5_DEBG);

    Parameters params;
    params.init(argc, argv);
    MyMpi::setOptions(params);

    ProcessWideThreadPool::init(4);

    testMerge(rank);
    MPI_Barrier(MPI_COMM_WORLD);
    if (rank == 0) verifyOutput(MyMpi::size(MPI_COMM_WORLD));

    MPI_Finalize();
}