#include "remotewm/stream/transport_factory.h"

namespace remotewm::stream {

Result<std::unique_ptr<Transport>> makeServerTransport(const TransportSpec& s) {
    if (s.kind == "quic") {
        auto t = QuicTransport::listen(s.host, s.port, s.quic);
        if (!t)
            return std::unexpected(t.error());
        return std::unique_ptr<Transport>(std::move(*t));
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
        auto t = QuicTransport::connect(s.host, s.port, s.quic);
        if (!t)
            return std::unexpected(t.error());
        return std::unique_ptr<Transport>(std::move(*t));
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
