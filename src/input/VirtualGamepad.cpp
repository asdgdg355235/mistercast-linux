#include "input/VirtualGamepad.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace mistercast {
namespace {
input_event event(unsigned short type, unsigned short code, int value)
{
    input_event e{}; e.type = type; e.code = code; e.value = value; return e;
}
}
std::string gamepadName(unsigned slot)
{
    return "MiSTerCast Gamepad " + std::to_string(slot + 1);
}

std::string sdlGamepadGuid(unsigned slot)
{
    const auto name = gamepadName(slot);
    // SDL2/SDL3 Linux evdev GUID with a zero VID: bus, name CRC16, then
    // up to eleven name bytes and a terminating NUL.
    std::uint16_t crc = 0;
    for (const unsigned char byte : name) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
    }
    std::array<unsigned char, 16> bytes{
        BUS_VIRTUAL & 0xff, BUS_VIRTUAL >> 8,
        static_cast<unsigned char>(crc), static_cast<unsigned char>(crc >> 8)};
    std::copy_n(name.begin(), std::min(name.size(), bytes.size() - 5), bytes.begin() + 4);
    std::string guid;
    for (auto byte : bytes) {
        constexpr std::string_view hex = "0123456789abcdef";
        guid += hex[byte >> 4];
        guid += hex[byte & 15];
    }
    return guid;
}

std::string sdlGamepadMapping(unsigned slot, bool analog)
{
    std::string mapping = sdlGamepadGuid(slot) + "," + gamepadName(slot) + ",";
    const auto append = [&](std::string_view label, char type, auto index) {
        mapping += label;
        mapping += ':';
        mapping += type;
        mapping += std::to_string(index);
        mapping += ',';
    };
    for (const auto& binding : controllerBindings) {
        if (binding.sdl.empty()) continue;
        const auto index = std::count_if(controllerBindings.begin(), controllerBindings.end(),
            [&](const ControllerBinding& other) { return other.key < binding.key; });
        append(binding.sdl, 'b', index);
    }
    std::vector<ControllerAxis> axes{stickAxes.begin(), stickAxes.begin() + (analog ? 4 : 2)};
    axes.insert(axes.end(), triggerAxes.begin(), triggerAxes.end());
    std::ranges::sort(axes, {}, &ControllerAxis::code);
    for (std::size_t index = 0; index < axes.size(); ++index) append(axes[index].sdl, 'a', index);
    // SDL hat masks follow up, right, down, left clockwise from bit 0.
    mapping += "dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,platform:Linux,";
    return mapping;
}

