// Unit tests: multi-monitor planning, gateway/drive/audio settings mapping onto a real
// rdpSettings, read-only drive IRP filter, rich clipboard converters.
#include <freerdp/channels/rdpdr.h>
#include <freerdp/settings.h>
#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>

#include "../src/settings_apply.h"
#include "remotewm/base/platform.h"
#include "remotewm/rdp/logic.h"

using namespace remotewm;
using namespace remotewm::rdp;

namespace {
RdpConnectParams good() {
    RdpConnectParams p;
    p.host = "host.example";
    p.username = "user";
    return p;
}
MonitorRequest mon(int x, int y, int w, int h, bool primary = false, std::uint32_t scale = 100) {
    return MonitorRequest{Rect{x, y, w, h}, primary, scale};
}
void put32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint32_t get32(const std::vector<std::uint8_t>& b, std::size_t off) {
    return static_cast<std::uint32_t>(b[off]) | (static_cast<std::uint32_t>(b[off + 1]) << 8) |
           (static_cast<std::uint32_t>(b[off + 2]) << 16) | (static_cast<std::uint32_t>(b[off + 3]) << 24);
}
struct Settings {
    rdpSettings* s = freerdp_settings_new(0);
    ~Settings() { freerdp_settings_free(s); }
};
std::string str(const rdpSettings* s, FreeRDP_Settings_Keys_String k) {
    const char* v = freerdp_settings_get_string(s, k);
    return v ? v : "";
}
}  // namespace

// ---------------- multi-monitor ----------------

TEST(Monitors, NormalisesAroundPrimary) {
    // secondary on the LEFT of the primary: RDP coordinates go negative, surface coordinates do not
    const std::vector<MonitorRequest> req{mon(100, 50, 1280, 1024), mon(1380, 50, 1921, 1080, true, 150)};
    auto p = planMonitorLayout(req);
    ASSERT_TRUE(p) << p.error().message;
    EXPECT_EQ(p->width, 1280u + 1920u);
    EXPECT_EQ(p->height, 1080u);
    ASSERT_EQ(p->rdp.size(), 2u);
    EXPECT_EQ(p->rdp[0].rect, (Rect{-1280, 0, 1280, 1024}));
    EXPECT_FALSE(p->rdp[0].primary);
    EXPECT_EQ(p->rdp[1].rect, (Rect{0, 0, 1920, 1080}));  // width rounded down to even
    EXPECT_TRUE(p->rdp[1].primary);
    EXPECT_EQ(p->rdp[1].scalePercent, 150u);
    EXPECT_EQ(p->surface[0].rect, (Rect{0, 0, 1280, 1024}));
    EXPECT_EQ(p->surface[1].rect, (Rect{1280, 0, 1920, 1080}));
}

TEST(Monitors, GapCreatedByEvenRoundingIsRejected) {
    // 1281 wide is rounded to 1280, leaving a 1 px gap to the neighbour at x=1281: must not be sent.
    auto p = planMonitorLayout(std::vector<MonitorRequest>{mon(0, 0, 1281, 1024, true), mon(1281, 0, 1920, 1080)});
    ASSERT_FALSE(p);
    EXPECT_EQ(p.error().code, ErrorCode::InvalidArgument);
}

TEST(Monitors, DefaultPrimaryIsFirstAndSingleWorks) {
    auto p = planMonitorLayout(std::vector<MonitorRequest>{mon(5, 5, 800, 600)});
    ASSERT_TRUE(p);
    EXPECT_TRUE(p->rdp[0].primary);
    EXPECT_EQ(p->rdp[0].rect, (Rect{0, 0, 800, 600}));
    EXPECT_EQ(p->width, 800u);
    auto two = planMonitorLayout(std::vector<MonitorRequest>{mon(0, 0, 800, 600), mon(0, 600, 800, 600)});
    ASSERT_TRUE(two);
    EXPECT_TRUE(two->rdp[0].primary);
    EXPECT_FALSE(two->rdp[1].primary);
    EXPECT_EQ(two->height, 1200u);
}

