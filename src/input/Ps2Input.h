#pragma once
#include "input/ControllerInput.h"
#include <linux/input.h>
#include <string>

namespace mistercast {
using KeyboardBitmap = std::array<std::uint8_t, 32>;
struct MouseSnapshot {
    std::uint8_t buttons{};
    int x{}, y{}, wheel{};
    bool oneShot{};
};

struct Ps2Packet {
    std::uint32_t frame{};
    std::uint8_t order{};
    KeyboardBitmap keys{};
    bool corrected{};
    std::optional<MouseSnapshot> mouse;
};

std::optional<Ps2Packet> decodePs2Packet(std::span<const std::uint8_t> bytes);
std::vector<input_event> keyboardEvents(const KeyboardBitmap& before, const KeyboardBitmap& after);
std::vector<input_event> mouseEvents(std::uint8_t before, const MouseSnapshot& after);

class Ps2Input {
public:
    using Clock = ControllerInput::Clock;
    Ps2Input(std::chrono::milliseconds legacyTimeout, std::chrono::milliseconds correctedTimeout)
        : legacyTimeout_(legacyTimeout), correctedTimeout_(correctedTimeout) {}
    bool accept(const Ps2Packet& packet, Clock::time_point now);
    bool expire(Clock::time_point now);
    bool live() const { return live_; }
private:
    std::chrono::milliseconds legacyTimeout_, correctedTimeout_;
    bool corrected_{};
    Clock::time_point received_{};
    std::uint32_t frame_{};
    std::uint8_t order_{};
    bool live_{};
};

std::chrono::milliseconds correctedPs2Timeout(double blitsPerSecond);

class VirtualDesktopInput {
public:
    enum class Kind { Keyboard, Mouse };
    explicit VirtualDesktopInput(Kind kind) : kind_(kind) {}
    ~VirtualDesktopInput();
    VirtualDesktopInput(const VirtualDesktopInput&) = delete;
    VirtualDesktopInput& operator=(const VirtualDesktopInput&) = delete;

    const char* name() const;
    bool exists() const { return fd_ >= 0; }
    const std::string& sysname() const { return sysname_; }
    bool create(std::string& error);
    bool update(const KeyboardBitmap& keys, std::string& error);
    bool update(MouseSnapshot mouse, unsigned percent, std::string& error);
    void close();
private:
    bool writeEvents(std::span<const input_event> events, std::string& error);

    Kind kind_;
    int fd_{-1};
    std::string sysname_;
    KeyboardBitmap keys_{};
    std::uint8_t buttons_{};
    int xRemainder_{}, yRemainder_{};
    unsigned percent_{100};
};
}
