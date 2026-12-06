// remotewm-topology-fixture-generator: emits JSON fixtures for the standard topologies (design §3.3, §39.4).
//   --list                 list fixture names
//   <name>                 print the topology JSON
//   --profile <name>       print the derived topology profile JSON (zones + fingerprint)
//   --out <dir>            write <name>.topology.json and <name>.profile.json for every fixture
//   --check                self-test: every fixture round-trips through JSON and matches its own profile
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "remotewm/layout/json.h"
#include "remotewm/layout/topology.h"

using namespace remotewm::layout;

static int usage() {
    std::fprintf(
        stderr,
        "usage: remotewm-topology-fixture-generator --list | <name> | --profile <name> | --out <dir> | --check\n");
    return 2;
}

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty())
        return usage();
    if (args[0] == "--list") {
        for (const auto& n : standardTopologyNames())
            std::printf("%s\n", n.c_str());
        return 0;
    }
    if (args[0] == "--check") {
        for (const auto& n : standardTopologyNames()) {
            auto t = standardTopology(n);
            if (!t)
                return 1;
            auto back = topologyFromJson(topologyToJson(*t));
            if (!back || fingerprint(*back) != fingerprint(*t)) {
                std::fprintf(stderr, "round trip failed: %s\n", n.c_str());
                return 1;
            }
            auto p = topologyProfileFromJson(topologyProfileToJson(deriveProfile(*t)));
            if (!p || matchProfile(*p, *t).confidence < 0.999) {
                std::fprintf(stderr, "profile check failed: %s\n", n.c_str());
                return 1;
            }
        }
        std::printf("ok: %zu fixtures\n", standardTopologyNames().size());
        return 0;
    }
    if (args[0] == "--out") {
        if (args.size() != 2)
            return usage();
        std::error_code ec;
        std::filesystem::create_directories(args[1], ec);
        for (const auto& n : standardTopologyNames()) {
            auto t = standardTopology(n);
            if (!t)
                return 1;
            std::ofstream a(std::filesystem::path(args[1]) / (n + ".topology.json"));
            a << topologyToJson(*t) << "\n";
            std::ofstream b(std::filesystem::path(args[1]) / (n + ".profile.json"));
            b << topologyProfileToJson(deriveProfile(*t)) << "\n";
            if (!a || !b) {
                std::fprintf(stderr, "cannot write fixtures to %s\n", args[1].c_str());
                return 1;
            }
        }
        return 0;
    }
    const bool profile = args[0] == "--profile";
    if (profile && args.size() != 2)
        return usage();
    auto t = standardTopology(profile ? args[1] : args[0]);
    if (!t) {
        std::fprintf(stderr, "unknown topology '%s' (try --list)\n", (profile ? args[1] : args[0]).c_str());
        return 1;
    }
    std::printf("%s\n", (profile ? topologyProfileToJson(deriveProfile(*t)) : topologyToJson(*t)).c_str());
    return 0;
}
