// FreeRDP last-error -> remotewm error mapping (compat module; pinned to FreeRDP 3.x error.h).
#include <freerdp/error.h>
#include <freerdp/freerdp.h>

#include "remotewm/rdp/logic.h"

namespace remotewm::rdp {

RdpError mapFreeRdpError(std::uint32_t code) {
    auto mk = [code](ErrorCode ec, RdpErrorKind kind, const char* what) {
        std::string msg = what;
        if (const char* name = freerdp_get_last_error_name(code)) {
            msg += " (";
            msg += name;
            msg += ")";
        }
        return RdpError{Error{ec, std::move(msg)}, kind, code};
    };
    switch (code) {
        case FREERDP_ERROR_SUCCESS:
            return RdpError{Error{ErrorCode::Unknown, "no error"}, RdpErrorKind::None, code};
        case FREERDP_ERROR_AUTHENTICATION_FAILED:
        case FREERDP_ERROR_CONNECT_LOGON_FAILURE:
        case FREERDP_ERROR_CONNECT_WRONG_PASSWORD:
        case FREERDP_ERROR_CONNECT_NO_OR_MISSING_CREDENTIALS:
        case FREERDP_ERROR_CONNECT_PASSWORD_EXPIRED:
        case FREERDP_ERROR_CONNECT_PASSWORD_MUST_CHANGE:
        case FREERDP_ERROR_CONNECT_PASSWORD_CERTAINLY_EXPIRED:
        case FREERDP_ERROR_CONNECT_ACCOUNT_DISABLED:
        case FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT:
        case FREERDP_ERROR_CONNECT_ACCOUNT_EXPIRED:
        case FREERDP_ERROR_CONNECT_ACCOUNT_RESTRICTION:
        case FREERDP_ERROR_CONNECT_CLIENT_REVOKED:
        case FREERDP_ERROR_SERVER_FRESH_CREDENTIALS_REQUIRED:
            return mk(ErrorCode::Unauthenticated, RdpErrorKind::Authentication, "authentication failed");
        case FREERDP_ERROR_CONNECT_ACCESS_DENIED:
        case FREERDP_ERROR_INSUFFICIENT_PRIVILEGES:
        case FREERDP_ERROR_CONNECT_LOGON_TYPE_NOT_GRANTED:
        case FREERDP_ERROR_SERVER_INSUFFICIENT_PRIVILEGES:
        case FREERDP_ERROR_SERVER_DENIED_CONNECTION:
            return mk(ErrorCode::PermissionDenied, RdpErrorKind::AccessDenied, "access denied");
        case FREERDP_ERROR_DNS_ERROR:
        case FREERDP_ERROR_DNS_NAME_NOT_FOUND:
        case FREERDP_ERROR_CONNECT_FAILED:
        case FREERDP_ERROR_CONNECT_TRANSPORT_FAILED:
        case FREERDP_ERROR_CONNECT_TARGET_BOOTING:
        case FREERDP_ERROR_CONNECT_KDC_UNREACHABLE:
        case FREERDP_ERROR_CONNECT_UNDEFINED:
            return mk(ErrorCode::Unavailable, RdpErrorKind::Network, "endpoint unreachable");
        case FREERDP_ERROR_TLS_CONNECT_FAILED:
        case FREERDP_ERROR_SECURITY_NEGO_CONNECT_FAILED:
        case FREERDP_ERROR_MCS_CONNECT_INITIAL_ERROR:
        case FREERDP_ERROR_CONNECT_HYBRID_REQUIRED_BY_SERVER:
        case FREERDP_ERROR_CONNECT_NTLM_BLOCKED:
            return mk(ErrorCode::ProtocolError, RdpErrorKind::Security, "security negotiation failed");
        case FREERDP_ERROR_CONNECT_CANCELLED:
            return mk(ErrorCode::Cancelled, RdpErrorKind::Cancelled, "connection cancelled");
        case FREERDP_ERROR_CONNECT_ACTIVATION_TIMEOUT:
        case FREERDP_ERROR_IDLE_TIMEOUT:
        case FREERDP_ERROR_LOGON_TIMEOUT:
            return mk(ErrorCode::Timeout, RdpErrorKind::Timeout, "timed out");
        case FREERDP_ERROR_DISCONNECTED_BY_OTHER_CONNECTION:
        case FREERDP_ERROR_RPC_INITIATED_DISCONNECT:
        case FREERDP_ERROR_RPC_INITIATED_LOGOFF:
        case FREERDP_ERROR_RPC_INITIATED_DISCONNECT_BY_USER:
        case FREERDP_ERROR_LOGOFF_BY_USER:
            return mk(ErrorCode::Unavailable, RdpErrorKind::ServerDisconnect, "session ended by server");
        default:
            break;
    }
    // ERRINFO licensing range (MS-RDPBCGR 2.2.5.1.1: 0x100..0x10A).
    if (GET_FREERDP_ERROR_CLASS(code) == FREERDP_ERROR_ERRINFO_CLASS) {
        const std::uint32_t type = GET_FREERDP_ERROR_TYPE(code);
        if (type >= 0x100 && type <= 0x10F)
            return mk(ErrorCode::PermissionDenied, RdpErrorKind::Licence, "licensing error");
        return mk(ErrorCode::Unavailable, RdpErrorKind::ServerDisconnect, "session ended by server");
    }
    if (GET_FREERDP_ERROR_CLASS(code) == FREERDP_ERROR_CONNECT_CLASS)
        return mk(ErrorCode::Unavailable, RdpErrorKind::Network, "connect failed");
    return mk(ErrorCode::ProtocolError, RdpErrorKind::Other, "RDP protocol error");
}

std::optional<RdpError> classifyCapabilityRefusal(std::uint32_t code, const GfxNegotiation& gfx) {
    if (GET_FREERDP_ERROR_CLASS(code) != FREERDP_ERROR_ERRINFO_CLASS)
        return std::nullopt;
    const std::uint32_t info = GET_FREERDP_ERROR_TYPE(code);
    const bool graphicsRefused =
        info == ERRINFO_GRAPHICS_MODE_NOT_SUPPORTED || info == ERRINFO_GRAPHICS_SUBSYSTEM_FAILED;
    const bool refusedAfterCaps = info == ERRINFO_RPC_INITIATED_DISCONNECT && gfx.channelOpened && !gfx.capsConfirmed &&
                                  !gfx.offeredH264 && gfx.msSinceChannelOpen <= kGfxRefusalWindowMs;
    if (!graphicsRefused && !refusedAfterCaps)
        return std::nullopt;
    std::string msg;
    if (gfx.offeredH264) {
        msg = "the server refused this client's graphics capabilities";
    } else if (gfx.h264Available) {
        msg =
            "the server requires H.264 (AVC420) graphics, which is disabled for this connection "
            "(protocol option rdp.gfx_h264=off)";
    } else {
        msg =
            "the server requires H.264 (AVC420) graphics, which this build cannot decode "
            "(FreeRDP without an H.264 decoder)";
    }
    if (refusedAfterCaps)
        msg += ": it closed the connection right after the graphics capability exchange";
    if (const char* name = freerdp_get_last_error_name(code)) {
        msg += " (";
        msg += name;
        msg += ")";
    }
    return RdpError{Error{ErrorCode::Unsupported, std::move(msg)}, RdpErrorKind::Capability, code};
}

}  // namespace remotewm::rdp
