#include "input/ControllerInput.h"

namespace mistercast {
std::optional<ControllerPacket> decodeControllerPacket(std::span<const std::uint8_t> b,
                                                       bool triggerExtension)
{
    const bool extended = triggerExtension && b.size() == 21;
    if (b.size() != 9 && b.size() != 17 && !extended) return std::nullopt;
    // Do not cast packet storage to native integers: alignment and host endianness vary.
    ControllerPacket p;
    p.frame = inputFrame(b);
    p.order = b[4];
    for (unsigned i = 0; i < 2; ++i)
        p.buttons[i] = std::uint16_t(b[5 + 2 * i]) | (std::uint16_t(b[6 + 2 * i]) << 8);
    p.analog = b.size() >= 17;
    if (p.analog)
        for (unsigned c = 0; c < p.buttons.size(); ++c)
            for (unsigned a = 0; a < stickAxes.size(); ++a) {
                const int raw = b[9 + c * stickAxes.size() + a];
                p.axes[c][a] = raw < 128 ? raw : raw - 256;
            }
    for (unsigned c = 0; c < p.buttons.size(); ++c) {
        for (unsigned trigger = 0; trigger < triggerAxes.size(); ++trigger)
            p.triggers[c][trigger] = extended ? b[17 + c * triggerAxes.size() + trigger]
                : (p.buttons[c] & triggerButtons[trigger] ? 255 : 0);
    }
    return p;
}
std::string_view mpvCommand(PlaybackAction action)
{
    switch (action) {
    case PlaybackAction::Pause: return R"(["cycle","pause"])";
    case PlaybackAction::SeekBack: return R"(["seek",-5,"relative"])";
    case PlaybackAction::SeekForward: return R"(["seek",5,"relative"])";
    case PlaybackAction::VolumeUp: return R"(["add","volume",2])";
    case PlaybackAction::VolumeDown: return R"(["add","volume",-2])";
    case PlaybackAction::Previous: return R"(["playlist-prev","weak"])";
    case PlaybackAction::Next: return R"(["playlist-next","weak"])";
    }
    return {};
}
void ControllerInput::reset() { *this = ControllerInput{timeout_}; }
void ControllerInput::expire(Clock::time_point now)
{
    if (haveSequence_ && now - lastReceived_ >= timeout_) {
        released_ = held_;
        held_ = pressed_ = suppressed_ = {};
        nextRepeat_ = {};
        haveSequence_ = false;
        recovering_ = true;
    }
}
bool ControllerInput::update(const ControllerPacket& p, Clock::time_point now,
                             std::vector<PlaybackAction>& actions)
{
    expire(now);
    if (haveSequence_ && !newerInputSnapshot(p.frame, p.order, last_.frame, last_.order))
        return false;
    const auto oldEffective = (held_[0] & ~suppressed_[0]) | (held_[1] & ~suppressed_[1]);
    for (unsigned c = 0; c < p.buttons.size(); ++c) {
        pressed_[c] = p.buttons[c] & ~held_[c];
        released_[c] = held_[c] & ~p.buttons[c];
        held_[c] = p.buttons[c];
        suppressed_[c] = recovering_ ? p.buttons[c] : suppressed_[c] & p.buttons[c];
    }
    const auto effective = (held_[0] & ~suppressed_[0]) | (held_[1] & ~suppressed_[1]);
    for (std::size_t i = 0; i < playbackBindings.size(); ++i) {
        const auto& b = playbackBindings[i];
        if ((effective & b.mask) && !(oldEffective & b.mask)) {
            actions.push_back(b.action);
            nextRepeat_[i] = now + RepeatDelay;
        }
        if (!(effective & b.mask)) nextRepeat_[i] = {};
    }
    last_ = p;
    lastReceived_ = now;
    haveSequence_ = true;
    recovering_ = false;
    return true;
}
std::vector<PlaybackAction> ControllerInput::tick(Clock::time_point now)
{
    expire(now);
    std::vector<PlaybackAction> actions;
    const auto effective = (held_[0] & ~suppressed_[0]) | (held_[1] & ~suppressed_[1]);
    for (std::size_t i = 0; i < playbackBindings.size(); ++i) {
        const auto& b = playbackBindings[i];
        if (b.repeat && (effective & b.mask) && now >= nextRepeat_[i]) {
            actions.push_back(b.action);
            nextRepeat_[i] = now + RepeatInterval; // Never catch up with a burst.
        }
    }
    return actions;
}
} // namespace mistercast
