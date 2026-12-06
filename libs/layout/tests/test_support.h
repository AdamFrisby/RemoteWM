#pragma once

#include <gtest/gtest.h>

#include <string>

#include "remotewm/layout/json.h"
#include "remotewm/layout/solver.h"
#include "remotewm/layout/topology.h"

namespace remotewm::layout::test {

inline Topology topo(const char* name) {
    auto t = standardTopology(name);
    EXPECT_TRUE(t.has_value()) << name;
    return t ? *t : Topology{};
}

// Appendix A.3 workspace, as JSON.
inline const char* kCodeWorkspaceJson = R"({
 "workspace": {
  "name": "Code", "direct_slot": 1,
  "policy": {"focus_on_activate": "main-linux", "privacy_mode": false, "layout_locked": true},
  "tiles": [
   {"endpoint": "main-linux", "zone": "Centre/Main", "fit": "contain"},
   {"endpoint": "windows-workstation", "zone": "Centre/Secondary", "fit": "contain"},
   {"endpoint": "gpu-host", "zone": "Left/Full", "fit": "cover", "visibility_priority": "low"},
   {"endpoint": "mac-build", "zone": "Right/Full", "fit": "contain"}
  ]}})";

inline WorkspaceLayout codeWorkspace() {
    auto w = workspaceFromJson(kCodeWorkspaceJson);
    EXPECT_TRUE(w.has_value()) << (w ? "" : w.error().message);
    return w ? *w : WorkspaceLayout{};
}

inline const SolvedTile& tileOf(const SolvedLayout& l, const std::string& endpoint) {
    for (const auto& t : l.tiles)
        if (t.endpointAlias == endpoint)
            return t;
    ADD_FAILURE() << "no tile for " << endpoint;
    static SolvedTile none;
    return none;
}

inline SolvedLayout solveOk(const WorkspaceLayout& ws, const TopologyProfile& p, const Topology& t,
                            TemporaryState temp = {}) {
    SolveInput in;
    in.workspace = &ws;
    in.profile = &p;
    in.current = &t;
    in.temp = std::move(temp);
    auto r = solve(in);
    EXPECT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    return r ? *r : SolvedLayout{};
}

}  // namespace remotewm::layout::test
