#include "input/Ps2Input.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>

namespace mistercast {
namespace {
struct KeyBinding { std::uint8_t scancode; unsigned short key; };
// SDL (USB usage page 0x07) to evdev. Scancode 255 is reserved for Groovy's
// one-shot mouse marker. SDL media scancodes above 255 cannot fit on this wire.
constexpr KeyBinding keyboardBindings[] = {
    {4, KEY_A}, {5, KEY_B}, {6, KEY_C},
    {7, KEY_D}, {8, KEY_E}, {9, KEY_F},
    {10, KEY_G}, {11, KEY_H}, {12, KEY_I},
    {13, KEY_J}, {14, KEY_K}, {15, KEY_L},
    {16, KEY_M}, {17, KEY_N}, {18, KEY_O},
    {19, KEY_P}, {20, KEY_Q}, {21, KEY_R},
    {22, KEY_S}, {23, KEY_T}, {24, KEY_U},
    {25, KEY_V}, {26, KEY_W}, {27, KEY_X},
    {28, KEY_Y}, {29, KEY_Z}, {30, KEY_1},
    {31, KEY_2}, {32, KEY_3}, {33, KEY_4},
    {34, KEY_5}, {35, KEY_6}, {36, KEY_7},
    {37, KEY_8}, {38, KEY_9}, {39, KEY_0},
    {40, KEY_ENTER}, {41, KEY_ESC}, {42, KEY_BACKSPACE},
    {43, KEY_TAB}, {44, KEY_SPACE}, {45, KEY_MINUS},
    {46, KEY_EQUAL}, {47, KEY_LEFTBRACE}, {48, KEY_RIGHTBRACE},
    {49, KEY_BACKSLASH}, {51, KEY_SEMICOLON}, {52, KEY_APOSTROPHE},
    {53, KEY_GRAVE}, {54, KEY_COMMA}, {55, KEY_DOT},
    {56, KEY_SLASH}, {57, KEY_CAPSLOCK}, {58, KEY_F1},
    {59, KEY_F2}, {60, KEY_F3}, {61, KEY_F4},
    {62, KEY_F5}, {63, KEY_F6}, {64, KEY_F7},
    {65, KEY_F8}, {66, KEY_F9}, {67, KEY_F10},
    {68, KEY_F11}, {69, KEY_F12}, {70, KEY_SYSRQ},
    {71, KEY_SCROLLLOCK}, {72, KEY_PAUSE}, {73, KEY_INSERT},
    {74, KEY_HOME}, {75, KEY_PAGEUP}, {76, KEY_DELETE},
    {77, KEY_END}, {78, KEY_PAGEDOWN}, {79, KEY_RIGHT},
    {80, KEY_LEFT}, {81, KEY_DOWN}, {82, KEY_UP},
    {83, KEY_NUMLOCK}, {84, KEY_KPSLASH}, {85, KEY_KPASTERISK},
    {86, KEY_KPMINUS}, {87, KEY_KPPLUS}, {88, KEY_KPENTER},
    {89, KEY_KP1}, {90, KEY_KP2}, {91, KEY_KP3},
    {92, KEY_KP4}, {93, KEY_KP5}, {94, KEY_KP6},
    {95, KEY_KP7}, {96, KEY_KP8}, {97, KEY_KP9},
    {98, KEY_KP0}, {99, KEY_KPDOT}, {100, KEY_102ND},
    {101, KEY_COMPOSE}, {102, KEY_POWER}, {103, KEY_KPEQUAL},
    {104, KEY_F13}, {105, KEY_F14}, {106, KEY_F15},
    {107, KEY_F16}, {108, KEY_F17}, {109, KEY_F18},
    {110, KEY_F19}, {111, KEY_F20}, {112, KEY_F21},
    {113, KEY_F22}, {114, KEY_F23}, {115, KEY_F24},
    {117, KEY_HELP}, {118, KEY_MENU}, {120, KEY_STOP},
    {121, KEY_AGAIN}, {122, KEY_UNDO}, {123, KEY_CUT},
    {124, KEY_COPY}, {125, KEY_PASTE}, {126, KEY_FIND},
    {127, KEY_MUTE}, {128, KEY_VOLUMEUP}, {129, KEY_VOLUMEDOWN},
    {133, KEY_KPCOMMA}, {135, KEY_RO}, {136, KEY_KATAKANAHIRAGANA},
    {137, KEY_YEN}, {138, KEY_HENKAN}, {139, KEY_MUHENKAN},
    {140, KEY_KPJPCOMMA}, {144, KEY_HANGEUL}, {145, KEY_HANJA},
    {146, KEY_KATAKANA}, {147, KEY_HIRAGANA}, {182, KEY_KPLEFTPAREN},
    {183, KEY_KPRIGHTPAREN}, {224, KEY_LEFTCTRL}, {225, KEY_LEFTSHIFT},
    {226, KEY_LEFTALT}, {227, KEY_LEFTMETA}, {228, KEY_RIGHTCTRL},
    {229, KEY_RIGHTSHIFT}, {230, KEY_RIGHTALT}, {231, KEY_RIGHTMETA},
};
constexpr std::array mouseButtons{BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};

input_event event(unsigned short type, unsigned short code, int value)
{
    input_event e{};
    e.type = type;
    e.code = code;
    e.value = value;
    return e;
}

bool writeFrame(int fd, std::span<const input_event> events)
{
    if (events.empty()) return true;
    ssize_t count;
    do { count = ::write(fd, events.data(), events.size_bytes()); } while (count < 0 && errno == EINTR);
    if (count == static_cast<ssize_t>(events.size_bytes())) return true;
    if (count >= 0) errno = EIO;
    return false;
}
}

std::optional<Ps2Packet> decodePs2Packet(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() != 37 && bytes.size() != 41) return std::nullopt;
    Ps2Packet packet;
    packet.frame = inputFrame(bytes);
    packet.order = bytes[4];
    std::copy_n(bytes.begin() + 5, packet.keys.size(), packet.keys.begin());
    packet.corrected = (packet.keys.back() & 0x80) != 0;
    if (bytes.size() == 41) {
        const auto status = bytes[37];
        // The MiSTer sender clamps each overflow to +/-255 and still supplies
        // the sign separately. Positive PS/2 Y points up, evdev Y points down.
        packet.mouse = MouseSnapshot{
            .buttons = static_cast<std::uint8_t>(status & 7),
            .x = bytes[38] - ((status & 0x10) ? 256 : 0),
            .y = ((status & 0x20) ? 256 : 0) - bytes[39],
            .wheel = bytes[40] - ((bytes[40] & 0x80) ? 256 : 0),
            .oneShot = packet.corrected,
        };
    }
    packet.keys.back() &= 0x7f;
    return packet;
}