TEST(Monitors, RejectsInvalidLayouts) {
    auto code = [](std::vector<MonitorRequest> v, std::uint32_t maxMon = 0, std::uint64_t maxArea = 0) {
        auto p = planMonitorLayout(v, maxMon, maxArea);
        return p ? ErrorCode::Unknown : p.error().code;
    };
    EXPECT_EQ(code({}), ErrorCode::InvalidArgument);
    EXPECT_EQ(code({mon(0, 0, 100, 600)}), ErrorCode::InvalidArgument);   // too small
    EXPECT_EQ(code({mon(0, 0, 9000, 600)}), ErrorCode::InvalidArgument);  // too large
    EXPECT_EQ(code({mon(0, 0, 800, 600, true), mon(800, 0, 800, 600, true)}),
              ErrorCode::InvalidArgument);                                                        // two primaries
    EXPECT_EQ(code({mon(0, 0, 800, 600), mon(400, 0, 800, 600)}), ErrorCode::InvalidArgument);    // overlap
    EXPECT_EQ(code({mon(0, 0, 800, 600), mon(900, 0, 800, 600)}), ErrorCode::InvalidArgument);    // gap
    EXPECT_EQ(code({mon(0, 0, 800, 600), mon(800, 600, 800, 600)}), ErrorCode::InvalidArgument);  // corner contact only
    EXPECT_EQ(code({mon(0, 0, 800, 600, false, 50)}), ErrorCode::InvalidArgument);                // scale
    EXPECT_EQ(code({mon(0, 0, 800, 600), mon(800, 0, 800, 600)}, 1), ErrorCode::ResourceExhausted);  // server allows 1
    EXPECT_EQ(code({mon(0, 0, 800, 600), mon(800, 0, 800, 600)}, 2, 800ull * 600),
              ErrorCode::ResourceExhausted);                                                        // area
    EXPECT_EQ(code({mon(0, 0, 8192, 600), mon(8192, 0, 800, 600)}), ErrorCode::ResourceExhausted);  // combined width
    std::vector<MonitorRequest> many;
    for (int i = 0; i < 17; ++i)
        many.push_back(mon(i * 200, 0, 200, 200));
    EXPECT_EQ(code(many), ErrorCode::ResourceExhausted);
    EXPECT_EQ(code({mon(INT32_MAX - 10, 0, 800, 600)}), ErrorCode::InvalidArgument);  // no overflow on huge coordinates
}

TEST(Monitors, EffectiveLayoutReflectsWhatTheServerDid) {
    auto plan = planMonitorLayout(std::vector<MonitorRequest>{mon(0, 0, 800, 600, true), mon(800, 0, 800, 600)});
    ASSERT_TRUE(plan);
    auto ok = effectiveMonitorLayout(&*plan, 1600, 600, 100, 4);
    EXPECT_TRUE(ok.matchesRequest);
    ASSERT_EQ(ok.monitors.size(), 2u);
    EXPECT_EQ(ok.monitors[1].rect, (Rect{800, 0, 800, 600}));
    EXPECT_EQ(ok.maxMonitors, 4u);
    // server ignored the layout and gave us one 1024x768 desktop: never pretend otherwise
    auto no = effectiveMonitorLayout(&*plan, 1024, 768, 125, 0);
    EXPECT_FALSE(no.matchesRequest);
    ASSERT_EQ(no.monitors.size(), 1u);
    EXPECT_EQ(no.monitors[0].rect, (Rect{0, 0, 1024, 768}));
    EXPECT_TRUE(no.monitors[0].primary);
    EXPECT_EQ(no.monitors[0].scalePercent, 125u);
    auto single = effectiveMonitorLayout(nullptr, 1024, 768, 100, 0);
    EXPECT_TRUE(single.matchesRequest);
    EXPECT_EQ(single.monitors.size(), 1u);
}

TEST(SettingsMapping, MultiMonitorAtConnect) {
    auto p = good();
    p.monitors = {mon(0, 0, 1920, 1080), mon(1920, 0, 1080, 1920, true, 150)};  // primary on the right, portrait
    auto plan = buildSettingsPlan(p);
    ASSERT_TRUE(plan) << plan.error().message;
    EXPECT_EQ(plan->width, 3000u);
    EXPECT_EQ(plan->height, 1920u);
    EXPECT_EQ(plan->desktopScaleFactor, 150u);
    Settings st;
    ASSERT_TRUE(applySettingsPlan(st.s, *plan));
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_UseMultimon));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_ForceMultimon));
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_SupportMonitorLayoutPdu));
    EXPECT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_DesktopWidth), 3000u);
    EXPECT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_DesktopHeight), 1920u);
    ASSERT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_MonitorCount), 2u);
    int primaries = 0;
    bool sawSecondary = false;
    for (std::uint32_t i = 0; i < 2; ++i) {
        const auto* m =
            static_cast<const rdpMonitor*>(freerdp_settings_get_pointer_array(st.s, FreeRDP_MonitorDefArray, i));
        ASSERT_NE(m, nullptr);
        if (m->is_primary) {
            ++primaries;
            EXPECT_EQ(m->x, 0);
            EXPECT_EQ(m->y, 0);
            EXPECT_EQ(m->width, 1080);
            EXPECT_EQ(m->height, 1920);
            EXPECT_EQ(m->attributes.desktopScaleFactor, 150u);
            EXPECT_EQ(m->attributes.deviceScaleFactor, 140u);
            EXPECT_EQ(m->attributes.orientation, static_cast<UINT32>(ORIENTATION_PORTRAIT));
        } else {
            sawSecondary = true;
            EXPECT_EQ(m->x, -1920);
            EXPECT_EQ(m->width, 1920);
        }
    }
    EXPECT_EQ(primaries, 1);
    EXPECT_TRUE(sawSecondary);

    // single monitor given as a rect list: no multimon, size taken from the rect
    p.monitors = {mon(10, 10, 1280, 720, true, 125)};
    plan = buildSettingsPlan(p);
    ASSERT_TRUE(plan);
    EXPECT_TRUE(plan->monitors.empty());
    EXPECT_EQ(plan->width, 1280u);
    EXPECT_EQ(plan->desktopScaleFactor, 125u);
    Settings one;
    ASSERT_TRUE(applySettingsPlan(one.s, *plan));
    EXPECT_FALSE(freerdp_settings_get_bool(one.s, FreeRDP_UseMultimon));
    p.monitors = {mon(0, 0, 800, 600), mon(900, 0, 800, 600)};
    EXPECT_FALSE(buildSettingsPlan(p));
}

