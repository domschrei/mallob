
#include <assert.h>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <variant>

#include "app/sat/data/portfolio_sequence.hpp"
#include "app/sat/solvers/solver_portfolio_config.hpp"
#include "util/logger.hpp"
#include "util/sys/timer.hpp"

const char* CONFIG = R"({
  "rules": [
    {
      "backend": "Kissat",
      "selector": { "type": "true" },
      "settings": [
        {"type": "set", "key": "restartint", "value": 100},
        {"type": "set", "key": "sweep", "value": 1}
      ]
    },
    {
      "backend": "Kissat",
      "selector": { "type": "range", "from": 0, "to": 3 },
      "settings": [
        {"type": "set", "key": "restartint", "value": 50}
      ]
    },
    {
      "backend": "CaDiCaL",
      "selector": { "type": "scatter", "start": 1, "step": 2 },
      "settings": [
        {"type": "set", "key": "walk", "value": 1},
        {"type": "set", "key": "elim", "value": 0}
      ]
    },
    {
      "backend": "Lingeling",
      "selector": {
        "type": "and",
        "selectors": [
          { "type": "scatter", "start": 0, "step": 3 },
          { "type": "not", "selector": { "type": "range", "from": 0, "to": 2 } }
        ]
      },
      "settings": [
        {"type": "set", "key": "plain", "value": 1}
      ]
    },
    {
      "backend": "Kissat",
      "selector": {
        "type": "or",
        "selectors": [
          { "type": "range", "from": 5, "to": 5 },
          { "type": "scatter", "start": 10, "step": 4 }
        ]
      },
      "settings": [
        {"type": "configure", "key": "configure", "value": "plain" }
      ]
    }
  ]
})";

// Applies the returned settings in order (later ones overwrite earlier ones)
// and returns the resulting key-value map, with values rendered as strings.
std::map<std::string, std::string> getEffectiveSettings(const SolverPortfolioConfig& config,
        SolverBackendType backend, int index) {
    std::map<std::string, std::string> result;
    for (const auto& setting : config.getConfigurationSettings(backend, PortfolioSequence::DEFAULT, index)) {
        std::string val = std::visit([](const auto& v) {
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::string>) return v;
            else return std::to_string(v);
        }, setting.val);
        result[setting.key] = val;
    }
    return result;
}

int main() {
    Timer::init();
    Logger::init(0, V5_DEBG);

    const std::string file = "_test_solver_portfolio_config.json";
    {
        std::ofstream ofs(file);
        ofs << CONFIG;
    }
    SolverPortfolioConfig config;
    config.parseFromJson({file});
    remove(file.c_str());
    assert(config.ruleCount() == 5);

    // Kissat: "true" rule for all, overridden by "range" rule for 0..3,
    // "or" rule additionally applies to 5, 10, 14, ...
    for (int i = 0; i <= 14; i++) {
        auto s = getEffectiveSettings(config, SolverBackendType::KISSAT, i);
        assert(s.at("sweep") == "1");
        assert(s.at("restartint") == (i <= 3 ? "50" : "100"));
        bool plain = i == 5 || (i >= 10 && (i-10) % 4 == 0);
        assert(s.count("configure") == (plain ? 1 : 0));
        if (plain) assert(s.at("configure") == "plain");
    }

    // CaDiCaL: only odd indices are configured
    for (int i = 0; i <= 5; i++) {
        auto s = getEffectiveSettings(config, SolverBackendType::CADICAL, i);
        if (i % 2 == 1) {
            assert(s.size() == 2);
            assert(s.at("walk") == "1");
            assert(s.at("elim") == "0");
        } else assert(s.empty());
    }

    // Lingeling: multiples of 3, except for 0
    for (int i = 0; i <= 9; i++) {
        auto s = getEffectiveSettings(config, SolverBackendType::LINGELING, i);
        assert(s.size() == ((i == 3 || i == 6 || i == 9) ? 1 : 0));
    }

    // Backends without any rules
    assert(getEffectiveSettings(config, SolverBackendType::MINISAT, 0).empty());

    // The configuration files shipped with Mallob must parse successfully.
    SolverPortfolioConfig shipped;
    shipped.parseFromDirsAndFiles("config/sat/base/,config/sat/", "");
    LOG(V2_INFO, "Parsed %lu rules from config/sat/\n", shipped.ruleCount());
    assert(shipped.ruleCount() > 0);
}
