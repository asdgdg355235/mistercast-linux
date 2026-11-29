#pragma once
#include "input/ControllerMapping.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace mistercast {
// Frame serial arithmetic handles rollover. Order is numeric within a blit.
constexpr bool newerInputSnapshot(std::uint32_t frame, std::uint8_t order,
                                  std::uint32_t previousFrame, std::uint8_t previousOrder)
{
    const auto delta = std::uint32_t(frame - previousFrame);
    return delta == 0 ? order > previousOrder : delta < 0x80000000u;
}

inline std::uint32_t inputFrame(std::span<const std::uint8_t> bytes)
{
    std::uint32_t frame = 0;
    for (unsigned i = 0; i < 4; ++i) frame |= std::uint32_t(bytes[i]) << (8 * i);
    return frame;
}

struct ControllerPacket {
    std::uint32_t frame{};
    std::uint8_t order{};
    std::array<std::uint16_t, 2> buttons{};
    bool analog{};
    std::array<std::array<int, 4>, 2> axes{};
    std::array<std::array<std::uint8_t, 2>, 2> triggers{};
};
// Native forwarding uses this registration on port 32101. See docs/linux-input.md.
inline constexpr std::array<std::uint8_t, 5> TriggerRegistration{'G', 'M', 'T', 'R', 1};
std::optional<ControllerPacket> decodeControllerPacket(std::span<const std::uint8_t> bytes,
                                                       bool triggerExtension = false);
std::string_view mpvCommand(PlaybackAction action);
class ControllerInput {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto RepeatDelay = std::chrono::milliseconds(400);
    static constexpr auto RepeatInterval = std::chrono::milliseconds(150);
    // Upstream sends idle snapshots only every 2700 blits (45 s at 60 Hz).
    static constexpr auto InputTimeout = std::chrono::seconds(60);
    explicit ControllerInput(std::chrono::milliseconds timeout = InputTimeout) : timeout_(timeout) {}
    // Returns false for duplicates/out-of-order events. No state changes on rejection.
    bool update(const ControllerPacket& packet, Clock::time_point now,
                std::vector<PlaybackAction>& actions);
    std::vector<PlaybackAction> tick(Clock::time_point now);
    void reset();
    void suppressHeld() { suppressed_ = held_; nextRepeat_ = {}; }
    const std::array<std::uint16_t, 2>& held() const { return held_; }
    const std::array<std::uint16_t, 2>& pressed() const { return pressed_; }
    const std::array<std::uint16_t, 2>& released() const { return released_; }
private:
    void expire(Clock::time_point now);
    std::chrono::milliseconds timeout_;
    std::array<std::uint16_t, 2> held_{}, pressed_{}, released_{}, suppressed_{};
    std::array<Clock::time_point, playbackBindings.size()> nextRepeat_{};
    ControllerPacket last_{};
    Clock::time_point lastReceived_{};
    bool haveSequence_{}, recovering_{};
};
} // namespace mistercast