// ---------------- gateway ----------------

TEST(SettingsMapping, GatewayIsSeparateFromTarget) {
    auto p = good();
    p.gateway.host = "gw.example";
    p.gateway.port = 8443;
    p.gateway.username = "gwuser";
    p.gateway.domain = "GWDOM";
    p.gateway.pinnedCertSha256 = std::string(64, 'a');
    auto plan = buildSettingsPlan(p);
    ASSERT_TRUE(plan) << plan.error().message;
    EXPECT_TRUE(plan->gatewayEnabled);
    EXPECT_FALSE(plan->gatewayUseSameCredentials);
    EXPECT_FALSE(plan->gatewayBypassLocal);
    Settings st;
    ASSERT_TRUE(applySettingsPlan(st.s, *plan));
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_GatewayEnabled));
    EXPECT_EQ(str(st.s, FreeRDP_GatewayHostname), "gw.example");
    EXPECT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_GatewayPort), 8443u);
    EXPECT_EQ(str(st.s, FreeRDP_GatewayUsername), "gwuser");
    EXPECT_EQ(str(st.s, FreeRDP_GatewayDomain), "GWDOM");
    EXPECT_EQ(str(st.s, FreeRDP_ServerHostname), "host.example");
    EXPECT_EQ(str(st.s, FreeRDP_Username), "user");
    // credentials are never preloaded and never shared implicitly
    EXPECT_EQ(freerdp_settings_get_string(st.s, FreeRDP_GatewayPassword), nullptr);
    EXPECT_EQ(freerdp_settings_get_string(st.s, FreeRDP_Password), nullptr);
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_GatewayUseSameCredentials));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_GatewayBypassLocal));
    EXPECT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_GatewayUsageMethod),
              static_cast<UINT32>(TSC_PROXY_MODE_DIRECT));
    EXPECT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_GatewayCredentialsSource),
              static_cast<UINT32>(TSC_PROXY_CREDS_MODE_USERPASS));
    // the certificate discipline is unchanged by the gateway
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_ExternalCertificateManagement));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_IgnoreCertificate));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_AutoAcceptCertificate));

    Settings none;
    auto direct = buildSettingsPlan(good());
    ASSERT_TRUE(direct);
    ASSERT_TRUE(applySettingsPlan(none.s, *direct));
    EXPECT_FALSE(freerdp_settings_get_bool(none.s, FreeRDP_GatewayEnabled));
    EXPECT_EQ(freerdp_settings_get_uint32(none.s, FreeRDP_GatewayUsageMethod),
              static_cast<UINT32>(TSC_PROXY_MODE_NONE_DIRECT));
}

TEST(SettingsMapping, GatewayValidation) {
    auto code = [](RdpConnectParams p) {
        auto s = buildSettingsPlan(p);
        return s ? ErrorCode::Unknown : s.error().code;
    };
    auto p = good();
    p.gateway.host = "gw host";
    EXPECT_EQ(code(p), ErrorCode::InvalidArgument);
    p = good();
    p.gateway.host = "gw";
    p.gateway.port = 0;
    EXPECT_EQ(code(p), ErrorCode::InvalidArgument);
    p = good();
    p.gateway.host = "gw";
    p.gateway.pinnedCertSha256 = "1234";
    EXPECT_EQ(code(p), ErrorCode::InvalidArgument);
    p = good();
    p.gateway.host = "gw";
    p.gateway.username = "a\nb";
    EXPECT_EQ(code(p), ErrorCode::InvalidArgument);
    p = good();
    p.gateway.username = "orphan";  // gateway account without a gateway
    EXPECT_EQ(code(p), ErrorCode::InvalidArgument);
}

TEST(Pin, GatewayPinIsIndependent) {
    const std::string target(64, 'a'), gateway(64, 'b');
    EXPECT_EQ(checkPin(gateway, gateway), PinStatus::Match);
    EXPECT_EQ(checkPin(gateway, target), PinStatus::Mismatch);  // the target's cert never satisfies the gateway pin
    EXPECT_EQ(checkPin("", gateway), PinStatus::NoPin);
}

// ---------------- audio + drive settings ----------------

TEST(SettingsMapping, AudioChannelsUseOurDevice) {
    auto p = good();
    p.audioPlayback = true;
    auto plan = buildSettingsPlan(p);
    ASSERT_TRUE(plan);
    EXPECT_TRUE(plan->audioPlayback);
    Settings st;
    ASSERT_TRUE(applySettingsPlan(st.s, *plan));
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_AudioPlayback));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_AudioCapture));
    for (ADDIN_ARGV* a : {freerdp_static_channel_collection_find(st.s, "rdpsnd"),
                          freerdp_dynamic_channel_collection_find(st.s, "rdpsnd")}) {
        ASSERT_NE(a, nullptr);
        ASSERT_EQ(a->argc, 2);
        EXPECT_STREQ(a->argv[1], "sys:remotewm");
    }
    Settings off;
    auto noAudio = buildSettingsPlan(good());
    ASSERT_TRUE(noAudio);
    ASSERT_TRUE(applySettingsPlan(off.s, *noAudio));
    EXPECT_FALSE(freerdp_settings_get_bool(off.s, FreeRDP_AudioPlayback));
    EXPECT_EQ(freerdp_static_channel_collection_find(off.s, "rdpsnd"), nullptr);
}