std::vector<input_event> keyboardEvents(const KeyboardBitmap& before, const KeyboardBitmap& after)
{
    std::vector<input_event> events;
    if (before == after) return events;
    for (const auto& binding : keyboardBindings) {
        const auto byte = binding.scancode / 8;
        const unsigned mask = 1u << (binding.scancode % 8);
        if ((before[byte] ^ after[byte]) & mask)
            events.push_back(event(EV_KEY, binding.key, !!(after[byte] & mask)));
    }
    if (!events.empty()) events.push_back(event(EV_SYN, SYN_REPORT, 0));
    return events;
}

std::vector<input_event> mouseEvents(std::uint8_t before, const MouseSnapshot& after)
{
    std::vector<input_event> events;
    for (unsigned i = 0; i < mouseButtons.size(); ++i) {
        const auto mask = 1u << i;
        if ((before ^ after.buttons) & mask)
            events.push_back(event(EV_KEY, mouseButtons[i], !!(after.buttons & mask)));
    }
    if (after.oneShot) {
        if (after.x) events.push_back(event(EV_REL, REL_X, after.x));
        if (after.y) events.push_back(event(EV_REL, REL_Y, after.y));
        if (after.wheel) events.push_back(event(EV_REL, REL_WHEEL, after.wheel));
    }
    if (!events.empty()) events.push_back(event(EV_SYN, SYN_REPORT, 0));
    return events;
}

bool Ps2Input::accept(const Ps2Packet& packet, Clock::time_point now)
{
    expire(now);
    if (live_) {
        const bool sameFrame = packet.frame == frame_;
        // Old firmware compares order numerically. New firmware increments
        // on every PS/2 send and can wrap if a DDR frame spans 256 events.
        const auto orderDelta = std::uint8_t(packet.order - order_);
        const bool newer = sameFrame && packet.corrected && corrected_
            ? (orderDelta != 0 && orderDelta < 128)
            : newerInputSnapshot(packet.frame, packet.order, frame_, order_);
        if (!newer) return false;
    }
    corrected_ = packet.corrected;
    received_ = now;
    frame_ = packet.frame;
    order_ = packet.order;
    live_ = true;
    return true;
}

bool Ps2Input::expire(Clock::time_point now)
{
    const auto timeout = corrected_ ? correctedTimeout_ : legacyTimeout_;
    if (!live_ || now - received_ < timeout) return false;
    live_ = false;
    return true;
}

