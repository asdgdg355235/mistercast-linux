#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace mistercast {
struct UdpRoute;
struct DesktopForwarding {
    bool keyboard{};
    bool mouse{};
    unsigned mousePercent{100};
    bool enabled() const { return keyboard || mouse; }
};

class ControllerReceiver {
public:
    using Warning = std::function<void(const std::string&)>;
    static constexpr std::uint16_t Port = 32101;
    ~ControllerReceiver();
    // Register before the streaming CMD_INIT: upstream consumes registration there.
    bool start(const std::string& host, const std::string& ipcPath,
               Warning warning, std::string& error, std::uint16_t port = Port,
               bool systemGamepads = false, double blitsPerSecond = 60.0,
               const UdpRoute* mediaRoute = nullptr, DesktopForwarding desktop = {});
    void activate() { active_ = true; }
    void stop();
    void setSystemGamepads(bool enabled) { systemGamepads_ = enabled; }
    void setDesktopForwarding(DesktopForwarding desktop)
    {
        desktopMode_ = (desktop.keyboard ? 1u : 0u) | (desktop.mouse ? 2u : 0u);
        mousePercent_ = desktop.mousePercent;
    }
    // Bit 0 selects controller 1 and bit 1 selects controller 2.
    void setGamepadSlots(unsigned mask) { gamepadSlots_ = mask; }
private:
    std::jthread thread_;
    std::atomic_bool active_{}, systemGamepads_{};
    std::atomic<unsigned> gamepadSlots_{3};
    std::atomic<unsigned> desktopMode_{}, mousePercent_{100};
};
} // namespace mistercast
