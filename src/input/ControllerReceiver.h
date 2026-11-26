#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace mistercast {
struct UdpRoute;

class ControllerReceiver {
public:
    using Warning = std::function<void(const std::string&)>;
    static constexpr std::uint16_t Port = 32101;
    ~ControllerReceiver();
    // Register before the streaming CMD_INIT: upstream consumes registration there.
    bool start(const std::string& host, const std::string& ipcPath,
               Warning warning, std::string& error, std::uint16_t port = Port,
               bool systemGamepads = false, double blitsPerSecond = 60.0,
               const UdpRoute* mediaRoute = nullptr);
    void activate() { active_ = true; }
    void stop();
    // Bit 0 selects controller 1 and bit 1 selects controller 2.
    void setGamepadSlots(unsigned mask) { gamepadSlots_ = mask; }
private:
    std::jthread thread_;
    std::atomic_bool active_{};
    std::atomic<unsigned> gamepadSlots_{3};
};
} // namespace mistercast
