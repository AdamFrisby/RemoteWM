#include "remotewm/domain/capabilities.h"

#include <algorithm>
#include <array>

namespace remotewm::domain {
namespace {
using nlohmann::json;

struct FeatureInfo {
    Feature feature;
    std::string_view key;
    std::string_view name;
};
constexpr std::array<FeatureInfo, 22> kFeatures{{
    {Feature::DynamicResolution, "video.dynamic_resolution", "Dynamic remote resolution"},
    {Feature::MultiMonitor, "video.multi_monitor", "Multiple remote monitors"},
    {Feature::RemoteCursor, "video.remote_cursor", "Remote cursor shape"},
    {Feature::RelativePointer, "video.relative_pointer", "Relative pointer mode"},
    {Feature::UnicodeText, "input.unicode_text", "Unicode text input"},
    {Feature::PhysicalScancodes, "input.physical_scancodes", "Physical scancode input"},
    {Feature::SecureAttentionSequence, "input.secure_attention_sequence", "Secure attention sequence"},
    {Feature::ClipboardText, "clipboard.text", "Text clipboard"},
    {Feature::ClipboardHtml, "clipboard.html", "Rich clipboard (HTML)"},
    {Feature::ClipboardImages, "clipboard.images", "Rich clipboard (images)"},
    {Feature::ClipboardFiles, "clipboard.files", "Rich clipboard (files)"},
    {Feature::AudioPlayback, "audio.playback", "Audio playback"},
    {Feature::AudioCapture, "audio.capture", "Microphone capture"},
    {Feature::OutputSuppression, "session.suppress_output", "Output suppression"},
    {Feature::ServerSidePersistence, "session.server_side_persistence", "Server-side session persistence"},
    {Feature::VirtualDesktopEnumerate, "virtual_desktops.enumerate", "Virtual desktop enumeration"},
    {Feature::ProjectionActiveOnly, "virtual_desktops.projection_modes", "Active-only desktop projection"},
    {Feature::ProjectionIndependent, "virtual_desktops.projection_modes", "Independent desktop projection"},
    {Feature::ProjectionDedicatedVirtualOutput, "virtual_desktops.projection_modes",
     "Dedicated virtual output projection"},
    {Feature::MultipleSimultaneousProjections, "virtual_desktops.multiple_simultaneous",
     "Multiple simultaneous projections"},
    {Feature::EncryptedTransport, "identity.encrypted_transport", "Encrypted transport"},
    {Feature::PeerVerified, "identity.peer_verified", "Verified peer identity"},
}};

const FeatureInfo& info(Feature f) noexcept {
    for (const auto& i : kFeatures)
        if (i.feature == f)
            return i;
    return kFeatures[0];
}

bool hasMode(const VirtualDesktopCapabilities& v, DesktopProjectionMode m) noexcept {
    return std::find(v.projectionModes.begin(), v.projectionModes.end(), m) != v.projectionModes.end();
}

Status readBool(const json& obj, const char* key, bool& out, const std::string& path) {
    auto it = obj.find(key);
    if (it == obj.end())
        return {};
    if (!it->is_boolean())
        return fail(ErrorCode::InvalidArgument, path + "." + key + " must be a boolean");
    out = it->get<bool>();
    return {};
}
Status readString(const json& obj, const char* key, std::string& out, const std::string& path) {
    auto it = obj.find(key);
    if (it == obj.end())
        return {};
    if (!it->is_string())
        return fail(ErrorCode::InvalidArgument, path + "." + key + " must be a string");
    out = it->get<std::string>();
    if (out.size() > 256)
        return fail(ErrorCode::InvalidArgument, path + "." + key + " too long");
    return {};
}
Status readDim(const json& obj, const char* key, std::int32_t& out, const std::string& path) {
    auto it = obj.find(key);
    if (it == obj.end())
        return {};
    if (!it->is_number_integer())
        return fail(ErrorCode::InvalidArgument, path + "." + key + " must be an integer");
    const auto v = it->get<std::int64_t>();
    if (v < 0 || v > 65535)
        return fail(ErrorCode::InvalidArgument, path + "." + key + " out of range");
    out = static_cast<std::int32_t>(v);
    return {};
}
Result<const json*> section(const json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end())
        return nullptr;
    if (!it->is_object())
        return fail(ErrorCode::InvalidArgument, std::string(key) + " must be an object");
    return &*it;
}

#define REMOTEWM_TRY(expr)                      \
    do {                                        \
        if (auto s_ = (expr); !s_)              \
            return std::unexpected(s_.error()); \
    } while (0)

}  // namespace

