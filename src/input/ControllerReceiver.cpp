#include "input/ControllerReceiver.h"
#include "input/ControllerInput.h"
#include "input/MpvIpc.h"
#include "input/Ps2Input.h"
#include "input/VirtualGamepad.h"
#include "net/UdpSocket.h"
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace mistercast {
namespace {
struct Socket {
    int fd{-1};
    ~Socket() { if (fd >= 0) ::close(fd); }
};
using Clock = ControllerInput::Clock;
}
ControllerReceiver::~ControllerReceiver() { stop(); }
void ControllerReceiver::stop()
{
    active_ = false;
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
}
bool ControllerReceiver::start(const std::string& host, const std::string& path,
                               Warning report, std::string& error, std::uint16_t port,
                               bool systemGamepads, double blitsPerSecond, const UdpRoute* mediaRoute,
                               DesktopForwarding desktop)
{
    stop();
    error.clear();
    setDesktopForwarding(desktop);
    setSystemGamepads(systemGamepads);
    const bool extendedRegistration = systemGamepads || desktop.enabled();
    const bool mpv = !systemGamepads && !path.empty() && path.front() == '/' && path.size() < 108;
    if (!mpv && !systemGamepads && (!desktop.enabled() || !path.empty())) {
        const auto message = "mpv IPC requires an absolute socket path shorter than 108 bytes";
        if (!desktop.enabled()) {
            error = message;
            return false;
        }
        if (report) report(message);
    }
    UdpRoute route;
    // Keep the receiver unconnected so wrong-source packets can be counted.
    // The connected probe checks the route without sending a packet.
    {
        Socket probe{openRoutedUdp(host, port, {}, route, error, mediaRoute)};
        if (probe.fd < 0) return false;
    }
    const auto& peer = route.peer;
    // Keep the lock file in place so concurrent receivers use the same inode.
    const auto lockName = "/tmp/mistercast-input-" + std::to_string(peer.sin_addr.s_addr) + "-" + std::to_string(port) + ".lock";
    Socket ownership{::open(lockName.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)};
    struct stat lockStat{};
    if (ownership.fd < 0 || ::fstat(ownership.fd, &lockStat) < 0) {
        error = "Cannot open controller ownership file: " + std::string(std::strerror(errno));
        return false;
    }
    if (!S_ISREG(lockStat.st_mode) || lockStat.st_uid != ::geteuid() || lockStat.st_nlink != 1) {
        error = "Unsafe controller ownership file: " + lockName;
        return false;
    }
    if (::flock(ownership.fd, LOCK_EX | LOCK_NB) < 0) {
        error = "Controller endpoint already owned by another receiver, or lock failed: " + std::string(std::strerror(errno));
        return false;
    }
    Socket udp{openBoundUdp(route, error)};
    if (udp.fd < 0) return false;
    // Register once before CMD_INIT. Legacy servers consume just the first
    // byte of this datagram. Standalone mpv keeps the one-byte request.
    constexpr std::array<std::uint8_t, 1> legacyRegistration{0};
    const std::span<const std::uint8_t> registration = extendedRegistration
        ? std::span<const std::uint8_t>(TriggerRegistration)
        : std::span<const std::uint8_t>(legacyRegistration);
    const auto sent = ::sendto(udp.fd, registration.data(), registration.size(), MSG_NOSIGNAL,
        reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
    if (sent != static_cast<ssize_t>(registration.size())) {
        error = udpSocketError("UDP controller registration failed", route.adapter, sent < 0 ? errno : EIO);
        return false;
    }
    const auto endpoint = udpEndpoint(route.local) + " -> " + udpEndpoint(peer) +
        (route.adapter.empty() ? "" : " via " + route.adapter);
    if (report) {
        report("Controller UDP " + endpoint + ". Registration sent, awaiting a valid snapshot.");
    }
    const auto gamepadEndpoint = udpEndpoint(peer);
    try {
        thread_ = std::jthread([this, fd = udp.fd, owner = ownership.fd, path, endpoint,
                               gamepadEndpoint, extendedRegistration, mpv, blitsPerSecond, peer,
                               report = std::move(report)](std::stop_token stop) {
            Socket socket{fd};
            Socket ownerSocket{owner};
            const auto timeout = controllerTimeout(blitsPerSecond);
            ControllerInput input(timeout);
            GamepadInput gamepadInput(timeout);
            const auto desktopTimeout = correctedPs2Timeout(blitsPerSecond);
            Ps2Input ps2Input(timeout, desktopTimeout);
            VirtualDesktopInput keyboard(VirtualDesktopInput::Kind::Keyboard);
            VirtualDesktopInput mouse(VirtualDesktopInput::Kind::Mouse);
            Ps2Packet desktopState;
            auto keyboardRetry = Clock::time_point{}, mouseRetry = Clock::time_point{};
            bool legacyMouseReported = false;
            std::array<VirtualGamepad, 2> pads;
            std::array<Clock::time_point, 2> deviceRetry{};
            MpvIpc ipc;
            bool opened = false, ready = false;
            auto retry = Clock::time_point{};
            auto lastValid = Clock::now();
            auto nextSummary = lastValid + std::chrono::seconds(5);
            auto nextError = Clock::time_point{};
            std::uint64_t raw = 0, valid = 0, stale = 0, malformed = 0, unexpected = 0, ps2Valid = 0, ps2Stale = 0, transitions = 0, commands = 0;
            auto notify = [&](const std::string& text) { if (report) report(text + " (Controller UDP " + endpoint + ")"); };
            auto ipcFailure = [&](const std::string& text, Clock::time_point now) {
                ipc.close(); opened = ready = false; input.suppressHeld();
                retry = now + std::chrono::seconds(1);
                if (now >= nextError) { notify(text); nextError = now + std::chrono::seconds(5); }
            };
            notify("Input watchdog_ms=" + std::to_string(timeout.count()) +
                " corrected_ps2_watchdog_ms=" + std::to_string(desktopTimeout.count()));
            const auto syncDesktop = [&](Clock::time_point now) {
                if (!active_) return;
                const auto mode = desktopMode_.load();
                const auto sync = [&](VirtualDesktopInput& device, bool enabled, auto& retryAt, auto update) {
                    if (!enabled) {
                        if (device.exists()) {
                            device.close();
                            notify(std::string(device.name()) + " closed");
                        }
                        retryAt = {};
                        return;
                    }
                    if (now < retryAt) return;
                    std::string error;
                    if (!device.exists()) {
                        if (!device.create(error)) {
                            notify(error + ". Retrying in 5 seconds");
                            retryAt = now + std::chrono::seconds(5);
                            return;
                        }
                        notify(std::string(device.name()) + " ready (sysfs " + device.sysname() + ")");
                    }
                    if (!update(error)) {
                        notify(error);
                        retryAt = now + std::chrono::seconds(5);
                    }
                };
                sync(keyboard, (mode & 1) && ps2Input.live(), keyboardRetry,
                    [&](std::string& error) { return keyboard.update(desktopState.keys, error); });
                sync(mouse, (mode & 2) && desktopState.mouse.has_value(), mouseRetry,
                    [&](std::string& error) {
                        return mouse.update(*desktopState.mouse, mousePercent_.load(), error);
                    });
            };
            auto resetPads = [&](const std::string& reason) {
                for (auto& pad : pads) pad.close();
                notify("Virtual gamepad slots 0/1 reset: " + reason);
            };
            auto syncPads = [&](Clock::time_point now) {
                if (!active_ || !gamepadInput.live()) return;
                const auto selected = !mpv && systemGamepads_.load() ? gamepadSlots_.load() : 0u;
                const auto& packet = gamepadInput.packet();
                for (unsigned slot = 0; slot < pads.size(); ++slot) {
                    auto& pad = pads[slot];
                    if ((selected & (1u << slot)) == 0) {
                        if (pad.exists()) {
                            pad.close();
                            notify("Closed " + gamepadName(slot));
                        }
                        deviceRetry[slot] = {};
                        continue;
                    }
                    if (pad.exists() && pad.analog() != packet.analog) pad.close();
                    if (!pad.exists()) {
                        if (now < deviceRetry[slot]) continue;
                        std::string error;
                        if (!pad.create(slot, packet.analog, gamepadEndpoint, error)) {
                            notify(error + "; valid input present; retry in 5 seconds");
                            deviceRetry[slot] = now + std::chrono::seconds(5);
                            continue;
                        }
                        notify("Created " + gamepadName(slot) +
                            " slot=" + std::to_string(slot) + " sysfs=/sys/devices/virtual/input/" + pad.sysname() +
                            (packet.analog ? " analog 8-bit" : " digital"));
                    }
                    std::string error;
                    if (!pad.update(gamepadState(packet, slot), error)) {
                        notify(error); deviceRetry[slot] = now + std::chrono::seconds(5);
                    }
                }
            };
            while (!stop.stop_requested()) {
                const auto now = Clock::now();
                std::string message;
                if (!mpv && gamepadInput.expire(now))
                    resetPads("input watchdog expired; stream restart may be needed to register again");
                if (ps2Input.expire(now)) {
                    desktopState = {};
                    notify("Keyboard/mouse watchdog expired");
                    syncDesktop(now);
                }
                if (mpv && !opened && now >= retry) {
                    opened = ipc.connect(path, now, message);
                    if (!opened) ipcFailure("mpv IPC disconnected: " + message, now);
                }
                if (opened && !ipc.service(now, message)) ipcFailure("mpv IPC disconnected: " + message, now);
                if (ipc.ready() && !ready) input.suppressHeld();
                ready = ipc.ready();
                auto dispatch = [&](const std::vector<PlaybackAction>& actions) {
                    if (!active_ || !ready) { input.suppressHeld(); return; }
                    for (auto action : actions) {
                        if (stop.stop_requested() || !active_) return;
                        if (!ipc.send(action, now, message)) { ipcFailure("mpv command delivery failed: " + message, now); return; }
                        ++commands;
                    }
                };
                for (unsigned drain = 0; drain < 64 && !stop.stop_requested(); ++drain) {
                    std::array<std::uint8_t, 42> bytes{};
                    sockaddr_in sender{};
                    socklen_t senderLength = sizeof(sender);
                    const auto n = ::recvfrom(socket.fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC,
                        reinterpret_cast<sockaddr*>(&sender), &senderLength);
                    if (n < 0) {
                        const int e = errno;
                        if (e == EAGAIN || e == EWOULDBLOCK || e == EINTR) break;
                        if (now >= nextError) { notify("UDP socket receive failed: " + std::string(std::strerror(e))); nextError = now + std::chrono::seconds(5); }
                        if (e == EBADF || e == ENOTSOCK) return;
                        break;
                    }
                    ++raw;
                    if (sender.sin_addr.s_addr != peer.sin_addr.s_addr || sender.sin_port != peer.sin_port) {
                        if (++unexpected == 1) notify("Rejected traffic from unexpected endpoint " +
                            udpEndpoint(sender));
                        continue;
                    }
                    if (n == 37 || n == 41) {
                        const auto received = Clock::now();
                        const auto packet = decodePs2Packet(std::span(bytes).first(static_cast<std::size_t>(n)));
                        if (!ps2Input.accept(*packet, received)) { ++ps2Stale; continue; }
                        if (++ps2Valid == 1) notify("Valid keyboard snapshot received");
                        desktopState = *packet;
                        if (desktopState.mouse && (desktopMode_.load() & 2) &&
                            !desktopState.mouse->oneShot && !legacyMouseReported) {
                            legacyMouseReported = true;
                            notify("Legacy Groovy mouse packet: forwarding buttons only. Update Groovy for movement and wheel.");
                        }
                        syncDesktop(received);
                        // Relative movement is never held for activation, device retry or a keepalive.
                        if (desktopState.mouse) {
                            desktopState.mouse->x = desktopState.mouse->y = desktopState.mouse->wheel = 0;
                        }
                        continue;
                    }
                    const auto packet = n <= static_cast<ssize_t>(bytes.size())
                        ? decodeControllerPacket(std::span(bytes).first(static_cast<std::size_t>(n)), extendedRegistration)
                        : std::nullopt;
                    if (!packet) {
                        if (++malformed == 1) notify("Malformed controller datagram: length=" + std::to_string(n));
                        continue;
                    }
                    const auto received = Clock::now();
                    const auto oldPacket = gamepadInput.packet();
                    std::vector<PlaybackAction> actions;
                    if (mpv ? !input.update(*packet, received, actions) : !gamepadInput.update(*packet, received)) { ++stale; continue; }
                    ++valid;
                    lastValid = received;
                    if (valid == 1) notify("Valid controller snapshot received");
                    if (!mpv && (oldPacket.buttons != packet->buttons ||
                        oldPacket.axes != packet->axes || oldPacket.triggers != packet->triggers)) ++transitions;
                    if (mpv && (input.pressed()[0] || input.pressed()[1] || input.released()[0] || input.released()[1])) ++transitions;
                    if (mpv) dispatch(actions);
                    else syncPads(received);
                }
                if (mpv) dispatch(input.tick(now));
                else syncPads(now);
                syncDesktop(Clock::now());
                if (now >= nextSummary) {
                    notify(std::string(raw == 0 ? "No input datagrams received" : "Input reception summary") +
                        ": datagrams=" + std::to_string(raw) + " valid=" + std::to_string(valid) +
                        " stale=" + std::to_string(stale) + " malformed=" + std::to_string(malformed) +
                        " unexpected=" + std::to_string(unexpected) + " ps2=" + std::to_string(ps2Valid) + " ps2_stale=" + std::to_string(ps2Stale) + " transitions=" + std::to_string(transitions) +
                        " commands=" + std::to_string(commands) + " last_valid_age_ms=" +
                        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-lastValid).count()) +
                        (valid == 0 && ps2Valid == 0 ? "; registration receipt unconfirmed; check network filtering or restart stream to initialize registration" : ""));
                    nextSummary = now + std::chrono::seconds(15);
                }
                pollfd event{socket.fd, POLLIN, 0};
                const int polled = ::poll(&event, 1, 10);
                if (event.revents & POLLNVAL) {
                    notify("Controller UDP socket is invalid");
                    return;
                }
                if (polled < 0 && errno != EINTR && now >= nextError) {
                    notify("UDP socket poll failed: " + std::string(std::strerror(errno)));
                    nextError = now + std::chrono::seconds(5);
                }
            }
            if (pads[0].exists() || pads[1].exists()) resetPads("receiver shutdown");
        });
        udp.fd = -1;
        ownership.fd = -1;
    } catch (const std::exception& exception) {
        error = "Cannot start controller worker: " + std::string(exception.what());
        return false;
    }
    return true;
}
} // namespace mistercast