TEST(SettingsMapping, DriveRedirectionIsExactlyOneDirectory) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("remotewm-drive-test-" + std::to_string(remotewm::platform::processId()));
    std::filesystem::create_directories(dir);
    auto p = good();
    p.drive.enabled = true;
    p.drive.path = dir.string();
    p.drive.name = "Broker";
    auto plan = buildSettingsPlan(p);
    ASSERT_TRUE(plan) << plan.error().message;
    EXPECT_TRUE(plan->driveRedirection);
    EXPECT_TRUE(plan->driveReadOnly);  // read-only unless explicitly asked otherwise
    Settings st;
    ASSERT_TRUE(applySettingsPlan(st.s, *plan));
    EXPECT_TRUE(freerdp_settings_get_bool(st.s, FreeRDP_DeviceRedirection));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_RedirectDrives));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_RedirectHomeDrive));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_RedirectSmartCards));
    EXPECT_FALSE(freerdp_settings_get_bool(st.s, FreeRDP_RedirectPrinters));
    ASSERT_EQ(freerdp_settings_get_uint32(st.s, FreeRDP_DeviceCount), 1u);
    const auto* dev =
        static_cast<const RDPDR_DEVICE*>(freerdp_settings_get_pointer_array(st.s, FreeRDP_DeviceArray, 0));
    ASSERT_NE(dev, nullptr);
    EXPECT_EQ(dev->Type, static_cast<UINT32>(RDPDR_DTYP_FILESYSTEM));
    EXPECT_STREQ(dev->Name, "Broker");
    EXPECT_EQ(std::string(reinterpret_cast<const RDPDR_DRIVE*>(dev)->Path), dir.string());

    Settings off;
    auto none = buildSettingsPlan(good());
    ASSERT_TRUE(none);
    ASSERT_TRUE(applySettingsPlan(off.s, *none));
    EXPECT_FALSE(freerdp_settings_get_bool(off.s, FreeRDP_DeviceRedirection));
    EXPECT_EQ(freerdp_settings_get_uint32(off.s, FreeRDP_DeviceCount), 0u);

    auto code = [&](DriveRedirection d) {
        auto q = good();
        q.drive = d;
        auto s = buildSettingsPlan(q);
        return s ? ErrorCode::Unknown : s.error().code;
    };
    EXPECT_EQ(code({true, "relative/path", "RemoteWM", true}), ErrorCode::InvalidArgument);
    EXPECT_EQ(code({true, "/", "RemoteWM", true}), ErrorCode::InvalidArgument);
    EXPECT_EQ(code({true, (dir / "missing").string(), "RemoteWM", true}), ErrorCode::NotFound);
    EXPECT_EQ(code({true, dir.string(), "bad name", true}), ErrorCode::InvalidArgument);
    EXPECT_EQ(code({true, dir.string(), "waytoolongname", true}), ErrorCode::InvalidArgument);
    EXPECT_EQ(code({true, "/etc/hostname", "RemoteWM", true}), ErrorCode::InvalidArgument);  // a file, not a directory
    EXPECT_EQ(code({false, "nonsense", "", true}), ErrorCode::Unknown);                      // disabled: ignored
    std::filesystem::remove_all(dir);
}

// ---------------- read-only drive filter ----------------

namespace {
std::vector<std::uint8_t> createReq(std::uint32_t access, std::uint32_t disposition, std::uint32_t options) {
    std::vector<std::uint8_t> b(32 + 8, 0);
    put32(b, 0, access);
    put32(b, 20, disposition);
    put32(b, 24, options);
    put32(b, 28, 8);
    return b;
}
}  // namespace

TEST(ReadOnlyDrive, WritesAndMetadataChangesAreDenied) {
    std::vector<std::uint8_t> payload(32, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0x04, payload), DriveIrpAction::DenyWrite);           // IRP_MJ_WRITE
    EXPECT_EQ(filterReadOnlyDriveIrp(0x06, payload), DriveIrpAction::DenySetInformation);  // rename/delete/truncate
    EXPECT_EQ(filterReadOnlyDriveIrp(0x0B, payload), DriveIrpAction::DenyOther);           // set volume info
    EXPECT_EQ(filterReadOnlyDriveIrp(0x77, payload), DriveIrpAction::DenyOther);           // unknown: fail closed
    for (std::uint32_t mj : {0x02u, 0x03u, 0x05u, 0x0Au, 0x0Cu, 0x0Eu, 0x11u})
        EXPECT_EQ(filterReadOnlyDriveIrp(mj, payload), DriveIrpAction::Forward) << mj;
}