GamepadState gamepadState(const ControllerPacket& p, unsigned slot)
{
    GamepadState s{p.buttons.at(slot), p.axes.at(slot), p.triggers.at(slot)};
    if (!p.analog) s.axes = {dpadX(s.buttons), dpadY(s.buttons), 0, 0};
    return s;
}
std::vector<input_event> gamepadEvents(const GamepadState& old, const GamepadState& s, bool analog)
{
    std::vector<input_event> out;
    for (const auto& binding : controllerBindings)
        if ((old.buttons ^ s.buttons) & binding.mask)
            out.push_back(event(EV_KEY, binding.key, !!(s.buttons & binding.mask)));
    if (dpadX(old.buttons) != dpadX(s.buttons)) out.push_back(event(EV_ABS, DPadX, dpadX(s.buttons)));
    if (dpadY(old.buttons) != dpadY(s.buttons)) out.push_back(event(EV_ABS, DPadY, dpadY(s.buttons)));
    for (unsigned a = 0; a < (analog ? 4u : 2u); ++a)
        if (old.axes[a] != s.axes[a]) out.push_back(event(EV_ABS, stickAxes[a].code, s.axes[a]));
    for (unsigned a = 0; a < triggerAxes.size(); ++a)
        if (old.triggers[a] != s.triggers[a])
            out.push_back(event(EV_ABS, triggerAxes[a].code, s.triggers[a]));
    if (!out.empty()) out.push_back(event(EV_SYN, SYN_REPORT, 0));
    return out;
}
VirtualGamepad::~VirtualGamepad() { close(); }
bool VirtualGamepad::create(unsigned slot, bool analog, const std::string& endpoint, std::string& error)
{
    close();
    analog_ = analog;
    fd_ = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    auto fail = [&] {
        const int e = errno;
        close();
        error = "Virtual gamepad unavailable: /dev/uinput: " + std::string(std::strerror(e)) +
            "; load uinput and install packaging/70-mistercast-input.rules (do not run the app as root)";
        return false;
    };
    if (fd_ < 0) return fail();
    if (::ioctl(fd_, UI_SET_EVBIT, EV_SYN) < 0 || ::ioctl(fd_, UI_SET_EVBIT, EV_KEY) < 0 || ::ioctl(fd_, UI_SET_EVBIT, EV_ABS) < 0) return fail();
    for (const auto& binding : controllerBindings)
        if (::ioctl(fd_, UI_SET_KEYBIT, binding.key) < 0) return fail();
    auto enableAxis = [&](int code, int min, int max) {
        uinput_abs_setup a{};
        a.code = code; a.absinfo.minimum = min; a.absinfo.maximum = max;
        // MiSTer already applies the configured stick dead zone. No rescaling,
        // extra filtering, or invented 16-bit precision on the Linux side.
        return ::ioctl(fd_, UI_SET_ABSBIT, code) == 0 && ::ioctl(fd_, UI_ABS_SETUP, &a) == 0;
    };
    if (!enableAxis(DPadX, -1, 1) || !enableAxis(DPadY, -1, 1)) return fail();
    for (unsigned a = 0; a < (analog ? 4u : 2u); ++a)
        if (!enableAxis(stickAxes[a].code, analog ? -128 : -1, analog ? 127 : 1)) return fail();
    for (const auto& axis : triggerAxes)
        if (!enableAxis(axis.code, 0, 255)) return fail();
    const auto phys = "mistercast/" + endpoint + "/slot" + std::to_string(slot + 1);
    if (::ioctl(fd_, UI_SET_PHYS, phys.c_str()) < 0) return fail();
    uinput_setup setup{};
    setup.id.bustype = BUS_VIRTUAL; // No borrowed USB VID/PID.
    setup.id.version = 1;
    std::snprintf(setup.name, sizeof(setup.name), "%s", gamepadName(slot).c_str());
    if (::ioctl(fd_, UI_DEV_SETUP, &setup) < 0 || ::ioctl(fd_, UI_DEV_CREATE) < 0) return fail();
    std::array<char, 128> name{};
    if (::ioctl(fd_, UI_GET_SYSNAME(name.size()), name.data()) == 0) sysname_ = name.data();
    return true;
}
bool VirtualGamepad::update(const GamepadState& s, std::string& error)
{
    if (fd_ < 0) { error = "Valid input but no virtual gamepad exists"; return false; }
    const auto events = gamepadEvents(state_, s, analog_);
    if (events.empty()) return true;
    const auto size = events.size() * sizeof(input_event);
    ssize_t n;
    do { n = ::write(fd_, events.data(), size); } while (n < 0 && errno == EINTR);
    if (n != static_cast<ssize_t>(size)) {
        error = "Virtual gamepad event write failed: " + std::string(n < 0 ? std::strerror(errno) : "short write");
        close(); // Destroy on delivery failure; never leave a stale pressed device.
        return false;
    }
    state_ = s;
    return true;
}
void VirtualGamepad::close()
{
    if (fd_ >= 0) {
        const auto release = gamepadEvents(state_, {}, analog_);
        if (!release.empty()) ::write(fd_, release.data(), release.size() * sizeof(input_event));
        ::ioctl(fd_, UI_DEV_DESTROY);
        ::close(fd_);
    }
    fd_ = -1; state_ = {}; sysname_.clear();
}
bool GamepadInput::update(const ControllerPacket& p, Clock::time_point now)
{
    expire(now);
    if (live_ && !newerInputSnapshot(p.frame, p.order, last_.frame, last_.order)) return false;
    last_ = p; received_ = now; live_ = true; return true;
}
bool GamepadInput::expire(Clock::time_point now)
{
    if (!live_ || now - received_ < timeout_) return false;
    live_ = false; last_ = {}; return true;
}
std::chrono::milliseconds controllerTimeout(double hz)
{
    if (!std::isfinite(hz) || hz <= 0) hz = 1;
    return std::chrono::milliseconds(static_cast<long long>(std::ceil(std::max(60.0, 2700.0 / hz + 15.0) * 1000)));
}
} // namespace mistercast
