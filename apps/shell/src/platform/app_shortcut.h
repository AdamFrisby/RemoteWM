#pragma once
#include <QString>

namespace remotewm::shell {
// A local shortcut to the installed CLI, addressed to one endpoint and catalogue entry.
bool saveAppShortcut(const QString& directory, const QString& cli, const QString& name,
                     const QString& endpoint, const QString& appId);
}  // namespace remotewm::shell
