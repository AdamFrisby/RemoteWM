// PRIVATE to the engine (and its unit tests): writes a SettingsPlan into FreeRDP's rdpSettings.
// Kept separate from engine.cpp so the exact mapping (security, gateway, monitors, rdpsnd,
// drive redirection) can be asserted against a real rdpSettings object without a connection.
#pragma once
#include <freerdp/settings.h>

#include "remotewm/rdp/logic.h"

namespace remotewm::rdp {

// Name of our rdpsnd device plugin ("sys:remotewm"), resolved by the engine's addin provider.
inline constexpr const char* kRdpsndSubsystem = "remotewm";

// Returns false if any setting could not be written. Never stores a password.
bool applySettingsPlan(rdpSettings* settings, const SettingsPlan& plan);

}  // namespace remotewm::rdp