std::chrono::milliseconds correctedPs2Timeout(double blitsPerSecond)
{
    if (!std::isfinite(blitsPerSecond) || blitsPerSecond <= 0) blitsPerSecond = 1;
    // The opted-in sender sends a snapshot after 120 idle blits. Allow two
    // periods, so a single dropped keepalive never releases a held input.
    return std::chrono::milliseconds(
        static_cast<long long>(std::ceil((240.0 / blitsPerSecond + 1.0) * 1000)));
}

const char* VirtualDesktopInput::name() const
{
    return kind_ == Kind::Keyboard ? "MiSTerCast Keyboard" : "MiSTerCast Mouse";
}
VirtualDesktopInput::~VirtualDesktopInput() { close(); }

bool VirtualDesktopInput::create(std::string& error)
{
    close();
    fd_ = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    const auto fail = [&] {
        const int cause = errno;
        if (fd_ >= 0) ::close(std::exchange(fd_, -1));
        error = std::string(name()) + " unavailable: /dev/uinput: " + std::strerror(cause);
        return false;
    };
    if (fd_ < 0 || ::ioctl(fd_, UI_SET_EVBIT, EV_KEY) < 0) return fail();
    if (kind_ == Kind::Keyboard) {
        if (::ioctl(fd_, UI_SET_EVBIT, EV_REP) < 0) return fail();
        for (const auto& binding : keyboardBindings)
            if (::ioctl(fd_, UI_SET_KEYBIT, int(binding.key)) < 0) return fail();
    } else {
        if (::ioctl(fd_, UI_SET_EVBIT, EV_REL) < 0) return fail();
        for (int code : {REL_X, REL_Y, REL_WHEEL})
            if (::ioctl(fd_, UI_SET_RELBIT, code) < 0) return fail();
        for (int key : mouseButtons)
            if (::ioctl(fd_, UI_SET_KEYBIT, key) < 0) return fail();
    }
    if (::ioctl(fd_, UI_SET_PHYS, kind_ == Kind::Keyboard ? "mistercast/keyboard" : "mistercast/mouse") < 0)
        return fail();
    uinput_setup setup{};
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.version = 1;
    std::snprintf(setup.name, sizeof(setup.name), "%s", name());
    if (::ioctl(fd_, UI_DEV_SETUP, &setup) < 0 || ::ioctl(fd_, UI_DEV_CREATE) < 0) return fail();
    std::array<char, 128> nameBuffer{};
    if (::ioctl(fd_, UI_GET_SYSNAME(nameBuffer.size()), nameBuffer.data()) == 0)
        sysname_ = nameBuffer.data();
    return true;
}

bool VirtualDesktopInput::writeEvents(std::span<const input_event> events, std::string& error)
{
    if (writeFrame(fd_, events)) return true;
    error = std::string(name()) + " event write failed: " + std::strerror(errno);
    // A short write can leave a press outside the last committed state.
    // Destroy the device so the kernel and consumers drop all its state.
    close();
    return false;
}

bool VirtualDesktopInput::update(const KeyboardBitmap& keys, std::string& error)
{
    if (!writeEvents(keyboardEvents(keys_, keys), error)) return false;
    keys_ = keys;
    return true;
}

bool VirtualDesktopInput::update(MouseSnapshot mouse, unsigned percent, std::string& error)
{
    percent = std::clamp(percent, 25u, 400u);
    if (percent_ != percent) {
        percent_ = percent;
        xRemainder_ = yRemainder_ = 0;
    }
    if (mouse.oneShot) {
        const auto scale = [percent](int value, int& remainder) {
            const auto scaled = value * static_cast<int>(percent) + remainder;
            remainder = scaled % 100;
            return scaled / 100;
        };
        mouse.x = scale(mouse.x, xRemainder_);
        mouse.y = scale(mouse.y, yRemainder_);
    }
    if (!writeEvents(mouseEvents(buttons_, mouse), error)) return false;
    buttons_ = mouse.buttons;
    return true;
}

void VirtualDesktopInput::close()
{
    if (fd_ >= 0) {
        if (kind_ == Kind::Keyboard) writeFrame(fd_, keyboardEvents(keys_, {}));
        else writeFrame(fd_, mouseEvents(buttons_, {}));
        ::ioctl(fd_, UI_DEV_DESTROY);
        ::close(std::exchange(fd_, -1));
    }
    keys_ = {};
    buttons_ = 0;
    xRemainder_ = yRemainder_ = 0;
    sysname_.clear();
}
}
