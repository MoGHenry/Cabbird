#pragma once
#include "cabbird/sdk/cpp.hpp"
#include <array>
#include <cstring>

namespace rarityscan::prescan::detail {
struct PacketLayout {
    std::uint32_t objectClass{}, listCount{}, listItems{}, arrayLength{}, arrayHeader{};
    std::uint32_t optionalHas{}, optionalValue{}, optionalWideValue{};
    std::uint32_t opcode{}, data{}, stateMove{}, moveMap{}, moves{}, itemUuid{}, itemInfo{}, position{};
    std::array<std::uint32_t, 3> axes{};
    std::uintptr_t stateClass{};
};
enum class PacketResult { Ignored, Observed, Replaced, Failed };

// Adapted from plugins/SpecialKiboMarkers/map_scan_packet.hpp (AGPL-3.0-only).
// The caller supplies a validated metadata/Profile snapshot. This function only
// touches the selected player's coordinates in the outgoing protobuf object.
inline PacketResult ProcessReport(const CabbirdCoreServiceV1& core, const PacketLayout& l,
    std::uintptr_t message, std::uint16_t opcode, std::uint32_t map, std::uint64_t player,
    bool replace, const std::array<std::int32_t, 3>& target) noexcept {
    auto read = [&]<typename T>(std::uintptr_t address, T& out) {
        return cabbird::sdk::Succeeded(core.read_memory(core.user, address,
            {reinterpret_cast<std::uint8_t*>(&out), sizeof(out)}));
    };
    if (!message) return PacketResult::Ignored;
    std::uint16_t actualOpcode{};
    if (!read(message + l.opcode, actualOpcode)) return PacketResult::Failed;
    if (actualOpcode != opcode) return PacketResult::Ignored;
    std::uintptr_t data{}, cls{}, move{}, list{}, items{};
    if (!read(message + l.data, data)) return PacketResult::Failed;
    if (!data) return PacketResult::Ignored;
    if (!read(data + l.objectClass, cls)) return PacketResult::Failed;
    if (cls != l.stateClass) return PacketResult::Ignored;
    if (!read(data + l.stateMove, move)) return PacketResult::Failed;
    if (!move) return PacketResult::Ignored;
    std::uint8_t has{};
    std::uint32_t actualMap{};
    if (!read(move + l.moveMap + l.optionalHas, has) ||
        !read(move + l.moveMap + l.optionalValue, actualMap)) return PacketResult::Failed;
    if (has != 1 || actualMap != map) return PacketResult::Ignored;
    std::int32_t count{};
    std::uintptr_t capacity{};
    if (!read(move + l.moves, list) || !read(list + l.listCount, count)) return PacketResult::Failed;
    if (count == 0) return PacketResult::Ignored;
    if (count < 0 || count > 256 || !read(list + l.listItems, items) ||
        !read(items + l.arrayLength, capacity) || capacity < static_cast<std::uint32_t>(count)) return PacketResult::Failed;
    for (std::int32_t i{}; i < count; ++i) {
        std::uintptr_t item{}, info{}, position{};
        std::uint64_t uuid{};
        if (!read(items + l.arrayHeader + i * sizeof(void*), item) ||
            !read(item + l.itemUuid + l.optionalHas, has) ||
            !read(item + l.itemUuid + l.optionalWideValue, uuid)) return PacketResult::Failed;
        if (has != 1 || uuid != player) continue;
        if (!read(item + l.itemInfo, info) || !read(info + l.position, position)) return PacketResult::Failed;
        if (!position) return PacketResult::Ignored;
        if (!replace) return PacketResult::Observed;
        const auto size = l.axes[2] - l.axes[0] + sizeof(std::uint64_t);
        std::array<std::uint8_t, 64> bytes{};
        if (size > bytes.size() || !cabbird::sdk::Succeeded(core.read_memory(core.user,
            position + l.axes[0], {bytes.data(), size}))) return PacketResult::Failed;
        for (std::size_t axis{}; axis < l.axes.size(); ++axis) {
            const auto offset = l.axes[axis] - l.axes[0];
            if (bytes[offset + l.optionalHas] != 1) return PacketResult::Failed;
            std::memcpy(bytes.data() + offset + l.optionalValue, &target[axis], sizeof(target[axis]));
        }
        return cabbird::sdk::Succeeded(core.write_memory(core.user, position + l.axes[0],
            {bytes.data(), size})) ? PacketResult::Replaced : PacketResult::Failed;
    }
    return PacketResult::Ignored;
}
} // namespace rarityscan::prescan::detail