TEST(ReadOnlyDrive, CreateIsDowngradedToReadOnlyOpen) {
    constexpr std::uint32_t kGenericRead = 0x80000000u, kGenericWrite = 0x40000000u, kDelete = 0x00010000u;
    // plain read of an existing file passes untouched
    auto r = createReq(kGenericRead, 1, 0);
    const auto untouched = r;
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    EXPECT_EQ(r, untouched);
    // read+write open of an existing file: write bits removed
    r = createReq(kGenericRead | kGenericWrite | kDelete | 0x2u | 0x4u, 1, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    EXPECT_EQ(get32(r, 0), kGenericRead);
    // OPEN_IF may open but must not create
    r = createReq(kGenericRead, 3, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    EXPECT_EQ(get32(r, 20), 1u);
    // MAXIMUM_ALLOWED becomes read
    r = createReq(0x02000000u, 1, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    EXPECT_EQ(get32(r, 0), kGenericRead);
    // write-only access degrades to attribute access (a later WRITE is denied anyway)
    r = createReq(kGenericWrite, 1, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    EXPECT_EQ(get32(r, 0), 0x80u);
    // everything that creates, truncates or deletes is refused
    for (std::uint32_t disp : {0u, 2u, 4u, 5u, 99u}) {
        r = createReq(kGenericRead, disp, 0);
        EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::DenyCreate) << disp;
    }
    r = createReq(kGenericRead, 1, 0x00001000u);  // FILE_DELETE_ON_CLOSE
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::DenyCreate);
    // directories (FILE_DIRECTORY_FILE) can be opened, not created
    r = createReq(kGenericRead, 1, 0x1u);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::Forward);
    r = createReq(kGenericRead, 2, 0x1u);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, r), DriveIrpAction::DenyCreate);
    // truncated request
    std::vector<std::uint8_t> shortReq(31, 0);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, shortReq), DriveIrpAction::DenyCreate);
    EXPECT_EQ(filterReadOnlyDriveIrp(0, {}), DriveIrpAction::DenyCreate);
}

// ---------------- HTML Format ----------------

TEST(ClipHtml, HeaderOffsetsAreExact) {
    const std::string frag = "<b>h\xC3\xA9llo</b> &amp; <i>w\xE2\x82\xACrld</i>";
    auto out = htmlToClipboardHtmlFormat(frag, 1 << 20);
    ASSERT_TRUE(out) << out.error().message;
    const std::string s(out->begin(), out->end());
    ASSERT_EQ(s.back(), '\0');
    auto num = [&](const char* key) {
        const auto p = s.find(key);
        EXPECT_NE(p, std::string::npos) << key;
        return static_cast<std::size_t>(std::stoul(s.substr(p + std::strlen(key), 10)));
    };
    EXPECT_EQ(s.substr(0, 13), "Version:0.9\r\n");
    const std::size_t sh = num("StartHTML:"), eh = num("EndHTML:"), sf = num("StartFragment:"),
                      ef = num("EndFragment:");
    EXPECT_EQ(s.substr(sh, 6), "<html>");
    EXPECT_EQ(eh, s.size() - 1);  // up to, not including, the terminating NUL
    EXPECT_EQ(s.substr(eh - 7, 7), "</html>");
    EXPECT_EQ(s.substr(sf, ef - sf), frag);  // byte offsets, not characters
    EXPECT_EQ(s.substr(sf - 20, 20), "<!--StartFragment-->");
    EXPECT_EQ(s.substr(ef, 18), "<!--EndFragment-->");
    // round trip
    auto back = clipboardHtmlFormatToHtml(*out, 1 << 20);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, frag);
}

TEST(ClipHtml, ParsesForeignProducers) {
    auto bytes = [](const std::string& s) { return std::vector<std::uint8_t>(s.begin(), s.end()); };
    // Typical browser payload with SourceURL and CRLF, fragment markers present.
    std::string body = "<html>\r\n<body>\r\n<!--StartFragment--><p>Hi</p><!--EndFragment-->\r\n</body>\r\n</html>";
    std::string hdr =
        "Version:0.9\r\nStartHTML:AAAAAAAAAA\r\nEndHTML:BBBBBBBBBB\r\nStartFragment:CCCCCCCCCC\r\nEndFragment:"
        "DDDDDDDDDD\r\n"
        "SourceURL:https://example.test/\r\n";
    auto fix = [&](const char* tag, std::size_t v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%010zu", v);
        hdr.replace(hdr.find(tag), 10, buf);
    };
    fix("AAAAAAAAAA", hdr.size());
    fix("BBBBBBBBBB", hdr.size() + body.size());
    fix("CCCCCCCCCC", hdr.size() + body.find("<p>"));
    fix("DDDDDDDDDD", hdr.size() + body.find("<!--EndFragment-->"));
    auto r = clipboardHtmlFormatToHtml(bytes(hdr + body), 1 << 20);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(*r, "<p>Hi</p>");
    // No fragment offsets: fall back to StartHTML/EndHTML and strip the markers.
    std::string b2 = "<x><!--StartFragment-->T<!--EndFragment--></x>";
    std::string h2 = "Version:1.0\nStartHTML:0000000052\nEndHTML:0000000099\n";
    ASSERT_EQ(h2.size(), 52u);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%010zu", h2.size() + b2.size());
    h2.replace(h2.find("0000000099"), 10, buf);
    r = clipboardHtmlFormatToHtml(bytes(h2 + b2), 1 << 20);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(*r, "T");
}

