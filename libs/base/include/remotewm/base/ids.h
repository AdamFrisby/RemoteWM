// Strong typed 128-bit IDs (design §21.1 "strong typed IDs").
#pragma once
#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace remotewm {

struct Uuid {
    std::array<std::uint8_t, 16> bytes{};

    static Uuid generate();                                   // random v4 (v7-style time prefix not guaranteed)
    static std::optional<Uuid> parse(std::string_view text);  // canonical 8-4-4-4-12 hex
    static std::optional<Uuid> fromBytes(std::string_view raw16);
    std::string toString() const;  // canonical lowercase
    std::string toBytes() const;   // 16 raw bytes (protobuf `bytes`)
    bool isNil() const noexcept;
    auto operator<=>(const Uuid&) const = default;
};

template <typename Tag>
struct TypedId {
    Uuid value{};

    static TypedId generate() { return TypedId{Uuid::generate()}; }
    static std::optional<TypedId> parse(std::string_view text) {
        if (auto u = Uuid::parse(text))
            return TypedId{*u};
        return std::nullopt;
    }
    std::string toString() const { return value.toString(); }
    bool isNil() const noexcept { return value.isNil(); }
    auto operator<=>(const TypedId&) const = default;
};

using EndpointId = TypedId<struct EndpointIdTag>;
using ConnectionProfileId = TypedId<struct ConnectionProfileIdTag>;
using CredentialId = TypedId<struct CredentialIdTag>;
using SessionId = TypedId<struct SessionIdTag>;
using SurfaceId = TypedId<struct SurfaceIdTag>;
using WorkspaceId = TypedId<struct WorkspaceIdTag>;
using TileId = TypedId<struct TileIdTag>;
using ZoneId = TypedId<struct ZoneIdTag>;
using TopologyProfileId = TypedId<struct TopologyProfileIdTag>;
using RelayId = TypedId<struct RelayIdTag>;
using CompanionId = TypedId<struct CompanionIdTag>;
using ProjectionId = TypedId<struct ProjectionIdTag>;
using VirtualDesktopId = TypedId<struct VirtualDesktopIdTag>;
using ControllerId = TypedId<struct ControllerIdTag>;

}  // namespace remotewm

template <>
struct std::hash<remotewm::Uuid> {
    std::size_t operator()(const remotewm::Uuid& u) const noexcept {
        std::uint64_t a = 0, b = 0;
        for (int i = 0; i < 8; ++i) {
            a = (a << 8) | u.bytes[i];
            b = (b << 8) | u.bytes[8 + i];
        }
        return std::hash<std::uint64_t>{}(a ^ (b * 0x9E3779B97F4A7C15ull));
    }
};
template <typename Tag>
struct std::hash<remotewm::TypedId<Tag>> {
    std::size_t operator()(const remotewm::TypedId<Tag>& id) const noexcept {
        return std::hash<remotewm::Uuid>{}(id.value);
    }
};
