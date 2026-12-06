// Wiring for worker features beyond the plain desktop (implemented by remotewm-rdp-worker, see
// workers/rdp/README.md): RDP Gateway pins, drive redirection, display / monitor requests and
// the audio output state. Everything here is protocol-neutral on the core side: a worker that
// does not implement a feature simply never reports it.
#include <QJsonArray>
#include <QJsonDocument>
#include <filesystem>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"

namespace remotewm::core {
namespace {
const char* kLog = "core.features";

std::string arg(const std::map<std::string, std::string>& a, const char* key) {
    auto it = a.find(key);
    return it == a.end() ? std::string() : it->second;
}
std::string cleanText(const std::string& in, std::size_t max = 256) {
    std::string out;
    for (unsigned char c : in) {
        if (out.size() >= max)
            break;
        if (c >= 0x20 && c != 0x7f)
            out.push_back(static_cast<char>(c));
    }
    return out;
}
// "a,b,c;d,e,f" -> rows of unsigned numbers; false on anything else.
bool parseRows(const std::string& text, std::size_t columns, std::vector<std::vector<long>>* rows) {
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t end = std::min(text.find(';', pos), text.size());
        const std::string row = text.substr(pos, end - pos);
        std::vector<long> values;
        std::size_t p = 0;
        while (p <= row.size()) {
            const std::size_t e = std::min(row.find(',', p), row.size());
            const std::string cell = row.substr(p, e - p);
            char* stop = nullptr;
            const long v = std::strtol(cell.c_str(), &stop, 10);
            if (cell.empty() || *stop != '\0')
                return false;
            values.push_back(v);
            p = e + 1;
        }
        if (values.size() != columns)
            return false;
        rows->push_back(std::move(values));
        pos = end + 1;
    }
    return !rows->empty();
}
}  // namespace

// ---------------------------------------------------------------- RDP Gateway pin

std::string Core::gatewayPin(const std::string& profileId) const {
    const auto id = persist::idFromBytes<ConnectionProfileId>(profileId);
    if (id.isNil())
        return {};
    if (auto v = store_->settings.value("gateway.pin." + id.toString()); v && *v) {
        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString("[" + **v + "]"));
        return doc.array().at(0).toString().toStdString();
    }
    return {};
}

Status Core::setGatewayPin(const std::string& profileId, const std::string& fingerprint) {
    const auto id = persist::idFromBytes<ConnectionProfileId>(profileId);
    if (id.isNil())
        return fail(ErrorCode::InvalidArgument, "profile has no id");
    for (char c : fingerprint)
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return fail(ErrorCode::InvalidArgument, "fingerprint must be hex");
    return store_->settings.set("gateway.pin." + id.toString(), "\"" + fingerprint + "\"");
}

// ---------------------------------------------------------------- drive redirection (§16.6)

// Only when the profile enables it. The redirected directory is core's own broker directory
// for the endpoint (<data-dir>/transfer/<endpoint id>/, 0700): never a path chosen by the
// remote side or taken from protocol options. Read-only unless the profile asks for
// read-write, and always read-only for endpoints in the restricted (production) trust zone.
void Core::fillDriveRedirection(SessionRt& s, v1::Connect* c) {
    s.driveDirectory.clear();
    s.driveReadOnly = false;
    const auto mode = s.profile.drive_redirection();
    if (mode != v1::DRIVE_REDIRECTION_MODE_READ_ONLY && mode != v1::DRIVE_REDIRECTION_MODE_READ_WRITE)
        return;
    if (!s.projectionKey.empty())
        return;
    namespace fs = std::filesystem;
    const fs::path dir =
        fs::path(dataDir_.toStdString()) / "transfer" / persist::idFromBytes<EndpointId>(s.endpointKey).toString();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || !platform::restrictToCurrentUser(dir.parent_path()) || !platform::restrictToCurrentUser(dir)) {
        log::warn(kLog, "drive.directory_unavailable", {{"session", s.id.toString()}});
        notify("warning", "File transfer directory could not be prepared; drive redirection is off for this session",
               s.endpointKey);
        return;
    }
    const bool production = zoneOf(s.endpointKey) == clipboard::TrustZone::Production;
    s.driveDirectory = dir.string();
    s.driveReadOnly = mode == v1::DRIVE_REDIRECTION_MODE_READ_ONLY || production;
    auto* d = c->mutable_drive_redirection();
    d->set_enabled(true);
    d->set_directory(s.driveDirectory);
    d->set_name(cleanText(s.profile.drive_name(), 32));
    d->set_read_only(s.driveReadOnly);
    count("drive_redirections_requested");
    if (production && mode == v1::DRIVE_REDIRECTION_MODE_READ_WRITE)
        log::info(kLog, "drive.forced_read_only", {{"session", s.id.toString()}, {"reason", "restricted trust zone"}});
}

