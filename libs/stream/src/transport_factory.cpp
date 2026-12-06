#include "remotewm/stream/transport_factory.h"

namespace remotewm::stream {

// REMOTEWM_STREAM_NO_QUIC: Windows builds (remotewm-host, the Windows controller's stream worker, ADR 0016) carry the
// bespoke AEAD UDP transport only.
Result<std::unique_ptr<Transport>> makeServerTransport(const TransportSpec& s) {
    if (s.kind == "quic") {
#ifdef REMOTEWM_STREAM_NO_QUIC
        return fail(ErrorCode::Unsupported, "this build has no QUIC transport (use udp)");
#else
        auto t = QuicTransport::listen(s.host, s.port, s.quic);
        if (!t)
            return std::unexpected(t.error());
        return std::unique_ptr<Transport>(std::move(*t));
#endif
    }
    if (s.kind != "udp")
        return fail(ErrorCode::InvalidArgument, "transport must be udp or quic");
    auto t = UdpTransport::listen(s.host, s.port, s.psk, s.udp);
    if (!t)
        return std::unexpected(t.error());
    return std::unique_ptr<Transport>(std::move(*t));
}

Result<std::unique_ptr<Transport>> makeClientTransport(const TransportSpec& s) {
    if (s.kind == "quic") {
#ifdef REMOTEWM_STREAM_NO_QUIC
        return fail(ErrorCode::Unsupported, "this build has no QUIC transport (use udp)");
#else
        auto t = QuicTransport::connect(s.host, s.port, s.quic);
        if (!t)
            return std::unexpected(t.error());
        return std::unique_ptr<Transport>(std::move(*t));
#endif
    }
    if (s.kind != "udp")
        return fail(ErrorCode::InvalidArgument, "transport must be udp or quic");
    auto t = UdpTransport::connect(s.host, s.port, s.psk, s.udp);
    if (!t)
        return std::unexpected(t.error());
    return std::unique_ptr<Transport>(std::move(*t));
}

bool reliableControl(const TransportSpec& s) {
    return s.kind == "quic" && !s.quic.inputDatagrams;
}

}  // namespace remotewm::stream
