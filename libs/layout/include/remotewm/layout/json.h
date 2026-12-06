// JSON import/export for topologies, topology profiles and workspace layouts (design Appendix A.2 / A.3 shape).
#pragma once

#include <string>
#include <string_view>

#include "remotewm/base/result.h"
#include "remotewm/layout/solver.h"
#include "remotewm/layout/topology.h"

namespace remotewm::layout {

// {"displays":[{connector,vendor,product,serial,name,logical:[x,y,w,h],pixels:[w,h],scale,rotation,primary,internal,refresh_hz}]}
std::string topologyToJson(const Topology&, int indent = 2);
Result<Topology> topologyFromJson(std::string_view);

// {"topology":{id,name,match:{confidence_required},displays:[{alias,identity,orientation,...}],zones:[{name,display,rect:[x,y,w,h]}]}}
std::string topologyProfileToJson(const TopologyProfile&, int indent = 2);
Result<TopologyProfile> topologyProfileFromJson(std::string_view);

// {"workspace":{id,name,direct_slot,policy:{focus_on_activate,privacy_mode,layout_locked,collapse},zones:[..],
//   tiles:[{endpoint,zone,fit,visibility_priority,...}]}}
std::string workspaceToJson(const WorkspaceLayout&, int indent = 2);
Result<WorkspaceLayout> workspaceFromJson(std::string_view);

}  // namespace remotewm::layout
