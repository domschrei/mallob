
#include <assert.h>
#include <stdlib.h>
#include <string>
#include <initializer_list>
#include <memory>

#include "util/random.hpp"
#include "app/sat/parse/sat_reader.hpp"
#include "util/logger.hpp"
#include "util/sys/timer.hpp"
#include "app/app_registry.hpp"
#include "data/job_description.hpp"
#include "util/params.hpp"

void testIncrementalExample(Parameters& params) {

    JobDescription desc(1, 1, app_registry::getAppId("SAT"), true);
    desc.setIncremental(true);
    std::string f = "instances/incremental/entertainment08-0.cnf";
    SatReader r(params, f);
    bool ok = r.read(desc);
    assert(ok);

    auto exported = desc.getSerialization(0);

    JobDescription imported(1, 1, app_registry::getAppId("SAT"), true);
    imported.setIncremental(true);
    imported.deserialize(exported);
    assert(desc.getFormulaPayloadSize(0) == imported.getFormulaPayloadSize(0));
    for (size_t i = 0; i < desc.getFormulaPayloadSize(0); i++)
        assert(desc.getFormulaPayload(0)[i] == imported.getFormulaPayload(0)[i]);

    f = "instances/incremental/entertainment08-1.cnf";
    SatReader r2(params, f);
    JobDescription update(1, 1, app_registry::getAppId("SAT"), true);
    update.setIncremental(true);
    update.setRevision(1);
    ok = r2.read(update);
    assert(ok);
    exported = update.getSerialization(1);
    JobDescription imported1(1, 1, app_registry::getAppId("SAT"), true);
    imported1.setIncremental(true);
    imported1.deserialize(exported);
    assert(imported1.getRevision() == 1);
    assert(update.getFormulaPayloadSize(1) > 0);
    assert(update.getFormulaPayloadSize(1) == imported1.getFormulaPayloadSize(1));
    for (size_t i = 0; i < update.getFormulaPayloadSize(1); i++)
        assert(update.getFormulaPayload(1)[i] == imported1.getFormulaPayload(1)[i]);
}

int main(int argc, char *argv[]) {

    Timer::init();
    Random::init(rand(), rand());
    Logger::init(0, V5_DEBG);

    Parameters params;
    params.init(argc, argv);

    testIncrementalExample(params);
}