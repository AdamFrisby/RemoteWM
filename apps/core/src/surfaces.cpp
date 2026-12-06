// Surface announcements and frame-ring descriptor relay (docs/protocol/worker-launch.md "Frames",
// security review 2026-12-05 finding 4).
//
// Core keeps the sealed ring memfd of every fd-backed surface and hands a duplicate to exactly
// ONE subscribed client, the "ring reader": the client that subscribed most recently with
// SubscribeRequest.accepts_fd_rings. A ring has a single reader slot (pin / acknowledge words in
// its control page), so two shells mapping the same ring would corrupt each other's view; when a
// second fd-capable client subscribes, the previous reader is told that its fd surfaces are gone
// (surface_changed{removed}) and the new one receives them ("latest subscriber wins"). When the
// reader leaves, the most recent remaining fd-capable subscriber takes over.
//
// Clients without accepts_fd_rings are only served named-shm surfaces (test / tool workers only:
// production workers publish sealed memfds). An fd-only surface is invisible to such a legacy
// shell: it is neither announced to it nor listed in the Session.surfaces it is sent, and the
// client is told once why (log line + a warning notification to that client). Per-window seamless
// surfaces (shm.window_id != 0) are only announced to clients that set SubscribeRequest.window_surfaces.
#include "core.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"  // must precede Qt headers (member named `slots`)