json toJson(const RemoteSessionCapabilities& c) {
    json modes = json::array();
    for (auto m : c.virtualDesktops.projectionModes)
        modes.push_back(std::string(toPascalString(m)));
    return json{
        {"session_id", c.sessionId},
        {"protocol", std::string(toString(c.protocol))},
        {"mode", std::string(toPascalString(c.mode))},
        {"video",
         {{"dynamic_resolution", c.video.dynamicResolution},
          {"multi_monitor", c.video.multiMonitor},
          {"remote_cursor", c.video.remoteCursor},
          {"relative_pointer", c.video.relativePointer},
          {"max_width", c.video.maxWidth},
          {"max_height", c.video.maxHeight}}},
        {"input",
         {{"unicode_text", c.input.unicodeText},
          {"physical_scancodes", c.input.physicalScancodes},
          {"secure_attention_sequence", c.input.secureAttentionSequence}}},
        {"clipboard",
         {{"text", c.clipboard.text},
          {"html", c.clipboard.html},
          {"images", c.clipboard.images},
          {"files", c.clipboard.files}}},
        {"audio", {{"playback", c.audio.playback}, {"capture", c.audio.capture}}},
        {"session",
         {{"server_side_persistence", c.persistence.serverSidePersistence},
          {"suppress_output", c.persistence.suppressOutput}}},
        {"virtual_desktops",
         {{"enumerate", c.virtualDesktops.enumerate},
          {"projection_modes", modes},
          {"multiple_simultaneous", c.virtualDesktops.multipleSimultaneous},
          {"stable_identity", c.virtualDesktops.stableIdentity},
          {"requires_companion", c.virtualDesktops.requiresCompanion},
          {"changes_physical_console", c.virtualDesktops.changesPhysicalConsole}}},
        {"identity",
         {{"encrypted_transport", c.security.encryptedTransport}, {"peer_verified", c.security.peerVerified}}},
    };
}