// ---------------------------------------------------------------- clipboard policy per trust zone

// Rich formats (HTML, images) never leave or enter the restricted and the untrusted zone; core
// additionally only offers them to a target in the SAME zone as their origin (clipboard.cpp).
bool Core::zoneAllowsRichClipboard(const std::string& endpointKey) const {
    const auto z = zoneOf(endpointKey);
    return z != clipboard::TrustZone::Production && z != clipboard::TrustZone::Untrusted;
}

void Core::applyZoneClipboardPolicy(const SessionRt& s, v1::ClipboardPolicy* policy) const {
    const bool rich = zoneAllowsRichClipboard(s.endpointKey) && policy->direction() != v1::CLIPBOARD_DIRECTION_DISABLED;
    policy->set_allow_html(rich);
    policy->set_allow_images(rich);
}

// ---------------------------------------------------------------- audio output state

void Core::onAudioFormat(SessionRt& s, const v1::AudioFormatChanged& fmt) {
    v1::AudioFormatChanged f = fmt;
    f.set_detail(cleanText(f.detail(), 200));
    f.clear_shm_name();
    f.set_codec(cleanText(f.codec(), 32));
    const bool changed = !s.haveAudioOutput || f.output_state() != s.audioOutput.output_state() ||
                         f.muted() != s.audioOutput.muted() || f.volume() != s.audioOutput.volume() ||
                         f.detail() != s.audioOutput.detail() || f.sample_rate() != s.audioOutput.sample_rate() ||
                         f.channels() != s.audioOutput.channels();
    s.audioOutput = f;
    s.haveAudioOutput = true;
    count("audio_output_reports");
    if (changed)
        publishSession(s);  // frame counters alone do not republish the session
}

// ---------------------------------------------------------------- displays (§25.4, §25.5)

void Core::onMonitorLayout(SessionRt& s, const v1::RemoteMonitorLayoutChanged& layout) {
    if (layout.monitors_size() > 16 || layout.desktop_width() > 32768 || layout.desktop_height() > 32768)
        return;
    s.monitorLayout = layout;
    s.haveMonitorLayout = true;
    count("monitor_layout_reports");
    v1::StateEvent ev;
    ev.mutable_monitor_layout_changed()->set_session_id(s.key);
    *ev.mutable_monitor_layout_changed()->mutable_layout() = layout;
    broadcast(std::move(ev));
    publishSession(s);
}

void Core::onDisplayResult(SessionRt& s, const v1::DisplayRequestResult& result) {
    s.displayResult = result;
    s.displayResult.mutable_error()->set_message(cleanText(result.error().message()));
    s.haveDisplayResult = true;
    count(result.applied() ? "display_requests_applied" : "display_requests_refused");
    v1::StateEvent ev;
    ev.mutable_display_request_result()->set_session_id(s.key);
    *ev.mutable_display_request_result()->mutable_result() = s.displayResult;
    broadcast(std::move(ev));
    publishSession(s);
}

// A tile that asks for the remote resolution to follow its size (FIT_MODE_MATCH_REMOTE): an
// automatic request, which the worker rate-limits (>= 15 % area change, >= 5 s apart).
void Core::autoResizeForTile(SessionRt& s, const v1::Tile* tile, const v1::ReportTileGeometry& g) {
    if (!tile || tile->fit_mode() != v1::FIT_MODE_MATCH_REMOTE || !session::isConnected(s.sm.state()))
        return;
    if (!s.haveCaps || !s.caps.video().dynamic_resolution())
        return;
    const auto w = g.pixel_size().width(), h = g.pixel_size().height();
    if (w < 200 || h < 200 || w > 16384 || h > 16384)
        return;
    v1::CoreToWorker m;
    auto* r = m.mutable_request_resolution();
    r->mutable_display()->set_width(w);
    r->mutable_display()->set_height(h);
    r->mutable_display()->set_scale_percent(
        g.scale() > 0 ? static_cast<std::uint32_t>(std::clamp(g.scale() * 100.0, 100.0, 500.0)) : 100);
    r->set_automatic(true);
    if (sendToWorker(s, m))
        count("display_requests_automatic");
}