TEST(ClipHtml, HostileInputIsRejectedOrSanitised) {
    auto bytes = [](const std::string& s) { return std::vector<std::uint8_t>(s.begin(), s.end()); };
    auto code = [&](const std::string& s, std::size_t cap = 1 << 20) {
        auto r = clipboardHtmlFormatToHtml(bytes(s), cap);
        return r ? ErrorCode::Unknown : r.error().code;
    };
    EXPECT_EQ(code("<html>no header</html>"), ErrorCode::ProtocolError);
    EXPECT_EQ(code(""), ErrorCode::ProtocolError);
    EXPECT_EQ(code("Version:0.9\r\nStartFragment:0000000010\r\nEndFragment:0000999999\r\n<b>x</b>"),
              ErrorCode::ProtocolError);  // end past data
    EXPECT_EQ(code("Version:0.9\r\nStartFragment:0000000050\r\nEndFragment:0000000040\r\n<b>x</"
                   "b>............................"),
              ErrorCode::ProtocolError);  // end before start
    EXPECT_EQ(code("Version:0.9\r\nStartFragment:-000000001\r\nEndFragment:0000000040\r\n<b>x</"
                   "b>............................"),
              ErrorCode::ProtocolError);  // negative
    EXPECT_EQ(code("Version:0.9\r\nStartFragment:99999999999999999999999\r\nEndFragment:1\r\n<b>"),
              ErrorCode::ProtocolError);  // overflow
    EXPECT_EQ(code("Version:0.9\r\nStartFragment:1x\r\nEndFragment:2\r\n<b>"), ErrorCode::ProtocolError);
    EXPECT_EQ(code("Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000010\r\n", 8), ErrorCode::ResourceExhausted);
    // invalid UTF-8 and NULs never reach the consumer
    std::string hdr = "Version:0.9\r\nStartFragment:0000000063\r\nEndFragment:0000000070\r\n";
    ASSERT_EQ(hdr.size(), 63u);
    std::string frag = std::string("a\xFF") + '\0' + "b\xC3" + "c\xE2";
    ASSERT_EQ(frag.size(), 7u);
    auto r = clipboardHtmlFormatToHtml(bytes(hdr + frag), 1 << 20);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(*r,
              "a\xEF\xBF\xBD"
              "b\xEF\xBF\xBD"
              "c\xEF\xBF\xBD");
    // outgoing: cap enforced, invalid UTF-8 replaced, offsets still consistent
    EXPECT_EQ(htmlToClipboardHtmlFormat(std::string(100, 'x'), 50).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(htmlToClipboardHtmlFormat(std::string(100, 'x'), 150).error().code,
              ErrorCode::ResourceExhausted);  // header pushes it over
    auto out = htmlToClipboardHtmlFormat("x\xFFy", 4096);
    ASSERT_TRUE(out);
    auto back = clipboardHtmlFormatToHtml(*out, 4096);
    ASSERT_TRUE(back);
    EXPECT_EQ(*back, "x\xEF\xBF\xBDy");
    // a fragment that itself contains the end marker cannot break out: offsets win
    auto tricky = htmlToClipboardHtmlFormat("a<!--EndFragment-->b", 4096);
    ASSERT_TRUE(tricky);
    const std::string ts(tricky->begin(), tricky->end());
    const auto sf = std::stoul(ts.substr(ts.find("StartFragment:") + 14, 10)),
               ef = std::stoul(ts.substr(ts.find("EndFragment:") + 12, 10));
    EXPECT_EQ(ts.substr(sf, ef - sf), "a<!--EndFragment-->b");
}

// ---------------- DIB / PNG ----------------

namespace {
std::vector<std::uint8_t> dibHeader(std::int32_t w, std::int32_t h, std::uint16_t bpp, std::uint32_t compression = 0,
                                    std::uint32_t headerSize = 40) {
    std::vector<std::uint8_t> b(headerSize, 0);
    put32(b, 0, headerSize);
    put32(b, 4, static_cast<std::uint32_t>(w));
    put32(b, 8, static_cast<std::uint32_t>(h));
    b[12] = 1;
    b[14] = static_cast<std::uint8_t>(bpp);
    put32(b, 16, compression);
    return b;
}
BgraImage gradient(std::uint32_t w, std::uint32_t h, bool alpha) {
    BgraImage img;
    img.width = w;
    img.height = h;
    img.bgra.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = img.bgra.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            p[0] = static_cast<std::uint8_t>(x * 7);
            p[1] = static_cast<std::uint8_t>(y * 13);
            p[2] = static_cast<std::uint8_t>(x + y);
            p[3] = alpha ? static_cast<std::uint8_t>(1 + (x * 31 + y) % 255) : 255;
        }
    return img;
}
}  // namespace