Result<RemoteSessionCapabilities> capabilitiesFromJson(const json& j) {
    if (!j.is_object())
        return fail(ErrorCode::InvalidArgument, "capability object must be a JSON object");
    RemoteSessionCapabilities c;
    REMOTEWM_TRY(readString(j, "session_id", c.sessionId, "capabilities"));
    std::string s;
    REMOTEWM_TRY(readString(j, "protocol", s, "capabilities"));
    if (!s.empty() && !fromString(s, c.protocol))
        return fail(ErrorCode::InvalidArgument, "unknown protocol");
    s.clear();
    REMOTEWM_TRY(readString(j, "mode", s, "capabilities"));
    if (!s.empty() && !fromString(s, c.mode))
        return fail(ErrorCode::InvalidArgument, "unknown session mode");

    auto sec = section(j, "video");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readBool(*v, "dynamic_resolution", c.video.dynamicResolution, "video"));
        REMOTEWM_TRY(readBool(*v, "multi_monitor", c.video.multiMonitor, "video"));
        REMOTEWM_TRY(readBool(*v, "remote_cursor", c.video.remoteCursor, "video"));
        REMOTEWM_TRY(readBool(*v, "relative_pointer", c.video.relativePointer, "video"));
        REMOTEWM_TRY(readDim(*v, "max_width", c.video.maxWidth, "video"));
        REMOTEWM_TRY(readDim(*v, "max_height", c.video.maxHeight, "video"));
    }
    sec = section(j, "input");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readBool(*v, "unicode_text", c.input.unicodeText, "input"));
        REMOTEWM_TRY(readBool(*v, "physical_scancodes", c.input.physicalScancodes, "input"));
        REMOTEWM_TRY(readString(*v, "secure_attention_sequence", c.input.secureAttentionSequence, "input"));
    }
    sec = section(j, "clipboard");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readBool(*v, "text", c.clipboard.text, "clipboard"));
        REMOTEWM_TRY(readBool(*v, "html", c.clipboard.html, "clipboard"));
        REMOTEWM_TRY(readBool(*v, "images", c.clipboard.images, "clipboard"));
        REMOTEWM_TRY(readBool(*v, "files", c.clipboard.files, "clipboard"));
    }
    sec = section(j, "audio");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readBool(*v, "playback", c.audio.playback, "audio"));
        REMOTEWM_TRY(readBool(*v, "capture", c.audio.capture, "audio"));
    }
    sec = section(j, "session");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readString(*v, "server_side_persistence", c.persistence.serverSidePersistence, "session"));
        REMOTEWM_TRY(readBool(*v, "suppress_output", c.persistence.suppressOutput, "session"));
    }
    sec = section(j, "virtual_desktops");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        auto& d = c.virtualDesktops;
        REMOTEWM_TRY(readBool(*v, "enumerate", d.enumerate, "virtual_desktops"));
        REMOTEWM_TRY(readBool(*v, "multiple_simultaneous", d.multipleSimultaneous, "virtual_desktops"));
        REMOTEWM_TRY(readString(*v, "stable_identity", d.stableIdentity, "virtual_desktops"));
        REMOTEWM_TRY(readBool(*v, "requires_companion", d.requiresCompanion, "virtual_desktops"));
        REMOTEWM_TRY(readBool(*v, "changes_physical_console", d.changesPhysicalConsole, "virtual_desktops"));
        if (auto it = v->find("projection_modes"); it != v->end()) {
            if (!it->is_array() || it->size() > 8)
                return fail(ErrorCode::InvalidArgument, "virtual_desktops.projection_modes must be a short array");
            for (const auto& m : *it) {
                DesktopProjectionMode mode{};
                if (!m.is_string() || !fromString(m.get<std::string>(), mode))
                    return fail(ErrorCode::InvalidArgument, "unknown projection mode");
                if (mode != DesktopProjectionMode::Unsupported && !hasMode(d, mode))
                    d.projectionModes.push_back(mode);
            }
        }
    }
    sec = section(j, "identity");
    if (!sec)
        return std::unexpected(sec.error());
    if (const json* v = *sec) {
        REMOTEWM_TRY(readBool(*v, "encrypted_transport", c.security.encryptedTransport, "identity"));
        REMOTEWM_TRY(readBool(*v, "peer_verified", c.security.peerVerified, "identity"));
    }
    return c;
}

Result<RemoteSessionCapabilities> capabilitiesFromJsonText(std::string_view text) {
    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded())
        return fail(ErrorCode::InvalidArgument, "capability object is not valid JSON");
    return capabilitiesFromJson(j);
}

std::string_view featureName(Feature f) noexcept {
    return info(f).name;
}
std::string_view featureKey(Feature f) noexcept {
    return info(f).key;
}