void Core::registerDisplayCommands() {
    auto target = [this](const Args& a) -> Result<SessionRt*> {
        SessionRt* s = nullptr;
        if (arg(a, "endpoint").empty()) {
            s = sessionByKey(focused_);
        } else if (const auto* e = resolveEndpoint(arg(a, "endpoint"))) {
            s = sessionForEndpoint(e->id());
        } else {
            return fail(ErrorCode::NotFound, "endpoint not found (or ambiguous)");
        }
        if (!s || !session::isConnected(s->sm.state()))
            return fail(ErrorCode::Unavailable, "no connected session for that endpoint");
        // Honest capability gate: never pretend a session can be resized (§40.1).
        if (!s->haveCaps || !s->caps.video().dynamic_resolution())
            return fail(ErrorCode::Unsupported,
                        "this session cannot change its remote resolution (no dynamic resolution)");
        return s;
    };
    registerCommand("session.resize", "Request a remote desktop size", domain::CommandCategory::Session,
                    {"endpoint", "width", "height", "scale"}, [this, target](const Args& a, ResultMap* r) -> Status {
                        auto s = target(a);
                        if (!s)
                            return std::unexpected(s.error());
                        const long w = std::atol(arg(a, "width").c_str()), h = std::atol(arg(a, "height").c_str());
                        const long scale = arg(a, "scale").empty() ? 100 : std::atol(arg(a, "scale").c_str());
                        if (w < 200 || h < 200 || w > 16384 || h > 16384 || scale < 100 || scale > 500)
                            return fail(ErrorCode::InvalidArgument,
                                        "width/height must be 200..16384 and scale 100..500");
                        v1::CoreToWorker m;
                        auto* d = m.mutable_request_resolution()->mutable_display();
                        d->set_width(static_cast<std::uint32_t>(w));
                        d->set_height(static_cast<std::uint32_t>(h));
                        d->set_scale_percent(static_cast<std::uint32_t>(scale));
                        m.mutable_request_resolution()->set_automatic(false);  // explicit user action
                        if (!sendToWorker(**s, m))
                            return fail(ErrorCode::Unavailable, "worker not reachable");
                        count("display_requests_explicit");
                        (*r)["session"] = (*s)->id.toString();
                        (*r)["status"] = "requested";  // the outcome arrives as display_request_result
                        return {};
                    });
    // monitors = "x,y,w,h;x,y,w,h" in remote desktop pixels (any origin), primary = index,
    // scales = "100;150" (optional, parallel to monitors).
    registerCommand(
        "session.monitors.set", "Request a remote monitor layout", domain::CommandCategory::Session,
        {"endpoint", "monitors", "primary", "scales"}, [this, target](const Args& a, ResultMap* r) -> Status {
            auto s = target(a);
            if (!s)
                return std::unexpected(s.error());
            if (!(*s)->caps.video().multi_monitor())
                return fail(ErrorCode::Unsupported, "this session does not support multi-monitor layouts");
            std::vector<std::vector<long>> rows, scales;
            if (!parseRows(arg(a, "monitors"), 4, &rows) || rows.size() > 16)
                return fail(ErrorCode::InvalidArgument, "monitors must be 1..16 rects 'x,y,w,h;x,y,w,h'");
            if (!arg(a, "scales").empty() && (!parseRows(arg(a, "scales"), 1, &scales) || scales.size() != rows.size()))
                return fail(ErrorCode::InvalidArgument, "scales must list one percentage per monitor ('100;150')");
            const long primary = arg(a, "primary").empty() ? 0 : std::atol(arg(a, "primary").c_str());
            if (primary < 0 || primary >= static_cast<long>(rows.size()))
                return fail(ErrorCode::InvalidArgument, "primary is not a monitor index");
            v1::CoreToWorker m;
            auto* d = m.mutable_request_resolution()->mutable_display();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto& row = rows[i];
                if (row[2] < 200 || row[3] < 200 || row[2] > 16384 || row[3] > 16384 || std::labs(row[0]) > 65535 ||
                    std::labs(row[1]) > 65535)
                    return fail(ErrorCode::InvalidArgument, "monitor rect out of range");
                auto* rect = d->add_monitors();
                rect->set_x(static_cast<std::int32_t>(row[0]));
                rect->set_y(static_cast<std::int32_t>(row[1]));
                rect->set_width(static_cast<std::uint32_t>(row[2]));
                rect->set_height(static_cast<std::uint32_t>(row[3]));
                if (!scales.empty()) {
                    if (scales[i][0] < 100 || scales[i][0] > 500)
                        return fail(ErrorCode::InvalidArgument, "scale must be 100..500");
                    d->add_monitor_scale_percent(static_cast<std::uint32_t>(scales[i][0]));
                }
            }
            d->set_primary_monitor_index(static_cast<std::uint32_t>(primary));
            m.mutable_request_resolution()->set_automatic(false);
            if (!sendToWorker(**s, m))
                return fail(ErrorCode::Unavailable, "worker not reachable");
            count("monitor_layout_requests");
            (*r)["session"] = (*s)->id.toString();
            (*r)["monitors"] = std::to_string(rows.size());
            (*r)["status"] = "requested";  // the effect arrives as monitor_layout_changed / display_request_result
            return {};
        });
}

}  // namespace remotewm::core