TEST(ClipImage, Dib24BottomUpWithRowPadding) {
    // 3x2, 24 bpp: stride is 12 (9 bytes + 3 padding); rows are stored bottom-up.
    auto dib = dibHeader(3, 2, 24);
    const std::uint8_t bottom[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 0xEE, 0xEE, 0xEE};
    const std::uint8_t top[12] = {11, 12, 13, 14, 15, 16, 17, 18, 19, 0xEE, 0xEE, 0xEE};
    dib.insert(dib.end(), bottom, bottom + 12);
    dib.insert(dib.end(), top, top + 12);
    auto img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->width, 3u);
    EXPECT_EQ(img->height, 2u);
    const std::vector<std::uint8_t> expect{11, 12, 13, 255, 14, 15, 16, 255, 17, 18, 19, 255,
                                           1,  2,  3,  255, 4,  5,  6,  255, 7,  8,  9,  255};
    EXPECT_EQ(img->bgra, expect);
}

TEST(ClipImage, Dib32TopDownAlphaHandling) {
    auto dib = dibHeader(2, -1, 32);                            // negative height = top-down
    const std::uint8_t px[8] = {10, 20, 30, 0, 40, 50, 60, 0};  // X byte zero everywhere => opaque
    dib.insert(dib.end(), px, px + 8);
    auto img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{10, 20, 30, 255, 40, 50, 60, 255}));
    dib[40 + 3] = 128;  // a producer that does use alpha
    img = dibToBgra(dib);
    ASSERT_TRUE(img);
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{10, 20, 30, 128, 40, 50, 60, 0}));
}

TEST(ClipImage, DibBitfieldsAndPalette) {
    // 16 bpp 565 via BI_BITFIELDS (masks follow the 40-byte header)
    auto dib = dibHeader(2, 1, 16, 3);
    dib.resize(52);
    put32(dib, 40, 0xF800);
    put32(dib, 44, 0x07E0);
    put32(dib, 48, 0x001F);
    const std::uint8_t px[4] = {0x00, 0xF8, 0x1F, 0x00};  // pure red, pure blue (+0 padding: stride 4)
    dib.insert(dib.end(), px, px + 4);
    auto img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{0, 0, 255, 255, 255, 0, 0, 255}));
    // 32 bpp V5 header with RGBA masks in the header (R in the low byte)
    dib = dibHeader(1, 1, 32, 3, 124);
    put32(dib, 40, 0x000000FF);
    put32(dib, 44, 0x0000FF00);
    put32(dib, 48, 0x00FF0000);
    put32(dib, 52, 0xFF000000);
    const std::uint8_t p5[4] = {1, 2, 3, 200};
    dib.insert(dib.end(), p5, p5 + 4);
    img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{3, 2, 1, 200}));
    // 8 bpp paletted, 2 colours used; index out of range renders black instead of reading out of bounds
    dib = dibHeader(3, 1, 8);
    put32(dib, 32, 2);
    const std::uint8_t pal[8] = {9, 8, 7, 0, 1, 2, 3, 0};
    dib.insert(dib.end(), pal, pal + 8);
    const std::uint8_t idx[4] = {1, 0, 77, 0};
    dib.insert(dib.end(), idx, idx + 4);
    img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->bgra, (std::vector<std::uint8_t>{1, 2, 3, 255, 9, 8, 7, 255, 0, 0, 0, 255}));
    // 1 bpp
    dib = dibHeader(9, 1, 1);
    const std::uint8_t pal1[8] = {0, 0, 0, 0, 255, 255, 255, 0};
    dib.insert(dib.end(), pal1, pal1 + 8);
    const std::uint8_t bits[4] = {0x80, 0x80, 0, 0};
    dib.insert(dib.end(), bits, bits + 4);
    img = dibToBgra(dib);
    ASSERT_TRUE(img) << img.error().message;
    EXPECT_EQ(img->bgra[0], 255);
    EXPECT_EQ(img->bgra[4], 0);
    EXPECT_EQ(img->bgra[8 * 4], 255);
}

TEST(ClipImage, DibHostileInput) {
    auto code = [](const std::vector<std::uint8_t>& d, std::uint64_t maxPixels = kMaxClipboardImagePixels) {
        auto r = dibToBgra(d, maxPixels);
        return r ? ErrorCode::Unknown : r.error().code;
    };
    EXPECT_EQ(code({}), ErrorCode::ProtocolError);
    EXPECT_EQ(code(std::vector<std::uint8_t>(39, 0)), ErrorCode::ProtocolError);
    auto d = dibHeader(4, 4, 32);
    EXPECT_EQ(code(d), ErrorCode::ProtocolError);  // no pixels at all
    d.resize(40 + 63);
    EXPECT_EQ(code(d), ErrorCode::ProtocolError);  // one byte short
    d.resize(40 + 64);
    EXPECT_EQ(code(d), ErrorCode::Unknown);                // exactly enough
    EXPECT_EQ(code(d, 15), ErrorCode::ResourceExhausted);  // pixel cap
    EXPECT_EQ(code(dibHeader(0, 4, 32)), ErrorCode::ProtocolError);
    EXPECT_EQ(code(dibHeader(-4, 4, 32)), ErrorCode::ProtocolError);
    EXPECT_EQ(code(dibHeader(4, INT32_MIN, 32)), ErrorCode::ProtocolError);
    EXPECT_EQ(code(dibHeader(0x7FFFFFFF, 0x7FFFFFFF, 32)), ErrorCode::ResourceExhausted);  // w*h overflow attempt
    EXPECT_EQ(code(dibHeader(40000, 1, 32)), ErrorCode::ResourceExhausted);
    EXPECT_EQ(code(dibHeader(4, 4, 32, 1)), ErrorCode::Unsupported);  // RLE8
    EXPECT_EQ(code(dibHeader(4, 4, 15)), ErrorCode::Unsupported);
    EXPECT_EQ(code(dibHeader(4, 4, 24, 3)), ErrorCode::ProtocolError);  // bitfields with 24 bpp
    auto bad = dibHeader(4, 4, 32, 0, 41);                              // bogus header size
    EXPECT_EQ(code(bad), ErrorCode::Unsupported);
    auto big = dibHeader(4, 4, 32, 0, 124);
    big.resize(100);  // header claims 124, only 100 present
    EXPECT_EQ(code(big), ErrorCode::ProtocolError);
    auto pal = dibHeader(2, 2, 8);
    put32(pal, 32, 257);  // palette larger than 2^8
    pal.resize(40 + 257 * 4 + 8);
    EXPECT_EQ(code(pal), ErrorCode::ProtocolError);
    auto masks = dibHeader(1, 1, 32, 3);
    masks.resize(56);
    put32(masks, 40, 0x00F0F000);  // non-contiguous mask
    put32(masks, 44, 0x0000FF00);
    put32(masks, 48, 0x000000FF);
    EXPECT_EQ(code(masks), ErrorCode::ProtocolError);
}

