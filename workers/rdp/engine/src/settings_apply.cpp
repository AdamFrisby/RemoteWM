#include "settings_apply.h"

#include <freerdp/channels/rdpdr.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/settings.h>

#include <vector>

namespace remotewm::rdp {

bool applySettingsPlan(rdpSettings* s, const SettingsPlan& plan) {
    if (!s)
        return false;
    bool ok = true;
    auto B = [&](FreeRDP_Settings_Keys_Bool k, bool v) {
        ok = freerdp_settings_set_bool(s, k, v ? TRUE : FALSE) && ok;
    };
    auto U = [&](FreeRDP_Settings_Keys_UInt32 k, std::uint32_t v) { ok = freerdp_settings_set_uint32(s, k, v) && ok; };
    auto S = [&](FreeRDP_Settings_Keys_String k, const std::string& v) {
        ok = freerdp_settings_set_string(s, k, v.empty() ? nullptr : v.c_str()) && ok;
    };
    S(FreeRDP_ServerHostname, plan.host);
    U(FreeRDP_ServerPort, plan.port);
    S(FreeRDP_Username, plan.username);
    S(FreeRDP_Domain, plan.domain);
    S(FreeRDP_Password, {});  // never preloaded: delivered through AuthenticateEx only
    U(FreeRDP_DesktopWidth, plan.width);
    U(FreeRDP_DesktopHeight, plan.height);
    U(FreeRDP_DesktopScaleFactor, plan.desktopScaleFactor);
    U(FreeRDP_DeviceScaleFactor, plan.deviceScaleFactor);
    U(FreeRDP_ColorDepth, plan.colorDepth);
    B(FreeRDP_NlaSecurity, plan.nla);
    B(FreeRDP_TlsSecurity, plan.tls);
    B(FreeRDP_RdpSecurity, plan.rdpSecurity);
    B(FreeRDP_ExtSecurity, false);
    B(FreeRDP_NegotiateSecurityLayer, plan.negotiate);
    B(FreeRDP_SoftwareGdi, true);
    B(FreeRDP_SupportGraphicsPipeline, plan.gfx);
    B(FreeRDP_GfxH264, plan.gfxH264);
    B(FreeRDP_GfxAVC444, plan.gfxH264);
    B(FreeRDP_GfxAVC444v2, plan.gfxH264);
    B(FreeRDP_RemoteFxCodec, plan.remoteFx);
    B(FreeRDP_NSCodec, plan.nsCodec);
    B(FreeRDP_SupportDisplayControl, plan.displayControl);
    B(FreeRDP_DynamicResolutionUpdate, plan.displayControl);
    B(FreeRDP_RedirectClipboard, plan.clipboard);
    B(FreeRDP_AudioCapture, false);
    B(FreeRDP_AutoReconnectionEnabled, plan.autoReconnect);
    B(FreeRDP_ExternalCertificateManagement, plan.externalCertificateManagement);
    B(FreeRDP_IgnoreCertificate, plan.ignoreCertificate);
    B(FreeRDP_AutoAcceptCertificate, false);
    B(FreeRDP_CredentialsFromStdin, false);
    B(FreeRDP_SuppressOutput, true);
    B(FreeRDP_UnicodeInput, true);
    B(FreeRDP_HasHorizontalWheel, true);
    B(FreeRDP_HasExtendedMouseEvent, true);
    B(FreeRDP_HasRelativeMouseEvent, true);
    B(FreeRDP_SupportHeartbeatPdu, true);
    B(FreeRDP_NetworkAutoDetect, true);
    U(FreeRDP_ConnectionType, CONNECTION_TYPE_LAN);
    U(FreeRDP_TcpConnectTimeout, plan.connectTimeoutMs);
    // A path that silently stops delivering (Wi-Fi gone, VPN dropped, the host frozen) ends the transport within
    // ~30-35 s, so core reconnects and the tile shows the outage, instead of a "Live" session with no frames for as
    // long as TCP retransmits (soak finding, docs/testing/soak.md). Keepalive covers an idle link, TCP_USER_TIMEOUT
    // (TcpAckTimeout) data that stays unacknowledged; 30 s rides out a 15-25 s blip (TCP's backed-off retry lands
    // ~25 s after the start of an outage), which 20 s did not.
    B(FreeRDP_TcpKeepAlive, true);
    U(FreeRDP_TcpKeepAliveDelay, 15);
    U(FreeRDP_TcpKeepAliveInterval, 5);
    U(FreeRDP_TcpKeepAliveRetries, 4);
    U(FreeRDP_TcpAckTimeout, 30000);
    if (plan.keyboardLayout)
        U(FreeRDP_KeyboardLayout, plan.keyboardLayout);
    // Keep channel callbacks on the engine thread (one-thread ownership of all engine state).
    B(FreeRDP_SynchronousStaticChannels, true);
    B(FreeRDP_SynchronousDynamicChannels, true);

    // ---- RemoteApp (RAIL, ADR 0011): loads the rail static channel; the start sequence is ours (engine.cpp) ----
    B(FreeRDP_RemoteApplicationMode, plan.remoteApp);
    B(FreeRDP_RemoteAppLanguageBarSupported, plan.remoteApp);
    S(FreeRDP_RemoteApplicationProgram, {});  // never executed by FreeRDP itself

    // ---- multi-monitor (§25.5) ----
    const bool multimon = plan.monitors.size() > 1;
    B(FreeRDP_UseMultimon, multimon);
    B(FreeRDP_ForceMultimon, false);  // only if the server negotiates extended client data
    B(FreeRDP_SpanMonitors, false);
    B(FreeRDP_SupportMonitorLayoutPdu, multimon);
    if (multimon) {
        std::vector<rdpMonitor> ms;
        std::uint32_t idx = 0;
        for (const auto& m : plan.monitors) {
            rdpMonitor r{};
            r.x = m.rect.x;
            r.y = m.rect.y;
            r.width = m.rect.w;
            r.height = m.rect.h;
            r.is_primary = m.primary ? 1u : 0u;
            r.orig_screen = idx++;
            r.attributes.orientation = m.rect.h > m.rect.w ? ORIENTATION_PORTRAIT : ORIENTATION_LANDSCAPE;
            r.attributes.desktopScaleFactor = m.scalePercent;
            r.attributes.deviceScaleFactor = m.scalePercent >= 180 ? 180 : (m.scalePercent >= 140 ? 140 : 100);
            ms.push_back(r);
        }
        ok = freerdp_settings_set_monitor_def_array_sorted(s, ms.data(), ms.size()) && ok;
        B(FreeRDP_HasMonitorAttributes, true);
    } else {
        ok = freerdp_settings_set_pointer_len(s, FreeRDP_MonitorDefArray, nullptr, 0) && ok;
        U(FreeRDP_MonitorCount, 0);
    }

    // ---- RDP Gateway (UC-110) ----
    B(FreeRDP_GatewayEnabled, plan.gatewayEnabled);
    S(FreeRDP_GatewayPassword, {});  // delivered through AuthenticateEx(GW_AUTH_*) only
    S(FreeRDP_GatewayAccessToken, {});
    if (plan.gatewayEnabled) {
        S(FreeRDP_GatewayHostname, plan.gatewayHost);
        U(FreeRDP_GatewayPort, plan.gatewayPort);
        S(FreeRDP_GatewayUsername, plan.gatewayUsername);
        S(FreeRDP_GatewayDomain, plan.gatewayDomain);
        U(FreeRDP_GatewayUsageMethod, TSC_PROXY_MODE_DIRECT);
        U(FreeRDP_GatewayCredentialsSource, TSC_PROXY_CREDS_MODE_USERPASS);
        B(FreeRDP_GatewayUseSameCredentials, plan.gatewayUseSameCredentials);
        B(FreeRDP_GatewayBypassLocal, plan.gatewayBypassLocal);
        B(FreeRDP_GatewayHttpTransport, true);
        B(FreeRDP_GatewayRpcTransport, true);
        B(FreeRDP_GatewayUdpTransport, false);
        B(FreeRDP_GatewayArmTransport, false);
    } else {
        S(FreeRDP_GatewayHostname, {});
        U(FreeRDP_GatewayUsageMethod, TSC_PROXY_MODE_NONE_DIRECT);
    }

    // ---- audio playback (§25.8): rdpsnd, static and dynamic, with our device plugin ----
    B(FreeRDP_AudioPlayback, plan.audioPlayback);
    B(FreeRDP_RemoteConsoleAudio, false);
    if (plan.audioPlayback) {
        const std::string sys = std::string("sys:") + kRdpsndSubsystem;
        const char* const p[] = {RDPSND_CHANNEL_NAME, sys.c_str()};
        ok = freerdp_client_add_static_channel(s, 2, p) && ok;
        ok = freerdp_client_add_dynamic_channel(s, 2, p) && ok;
    }

    // ---- drive redirection (§16.6): exactly one explicit directory, nothing automatic ----
    B(FreeRDP_DeviceRedirection, plan.driveRedirection);
    B(FreeRDP_RedirectDrives, false);
    B(FreeRDP_RedirectHomeDrive, false);
    B(FreeRDP_RedirectSmartCards, false);
    B(FreeRDP_RedirectPrinters, false);
    B(FreeRDP_RedirectSerialPorts, false);
    B(FreeRDP_RedirectParallelPorts, false);
    if (plan.driveRedirection) {
        const char* const args[] = {plan.driveName.c_str(), plan.drivePath.c_str()};
        RDPDR_DEVICE* dev = freerdp_device_new(RDPDR_DTYP_FILESYSTEM, 2, args);
        if (!dev)
            ok = false;
        else if (!freerdp_device_collection_add(s, dev)) {
            freerdp_device_free(dev);
            ok = false;
        }
    }
    return ok;
}

}  // namespace remotewm::rdp