namespace remotewm::core {
namespace {
const char* kLog = "core.surface";
}

Core::SurfaceDelivery Core::surfaceDelivery(const ClientState& c, const v1::SurfaceInfo& info, bool hasFd) const {
    if (!c.subscribed)
        return SurfaceDelivery::None;
    if (info.shm().window_id() != 0 && !c.windowSurfaces)
        return SurfaceDelivery::None;
    if (!hasFd)
        return SurfaceDelivery::Plain;  // named ring: everybody can open it by name
    if (c.serial == ringReader_)
        return SurfaceDelivery::WithFd;
    if (c.fdRings)
        return SurfaceDelivery::None;  // fd-capable, but another client holds the reader slot
    // Legacy client. A shell cannot show the surface; other kinds (CLI watchers, audit) get the
    // descriptor-less event for information.
    return c.kind == v1::CLIENT_KIND_SHELL ? SurfaceDelivery::None : SurfaceDelivery::Plain;
}

void Core::sendSurface(ClientState& c, const v1::SurfaceInfo& info, int ringFd, bool removed) {
    const auto how = surfaceDelivery(c, info, ringFd >= 0);
    if (how == SurfaceDelivery::None) {
        if (ringFd >= 0 && !removed && hidesFdSurfaces(&c) && (info.shm().window_id() == 0 || c.windowSurfaces)) {
            count("surfaces_withheld_from_legacy_shell");
            warnLegacyClient(c, "a surface was announced");
        }
        return;
    }
    v1::CoreToClient out;
    auto* ev = out.mutable_event();
    ev->set_sequence(++eventSeq_);
    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    auto* sc = ev->mutable_surface_changed();
    *sc->mutable_surface() = info;
    sc->set_removed(removed);
    const bool attach = how == SurfaceDelivery::WithFd && !removed;
    sc->mutable_surface()->mutable_shm()->set_ring_fd_attached(attach);
    if (attach) {
        if (auto st = c.conn->sendWithFds(out, std::span<const int>(&ringFd, 1)); !st) {
            log::warn(kLog, "surface.fd_send_failed", {{"reason", st.error().message}});
            count("surface_fd_send_failures");
        } else {
            count("surface_fds_sent");
        }
    } else {
        (void)c.conn->send(out);
    }
}

// Once per subscription: says in the log and to the client itself that it cannot see the live
// (fd-only) surfaces, and how many there are right now.
void Core::warnLegacyClient(ClientState& c, const char* why) {
    if (c.warnedFdOnly || !hidesFdSurfaces(&c))
        return;
    c.warnedFdOnly = true;
    std::int64_t hidden = 0;
    for (const auto& [k, s] : sessions_) {
        hidden += static_cast<std::int64_t>(s->surfaceFds.size());
        if (c.windowSurfaces)
            for (const auto& [sid, ws] : s->windowSurfaces)
                hidden += ws.fd.valid() ? 1 : 0;
    }
    log::warn(kLog, "surface.fd_only_not_visible_to_legacy_shell",
              {{"client", static_cast<std::int64_t>(c.serial)},
               {"hidden_surfaces", hidden},
               {"when", why},
               {"hint",
                "this shell subscribed without SubscribeRequest.accepts_fd_rings: fd-only surfaces are neither "
                "announced to it nor listed in Session.surfaces; it cannot show any live session"}});
    count("legacy_clients_warned");
    v1::CoreToClient out;
    auto* ev = out.mutable_event();
    ev->set_sequence(++eventSeq_);
    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    ev->mutable_notification()->set_severity("warning");
    ev->mutable_notification()->set_text(
        "This client subscribed without accepts_fd_rings: live surfaces are delivered as sealed memfd descriptors only "
        "and are hidden from it (" +
        std::to_string(hidden) + " right now)");
    (void)c.conn->send(out);
}

void Core::announceSurface(const v1::SurfaceInfo& info, int ringFd, bool removed) {
    for (auto& [conn, c] : clients_)
        sendSurface(c, info, ringFd, removed);
}

// What a snapshot cannot carry: the descriptors (at most 4 per message), and window surfaces
// (they are not part of Session.surfaces). withFd: the descriptor-carrying events (ring reader);
// otherwise the named-ring window surfaces.
void Core::sendLiveSurfaces(ClientState& c, bool withFd) {
    for (auto& [k, s] : sessions_) {
        for (auto& [sid, info] : s->surfaces) {
            auto it = s->surfaceFds.find(sid);
            if (withFd && it != s->surfaceFds.end() && it->second.valid() &&
                surfaceDelivery(c, info, true) == SurfaceDelivery::WithFd)
                sendSurface(c, info, it->second.get(), false);
        }
        for (auto& [sid, ws] : s->windowSurfaces) {
            const bool hasFd = ws.fd.valid();
            if (hasFd != withFd)
                continue;
            sendSurface(c, ws.info, hasFd ? ws.fd.get() : -1, false);
        }
    }
}

// The client loses the reader slot: every fd surface it was given is withdrawn.
void Core::retractFdSurfaces(ClientState& c) {
    if (!c.subscribed)
        return;
    auto retract = [&](const v1::SurfaceInfo& info) {
        v1::CoreToClient out;
        auto* ev = out.mutable_event();
        ev->set_sequence(++eventSeq_);
        ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
        *ev->mutable_surface_changed()->mutable_surface() = info;
        ev->mutable_surface_changed()->set_removed(true);
        (void)c.conn->send(out);
    };
    for (auto& [k, s] : sessions_) {
        for (auto& [sid, info] : s->surfaces)
            if (s->surfaceFds.count(sid))
                retract(info);
        for (auto& [sid, ws] : s->windowSurfaces)
            if (ws.fd.valid() && c.windowSurfaces)
                retract(ws.info);
    }
    v1::CoreToClient out;
    auto* ev = out.mutable_event();
    ev->set_sequence(++eventSeq_);
    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    ev->mutable_notification()->set_severity("warning");
    ev->mutable_notification()->set_text(
        "Another client took over the frame rings; this client no longer receives live surfaces");
    (void)c.conn->send(out);
}

// `preferred` (a client that just subscribed with accepts_fd_rings) takes the reader slot;
// nullptr re-elects among the remaining subscribers after the reader left.
void Core::electRingReader(ClientState* preferred) {
    ClientState* next = preferred;
    if (!next) {
        for (auto& [conn, c] : clients_)
            if (c.subscribed && c.fdRings && (!next || c.subscribeOrder > next->subscribeOrder))
                next = &c;
    }
    const std::uint64_t nextSerial = next ? next->serial : 0;
    if (nextSerial == ringReader_) {
        if (next)
            sendLiveSurfaces(*next, true);  // re-subscribe: fresh descriptors
        return;
    }
    if (auto* old = clientBySerial(ringReader_)) {
        ringReader_ = 0;
        retractFdSurfaces(*old);
        log::warn(kLog, "ring_reader.replaced",
                  {{"hint", "frame rings are single-reader; the latest fd-capable subscriber wins"}});
        count("ring_reader_takeovers");
    }
    ringReader_ = nextSerial;
    if (next)
        sendLiveSurfaces(*next, true);
}

void Core::clientUnsubscribed(std::uint64_t serial) {
    bool newReader = false;
    if (serial != 0 && serial == ringReader_) {
        ringReader_ = 0;
        electRingReader(nullptr);
        newReader = ringReader_ != 0;  // the next fd-capable subscriber was just handed the rings
    }
    updateWindowStreamDemand(newReader);
    updateStatsDemand();
}

}  // namespace remotewm::core