TEST(ClipImage, BgraDibRoundTrip) {
    const BgraImage img = gradient(7, 5, true);
    auto dib = bgraToDib(img);
    ASSERT_TRUE(dib) << dib.error().message;
    EXPECT_EQ(dib->size(), 40u + 7 * 5 * 4);
    EXPECT_EQ(get32(*dib, 0), 40u);
    EXPECT_EQ(get32(*dib, 4), 7u);
    EXPECT_EQ(get32(*dib, 8), 5u);  // positive: bottom-up
    EXPECT_EQ((*dib)[14], 32);
    EXPECT_EQ(get32(*dib, 16), 0u);  // BI_RGB
    // first stored row is the image's LAST row
    EXPECT_EQ(std::memcmp(dib->data() + 40, img.bgra.data() + 4 * 7 * 4, 7 * 4), 0);
    auto back = dibToBgra(*dib);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, img);
    EXPECT_EQ(bgraToDib(img, 100).error().code, ErrorCode::ResourceExhausted);
    BgraImage broken = img;
    broken.bgra.pop_back();
    EXPECT_EQ(bgraToDib(broken).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(bgraToDib(BgraImage{}).error().code, ErrorCode::InvalidArgument);
}

TEST(ClipImage, PngRoundTripAndHostileInput) {
    if (!pngCodecBuilt()) {
        EXPECT_EQ(bgraToPng(gradient(2, 2, false)).error().code, ErrorCode::Unsupported);
        GTEST_SKIP() << "libpng not built in";
    }
    for (bool alpha : {false, true}) {
        const BgraImage img = gradient(33, 17, alpha);
        auto png = bgraToPng(img);
        ASSERT_TRUE(png) << png.error().message;
        ASSERT_GE(png->size(), 8u);
        EXPECT_EQ(std::memcmp(png->data(), "\x89PNG\r\n\x1a\n", 8), 0);
        auto back = pngToBgra(*png);
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, img) << "alpha=" << alpha;  // lossless, channel order preserved (BGRA)
        // DIB <-> PNG through BGRA, as used for CF_DIB
        auto dib = bgraToDib(*back);
        ASSERT_TRUE(dib);
        auto viaDib = dibToBgra(*dib);
        ASSERT_TRUE(viaDib);
        EXPECT_EQ(*viaDib, img);
        // caps
        EXPECT_EQ(bgraToPng(img, 16).error().code, ErrorCode::ResourceExhausted);
        EXPECT_EQ(pngToBgra(*png, 33 * 17 - 1).error().code, ErrorCode::ResourceExhausted);
        // truncated and corrupted data never crash and never succeed with garbage sizes
        auto cut = *png;
        cut.resize(cut.size() / 2);
        EXPECT_FALSE(pngToBgra(cut));
        auto flip = *png;
        flip[flip.size() / 2] ^= 0xFF;
        auto r = pngToBgra(flip);
        if (r) {
            EXPECT_EQ(r->bgra.size(), static_cast<std::size_t>(33) * 17 * 4);
        }
    }
    EXPECT_EQ(pngToBgra({}).error().code, ErrorCode::ProtocolError);
    const std::vector<std::uint8_t> notPng(64, 'A');
    EXPECT_EQ(pngToBgra(notPng).error().code, ErrorCode::ProtocolError);
    // a header announcing a gigantic image is refused before any allocation
    std::vector<std::uint8_t> huge{0x89, 'P',  'N', 'G', '\r', '\n', 0x1a, '\n', 0,    0,    0,
                                   13,   'I',  'H', 'D', 'R',  0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF,
                                   0xFF, 0xFF, 8,   6,   0,    0,    0,    0,    0,    0,    0};
    EXPECT_FALSE(pngToBgra(huge));
}
