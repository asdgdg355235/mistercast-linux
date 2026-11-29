#include "input/Ps2Input.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace mistercast;
using namespace std::chrono_literals;
namespace {

void require(bool ok, const char* description)
{
    if (!ok) throw std::runtime_error(description);
}
bool contains(const std::vector<input_event>& events, int type, int code, int value)
{
    return std::ranges::any_of(events, [=](const auto& e) {
        return e.type == type && e.code == code && e.value == value;
    });
}

void keyboard()
{
    KeyboardBitmap keys{};
    const auto set = [&](unsigned scancode) { keys[scancode / 8] |= 1u << (scancode % 8); };
    for (unsigned code : {4, 28, 29, 47, 48, 84, 115, 127, 128, 129, 224, 228, 229, 231, 255})
        set(code);
    const auto press = keyboardEvents({}, keys);
    for (int key : {KEY_A, KEY_Y, KEY_Z, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_KPSLASH,
                    KEY_F24, KEY_MUTE, KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_LEFTCTRL,
                    KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTMETA})
        require(contains(press, EV_KEY, key, 1), "keyboard combination or scancode alias");
    require(press.size() == 15 && press.back().type == EV_SYN, "one report and no marker key");
    require(keyboardEvents(keys, keys).empty(), "held bitmap should produce no repeats");
    auto changed = keys;
    changed[224 / 8] &= ~1u;
    const auto partial = keyboardEvents(keys, changed);
    require(partial.size() == 2 && contains(partial, EV_KEY, KEY_LEFTCTRL, 0) &&
        !contains(partial, EV_KEY, KEY_RIGHTCTRL, 0), "partial modifier release");
    require(keyboardEvents(keys, {}).size() == press.size(), "release all keys");
}

void mouse()
{
    std::vector<std::uint8_t> wire(41);
    wire[36] = 0x80;
    wire[37] = 0xff;
    wire[38] = 1;
    wire[39] = 1;
    wire[40] = 193;
    const auto p = decodePs2Packet(wire);
    require(p && p->corrected && p->keys.back() == 0 && p->mouse &&
        p->mouse->x == -255 && p->mouse->y == 255 && p->mouse->wheel == -63, "signed overflow and wheel");
    const auto events = mouseEvents(0, *p->mouse);
    for (int button : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE})
        require(contains(events, EV_KEY, button, 1), "mouse press");
    require(contains(events, EV_REL, REL_X, -255) && contains(events, EV_REL, REL_Y, 255) &&
        contains(events, EV_REL, REL_WHEEL, -63), "signed relative motion");
    require(mouseEvents(7, *p->mouse).size() == 4, "identical consecutive motion is independent");
    wire[36] = 0;
    const auto legacy = decodePs2Packet(wire);
    require(legacy && !legacy->corrected && mouseEvents(7, *legacy->mouse).empty(),
        "legacy keyboard and keepalive deltas are ambiguous");
    wire[36] = 0x80;
    wire[37] = 0x08;
    wire[38] = 255;
    wire[39] = 255;
    wire[40] = 63;
    const auto positive = mouseEvents(7, *decodePs2Packet(wire)->mouse);
    require(contains(positive, EV_REL, REL_X, 255) && contains(positive, EV_REL, REL_Y, -255) &&
        contains(positive, EV_REL, REL_WHEEL, 63), "unsigned magnitude and axis direction");
    for (int button : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE})
        require(contains(positive, EV_KEY, button, 0), "mouse release");
    wire.resize(37);
    require(!decodePs2Packet(wire)->mouse, "keyboard only");
    for (unsigned n = 0; n <= 45; ++n)
        require(bool(decodePs2Packet(std::vector<std::uint8_t>(n))) == (n == 37 || n == 41),
            "exact decoder lengths");
}

void sequence()
{
    const auto now = Ps2Input::Clock::now();
    require(correctedPs2Timeout(60) == 5s && correctedPs2Timeout(30) == 9s, "watchdog follows 120 blits");
    Ps2Input ps2(60s, correctedPs2Timeout(60));
    Ps2Packet p{.frame = 0xffffffffu, .order = 255, .corrected = true, .mouse = std::nullopt};
    require(ps2.accept(p, now), "first PS/2 snapshot");
    require(!ps2.accept(p, now + 1s), "duplicate");
    p.order = 0;
    require(ps2.accept(p, now + 2s), "same-frame order rollover");
    p.order = 255;
    require(!ps2.accept(p, now + 3s), "reordered pre-wrap packet");
    p.frame = 0;
    require(ps2.accept(p, now + 4s), "frame rollover");
    require(!ps2.expire(now + 8s) && ps2.expire(now + 9s), "lose two keepalives before release");
    p.corrected = false;
    require(ps2.accept(p, now + 10s), "restart sequence");
    require(!ps2.expire(now + 55s) && ps2.expire(now + 70s), "legacy idle hold and timeout");
}
}

int main()
{
    try {
        keyboard();
        mouse();
        sequence();
        std::cout << "PASS keyboard, mouse and PS/2 sequence fixtures\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