bool has(const RemoteSessionCapabilities& c, Feature f) noexcept {
    switch (f) {
        case Feature::DynamicResolution:
            return c.video.dynamicResolution;
        case Feature::MultiMonitor:
            return c.video.multiMonitor;
        case Feature::RemoteCursor:
            return c.video.remoteCursor;
        case Feature::RelativePointer:
            return c.video.relativePointer;
        case Feature::UnicodeText:
            return c.input.unicodeText;
        case Feature::PhysicalScancodes:
            return c.input.physicalScancodes;
        case Feature::SecureAttentionSequence:
            return c.input.secureAttentionSequence == "brokered" || c.input.secureAttentionSequence == "direct";
        case Feature::ClipboardText:
            return c.clipboard.text;
        case Feature::ClipboardHtml:
            return c.clipboard.html;
        case Feature::ClipboardImages:
            return c.clipboard.images;
        case Feature::ClipboardFiles:
            return c.clipboard.files;
        case Feature::AudioPlayback:
            return c.audio.playback;
        case Feature::AudioCapture:
            return c.audio.capture;
        case Feature::OutputSuppression:
            return c.persistence.suppressOutput;
        case Feature::ServerSidePersistence:
            return !c.persistence.serverSidePersistence.empty() && c.persistence.serverSidePersistence != "none" &&
                   c.persistence.serverSidePersistence != "no";
        case Feature::VirtualDesktopEnumerate:
            return c.virtualDesktops.enumerate;
        case Feature::ProjectionActiveOnly:
            return hasMode(c.virtualDesktops, DesktopProjectionMode::ActiveOnly);
        case Feature::ProjectionIndependent:
            return hasMode(c.virtualDesktops, DesktopProjectionMode::Independent);
        case Feature::ProjectionDedicatedVirtualOutput:
            return hasMode(c.virtualDesktops, DesktopProjectionMode::DedicatedVirtualOutput);
        case Feature::MultipleSimultaneousProjections:
            return c.virtualDesktops.multipleSimultaneous;
        case Feature::EncryptedTransport:
            return c.security.encryptedTransport;
        case Feature::PeerVerified:
            return c.security.peerVerified;
    }
    return false;
}

std::string unsupportedReason(const RemoteSessionCapabilities& c, Feature f) {
    if (has(c, f))
        return {};
    std::string r(featureName(f));
    r += " is not supported by this endpoint mode (";
    r += toString(c.protocol);
    r += ", ";
    r += toPascalString(c.mode);
    r += ")";
    return r;
}

Status supports(const RemoteSessionCapabilities& c, Feature f) {
    if (has(c, f))
        return {};
    return fail(ErrorCode::Unsupported, unsupportedReason(c, f));
}

std::string_view toString(CapabilitySource s) noexcept {
    switch (s) {
        case CapabilitySource::Default:
            return "default";
        case CapabilitySource::ProfileDeclared:
            return "profile";
        case CapabilitySource::ProtocolNegotiated:
            return "protocol";
        case CapabilitySource::Companion:
            return "companion";
        case CapabilitySource::ObservedTest:
            return "tested";
        case CapabilitySource::UserOverride:
            return "user";
    }
    return "default";
}

CapabilitySource MergedCapabilities::sourceOf(Feature f) const noexcept {
    auto it = provenance.find(std::string(featureKey(f)));
    return it == provenance.end() ? CapabilitySource::Default : it->second;
}

Result<MergedCapabilities> mergeCapabilities(std::vector<CapabilityLayer> layers) {
    std::stable_sort(layers.begin(), layers.end(),
                     [](const CapabilityLayer& a, const CapabilityLayer& b) { return a.source < b.source; });
    MergedCapabilities out;
    json merged = toJson(RemoteSessionCapabilities{});
    for (const auto& layer : layers) {
        if (layer.partial.is_null())
            continue;
        if (!layer.partial.is_object())
            return fail(ErrorCode::InvalidArgument, "capability layer must be a JSON object");
        // Validate each layer on its own so a bad source is rejected, not merged.
        if (auto v = capabilitiesFromJson(layer.partial); !v)
            return std::unexpected(v.error());
        for (auto it = layer.partial.begin(); it != layer.partial.end(); ++it) {
            if (it->is_object()) {
                for (auto leaf = it->begin(); leaf != it->end(); ++leaf) {
                    merged[it.key()][leaf.key()] = *leaf;
                    out.provenance[it.key() + "." + leaf.key()] = layer.source;
                }
            } else {
                merged[it.key()] = *it;
                out.provenance[it.key()] = layer.source;
            }
        }
    }
    auto caps = capabilitiesFromJson(merged);
    if (!caps)
        return std::unexpected(caps.error());
    out.capabilities = std::move(*caps);
    return out;
}

std::vector<Feature> lostFeatures(const RemoteSessionCapabilities& before, const RemoteSessionCapabilities& after) {
    std::vector<Feature> out;
    for (const auto& i : kFeatures)
        if (has(before, i.feature) && !has(after, i.feature))
            out.push_back(i.feature);
    return out;
}

}  // namespace remotewm::domain
