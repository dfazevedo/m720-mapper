#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace m720::hidpp {

using Byte = std::uint8_t;
using Cid = std::uint16_t;
using Packet = std::array<Byte, 18>;
using HidReport = std::array<Byte, 20>;

inline constexpr Byte long_report_id = 0x11;
inline constexpr Byte ble_device_index = 0xFF;
inline constexpr Cid back = 0x0053;
inline constexpr Cid forward = 0x0056;
inline constexpr Cid thumb = 0x00D0;
inline constexpr std::array targets{back, forward, thumb};

constexpr Byte address(Byte function, Byte software_id) {
    return static_cast<Byte>((function << 4) | software_id);
}

constexpr Packet request(Byte feature, Byte function, Byte software_id, std::span<const Byte> parameters) {
    Packet packet{feature, address(function, software_id)};
    for (std::size_t i = 0; i < parameters.size() && i < packet.size() - 2; ++i) packet[i + 2] = parameters[i];
    return packet;
}

constexpr HidReport to_hid_report(const Packet& packet, Byte device_index = ble_device_index) {
    HidReport report{};
    report[0] = long_report_id;
    report[1] = device_index;
    for (std::size_t i = 0; i < packet.size(); ++i) report[i + 2] = packet[i];
    return report;
}

constexpr bool from_hid_report(std::span<const Byte> report, Packet& out) {
    if (report.size() < HidReport{}.size() || report[0] != long_report_id) return false;
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = report[i + 2];
    return true;
}

constexpr bool is_wireless_reconnect(const Packet& packet, Byte feature_1d4b) {
    // HID++ 2.0 0x1D4B (Wireless Device Status) event 0: byte 2 == 1 means reconnection.
    return feature_1d4b != 0 && packet[0] == feature_1d4b && packet[1] == 0x00 && packet[2] == 0x01;
}

constexpr std::array<Byte, 5> set_reporting_params(Cid cid, bool divert) {
    return {
        static_cast<Byte>(cid >> 8),
        static_cast<Byte>(cid & 0xFF),
        static_cast<Byte>(divert ? 3 : 2),
        0,
        0,
    };
}

enum class Reply { unrelated, success, device_error };

constexpr Reply classify(const Packet& packet, Byte feature, Byte function_address) {
    if (packet[0] == 0xFF && packet[1] == feature && packet[2] == function_address) return Reply::device_error;
    if (packet[0] == feature && packet[1] == function_address) return Reply::success;
    return Reply::unrelated;
}

constexpr Cid word(const Packet& packet, std::size_t offset) {
    return static_cast<Cid>((packet[offset] << 8) | packet[offset + 1]);
}

struct Reporting {
    Cid cid{};
    Byte flags{};
    Cid remap{};

    constexpr bool diverted() const { return (flags & 1) != 0; }
    constexpr Byte with_divert(bool on) const { return static_cast<Byte>((flags & 0xFE) | (on ? 1 : 0)); }
};

constexpr Reporting reporting(const Packet& packet) {
    return {word(packet, 2), packet[4], word(packet, 5)};
}

using Snapshot = std::array<Reporting, targets.size()>;

// Mark writes before issuing them. A timeout can still mean firmware applied the request.
class ReportingPlan {
public:
    explicit constexpr ReportingPlan(Snapshot baseline) : baseline_(baseline) {}

    constexpr bool has_unarmed() const { return attempted_ < baseline_.size(); }
    constexpr Reporting next_to_arm() { return baseline_[attempted_++]; }
    constexpr bool has_to_restore() const { return attempted_ != 0; }
    constexpr Reporting next_to_restore() { return baseline_[--attempted_]; }
    constexpr std::size_t armed_count() const { return attempted_; }

private:
    Snapshot baseline_;
    std::size_t attempted_{};
};

// Adaptive retry schedule for transient HID/BLE bring-up races.
class RetryBackoff {
public:
    static constexpr std::array<std::uint32_t, 6> delays_ms{50, 100, 150, 250, 500, 1000};

    constexpr std::uint32_t next_ms() {
        const auto ms = delays_ms[index_];
        if (index_ + 1 < delays_ms.size()) ++index_;
        return ms;
    }

    constexpr void reset() { index_ = 0; }

private:
    std::size_t index_{};
};

class Buttons {
public:
    explicit constexpr Buttons(Byte feature) : feature_(feature) {}

    constexpr void reset() { held_ = 0; }

    // Returns newly pressed target CIDs in the order reported by the device, then zero padding.
    constexpr std::array<Cid, targets.size()> update(const Packet& packet) {
        std::array<Cid, targets.size()> presses{};
        if (packet[0] != feature_ || packet[1] != 0) return presses;

        unsigned current = 0;
        std::size_t count = 0;
        for (std::size_t offset = 2; offset < 10; offset += 2) {
            const auto cid = word(packet, offset);
            for (std::size_t i = 0; i < targets.size(); ++i) {
                if (targets[i] != cid) continue;
                const auto bit = 1u << i;
                if (((held_ | current) & bit) == 0) presses[count++] = cid;
                current |= bit;
                break;
            }
        }
        held_ = current;
        return presses;
    }

private:
    Byte feature_;
    unsigned held_{};
};

} // namespace m720::hidpp
