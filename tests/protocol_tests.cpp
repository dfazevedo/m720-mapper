#include "protocol.hpp"

using namespace m720::hidpp;

constexpr bool button_sequence() {
    Buttons buttons(0x0B);
    using Presses = std::array<Cid, targets.size()>;
    if (buttons.update(Packet{0x0B, 0, 0, 0x56, 0, 0x53}) != Presses{forward, back, 0}) return false;
    if (buttons.update(Packet{0x0B, 0, 0, 0x53}) != Presses{}) return false;
    if (buttons.update(Packet{0x0A, 0}) != Presses{}) return false;
    if (buttons.update(Packet{0x0B, 1}) != Presses{}) return false;
    if (buttons.update(Packet{0x0B, 0, 0, 0x53, 0, 0x52}) != Presses{}) return false;
    if (buttons.update(Packet{0x0B, 0, 0, 0xD0, 0, 0xD0}) != Presses{thumb, 0, 0}) return false;
    if (buttons.update(Packet{0x0B, 0}) != Presses{}) return false;
    if (buttons.update(Packet{0x0B, 0, 0, 0xD0}) != Presses{thumb, 0, 0}) return false;
    buttons.reset();
    return buttons.update(Packet{0x0B, 0, 0, 0xD0}) == Presses{thumb, 0, 0};
}

constexpr bool backoff_sequence() {
    RetryBackoff backoff;
    if (backoff.next_ms() != 50) return false;
    if (backoff.next_ms() != 100) return false;
    if (backoff.next_ms() != 150) return false;
    if (backoff.next_ms() != 250) return false;
    if (backoff.next_ms() != 500) return false;
    if (backoff.next_ms() != 1000) return false;
    if (backoff.next_ms() != 1000) return false;
    backoff.reset();
    return backoff.next_ms() == 50;
}

constexpr bool hid_report_roundtrip() {
    constexpr auto ping = request(0, 1, 0x0D, std::array<Byte, 3>{0, 0, 0x6C});
    constexpr auto report = to_hid_report(ping);
    if (report[0] != 0x11 || report[1] != 0xFF || report[2] != 0x00 || report[3] != 0x1D || report[6] != 0x6C) {
        return false;
    }
    Packet decoded{};
    if (!from_hid_report(report, decoded)) return false;
    if (decoded != ping) return false;
    std::array<Byte, 20> short_id{0x10, 0xFF};
    if (from_hid_report(short_id, decoded)) return false;
    return true;
}

int main() {
    constexpr auto ping = request(0, 1, 0x0D, std::array<Byte, 3>{0, 0, 0x6C});
    static_assert(ping == Packet{0, 0x1D, 0, 0, 0x6C});
    static_assert(request(0, 0, 1, std::array<Byte, 2>{0x1B, 4}) == Packet{0, 1, 0x1B, 4});
    static_assert(set_reporting_params(back, true) == std::array<Byte, 5>{0, 0x53, 3, 0, 0});
    static_assert(set_reporting_params(thumb, false) == std::array<Byte, 5>{0, 0xD0, 2, 0, 0});
    static_assert(classify(Packet{0, 0x1D, 4, 5, 0x6C}, 0, 0x1D) == Reply::success);
    static_assert(classify(Packet{0, 0x1E}, 0, 0x1D) == Reply::unrelated);
    static_assert(classify(Packet{0x0B, 0}, 0x0B, 0x21) == Reply::unrelated);
    static_assert(classify(Packet{0xFF, 0x0B, 0x21, 7}, 0x0B, 0x21) == Reply::device_error);
    constexpr auto state = reporting(Packet{0x0B, 0x21, 0, 0x53, 0x11, 0, 0xD0});
    static_assert(state.cid == back && state.flags == 0x11 && state.remap == thumb);
    static_assert(state.diverted() && state.with_divert(false) == 0x10);
    static_assert(button_sequence());
    static_assert(backoff_sequence());
    static_assert(hid_report_roundtrip());
    static_assert(is_wireless_reconnect(Packet{0x04, 0x00, 0x01}, 0x04));
    static_assert(!is_wireless_reconnect(Packet{0x04, 0x00, 0x00}, 0x04));
    static_assert(!is_wireless_reconnect(Packet{0x04, 0x00, 0x01}, 0x00));

    ReportingPlan plan(Snapshot{Reporting{back, 0, 0}, Reporting{forward, 1, 0}, Reporting{thumb, 0, 0}});
    if (plan.has_to_restore() || !plan.has_unarmed() || plan.armed_count() != 0) return 1;
    if (plan.next_to_arm().cid != back || plan.next_to_arm().cid != forward) return 2;
    if (plan.armed_count() != 2) return 3;
    const auto second = plan.next_to_restore();
    if (second.cid != forward || !second.diverted()) return 4;
    const auto first = plan.next_to_restore();
    if (first.cid != back || first.diverted() || plan.has_to_restore()) return 5;
    return 0;
}
