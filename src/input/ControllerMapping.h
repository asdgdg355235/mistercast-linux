#pragma once
#include <array>
#include <cstdint>
#include <linux/input-event-codes.h>
#include <string_view>

namespace mistercast {
enum class PlaybackAction { Pause, SeekBack, SeekForward, VolumeUp, VolumeDown, Previous, Next };
namespace controller_button {
constexpr std::uint16_t DPadRight = 1 << 0, DPadLeft = 1 << 1, DPadDown = 1 << 2, DPadUp = 1 << 3;
constexpr std::uint16_t South = 1 << 4, East = 1 << 5, West = 1 << 6, North = 1 << 7;
constexpr std::uint16_t Select = 1 << 8, Start = 1 << 9;
constexpr std::uint16_t LeftShoulder = 1 << 10, RightShoulder = 1 << 11;
constexpr std::uint16_t LeftTriggerDigital = 1 << 12, RightTriggerDigital = 1 << 13;
constexpr std::uint16_t LeftStickClick = 1 << 14, RightStickClick = 1 << 15;
}

struct ControllerBinding {
    std::uint16_t mask;
    int key;
    std::string_view sdl;
};
// Wire order from GM_JOY_* and the two stick-click bits on analog-triggers.
inline constexpr std::array controllerBindings{
    ControllerBinding{controller_button::South, BTN_SOUTH, "a"},
    ControllerBinding{controller_button::East, BTN_EAST, "b"},
    ControllerBinding{controller_button::West, BTN_WEST, "x"},
    ControllerBinding{controller_button::North, BTN_NORTH, "y"},
    ControllerBinding{controller_button::Select, BTN_SELECT, "back"},
    ControllerBinding{controller_button::Start, BTN_START, "start"},
    ControllerBinding{controller_button::LeftShoulder, BTN_TL, "leftshoulder"},
    ControllerBinding{controller_button::RightShoulder, BTN_TR, "rightshoulder"},
    ControllerBinding{controller_button::LeftTriggerDigital, BTN_TL2, {}},
    ControllerBinding{controller_button::RightTriggerDigital, BTN_TR2, {}},
    ControllerBinding{controller_button::LeftStickClick, BTN_THUMBL, "leftstick"},
    ControllerBinding{controller_button::RightStickClick, BTN_THUMBR, "rightstick"},
};

struct ControllerAxis {
    int code;
    std::string_view sdl;
};
inline constexpr ControllerAxis LeftStickX{ABS_X, "leftx"}, LeftStickY{ABS_Y, "lefty"};
inline constexpr ControllerAxis RightStickX{ABS_RX, "rightx"}, RightStickY{ABS_RY, "righty"};
inline constexpr ControllerAxis LeftTrigger{ABS_Z, "lefttrigger"}, RightTrigger{ABS_RZ, "righttrigger"};
inline constexpr int DPadX = ABS_HAT0X, DPadY = ABS_HAT0Y;
inline constexpr std::array stickAxes{LeftStickX, LeftStickY, RightStickX, RightStickY};
inline constexpr std::array triggerAxes{LeftTrigger, RightTrigger};
inline constexpr std::array triggerButtons{controller_button::LeftTriggerDigital, controller_button::RightTriggerDigital};

constexpr int dpadX(std::uint16_t buttons)
{
    return !!(buttons & controller_button::DPadRight) - !!(buttons & controller_button::DPadLeft);
}
constexpr int dpadY(std::uint16_t buttons)
{
    return !!(buttons & controller_button::DPadDown) - !!(buttons & controller_button::DPadUp);
}

struct PlaybackBinding {
    std::uint16_t mask;
    PlaybackAction action;
    bool repeat;
};
inline constexpr std::array playbackBindings{
    PlaybackBinding{controller_button::South, PlaybackAction::Pause, false},
    PlaybackBinding{controller_button::DPadLeft, PlaybackAction::SeekBack, true},
    PlaybackBinding{controller_button::DPadRight, PlaybackAction::SeekForward, true},
    PlaybackBinding{controller_button::DPadUp, PlaybackAction::VolumeUp, true},
    PlaybackBinding{controller_button::DPadDown, PlaybackAction::VolumeDown, true},
    PlaybackBinding{controller_button::LeftShoulder, PlaybackAction::Previous, false},
    PlaybackBinding{controller_button::RightShoulder, PlaybackAction::Next, false},
};
}
