#include "core/AudioFrameCadence.h"
#include "core/CrtGeometry.h"
#include "core/FrameProcessor.h"
#include "core/ScalingExecutor.h"
#include "core/CrtModeline.h"
#include "input/ControllerInput.h"
#include "stream/GroovyMister.h"
#include "stream/StreamController.h"

#include <QScopeGuard>
#include <QtTest>

#include <arpa/inet.h>
#include <cstring>
#include <filesystem>
#include <net/if.h>
#include <lz4.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace mistercast;

namespace {

std::atomic_bool adapterMissing{};
std::atomic_bool rejectRegistration{};
std::atomic_int mediaBinding{};
std::atomic_int controllerBinding{};
std::atomic_int controllerBindingAtInit{};

int loopbackBinding(int fd)
{
    char name[IF_NAMESIZE]{};
    socklen_t length = sizeof(name);
    if (getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &length) < 0) return -1;
    return std::strcmp(name, "lo") == 0 ? 1 : 0;
}

auto openDescriptorCount()
{
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator{});
}

Modeline generate(const char* profile, int width, int height, double cadence, CrtScan scan)
{
    CrtRequest request;
    request.profile = *crtProfile(profile);
    request.width = width;
    request.height = height;
    request.cadenceHz = cadence;
    request.scan = scan;
    return selectCrtMode(request, kDefaultModeline, {}).mode.value();
}

class LoopbackReceiver {
public:
    explicit LoopbackReceiver(int socket) : socket_(socket) {}

    bool readable(int timeout) const
    {
        pollfd descriptor{socket_, POLLIN, 0};
        return poll(&descriptor, 1, timeout) > 0;
    }

    std::span<const std::uint8_t> receive()
    {
        if (!readable(1000)) {
            return {};
        }
        socklen_t length = sizeof(peer_);
        const auto bytes = recvfrom(socket_, packet_.data(), packet_.size(), 0,
            reinterpret_cast<sockaddr*>(&peer_), &length);
        return bytes > 0 ? std::span(packet_).first(bytes) : std::span<const std::uint8_t>{};
    }

    sockaddr_in peer() const { return peer_; }

    void receiveMode(const Modeline& mode)
    {
        const auto init = receive();
        QVERIFY(std::ranges::equal(init, GroovyProtocolCodec::makeInitCommand(false)));
        GroovyProtocolCodec::StatusPacket ack{};
        ack.back() = 0x47;
        QCOMPARE(sendto(socket_, ack.data(), ack.size(), 0,
            reinterpret_cast<const sockaddr*>(&peer_), sizeof(peer_)), ack.size());
        QVERIFY(std::ranges::equal(receive(), GroovyProtocolCodec::makeModeSwitchCommand(mode)));
    }

    int receiveField(const Modeline& mode, bool first, bool* shifted = nullptr)
    {
        const auto blit = receive();
        if ((blit.size() != 12 && blit.size() != 13) || blit[0] != 7 ||
            (first && blit.size() != 12) || blit[5] > 1) {
            return -1;
        }
        const auto field = blit[5];
        std::uint16_t syncLine = 0;
        std::memcpy(&syncLine, blit.data() + 6, sizeof(syncLine));
        if (first && syncLine != mode.vTotal / 2) {
            return -1;
        }
        std::uint32_t size = 0;
        std::memcpy(&size, blit.data() + 8, sizeof(size));
        std::vector<char> compressed;
        while (compressed.size() < size) {
            const auto packet = receive();
            if (packet.empty()) {
                return -1;
            }
            compressed.insert(compressed.end(), packet.begin(), packet.end());
        }
        std::vector<char> unpacked(mode.payloadBytes());
        if (compressed.size() != size ||
            LZ4_decompress_safe(compressed.data(), unpacked.data(), size, unpacked.size()) !=
                static_cast<int>(unpacked.size())) return -1;
        const char original = mode.interlaced ? 2 - field : 1;
        if (shifted) {
            *shifted = unpacked.front() == 0;
            // The first two pixels are new black border pixels in this fixture.
            if (*shifted && (unpacked[5] != 0 || unpacked[6] != original)) return -1;
        }
        if ((!shifted || !*shifted) && unpacked.front() != original) return -1;
        return field;
    }

    bool receiveClose(int maximumPackets = 32)
    {
        for (int packets = 0; packets < maximumPackets; ++packets) {
            const auto packet = receive();
            if (packet.empty()) {
                return false;
            }
            if (packet.size() == 1 && packet[0] == 1) {
                return true;
            }
        }
        return false;
    }

private:
    int socket_;
    sockaddr_in peer_{};
    std::array<std::uint8_t, 2048> packet_{};
};

enum class Picture { Full, Geometry, Viewport };

void publish(FrameMailbox& mailbox, const Modeline& mode, ModeEpoch epoch,
             Picture picture = Picture::Full)
{
    std::vector<std::uint8_t> frame(mode.fullFrameBytes());
    const std::size_t rowBytes = mode.hActive * 3;
    for (std::size_t row = 0; row < mode.vActive; ++row) {
        std::fill_n(frame.begin() + row * rowBytes, rowBytes, row % 2 + 1);
    }
    if (picture == Picture::Geometry) {
        const auto plan = CrtGeometryPlan::make(mode, {true, 0, 2});
        QVERIFY(plan);
        std::vector<std::uint8_t> output(frame.size());
        ScalingExecutor executor(2);
        QVERIFY(executor.applyGeometry(*plan, frame, output));
        frame.swap(output);
    }
    if (picture == Picture::Viewport) {
        const SourceFrame source{frame.data(), mode.hActive, mode.vActive, 0, PixelFormat::Bgr};
        std::vector<std::uint8_t> output(frame.size());
        ScalingExecutor executor(2);
        QVERIFY(FrameProcessor::composeViewport(executor, source, output, {}, mode, {},
                {true, false, mode.hActive, mode.hActive * 3 / 4, 2, 0}));
        frame.swap(output);
    }
    mailbox.publish(frame, mode.hActive, mode.vActive, epoch);
}

} // namespace

extern "C" unsigned __real_if_nametoindex(const char* name);
extern "C" unsigned __wrap_if_nametoindex(const char* name)
{
    return adapterMissing && std::strcmp(name, "lo") == 0 ? 0 : __real_if_nametoindex(name);
}

extern "C" ssize_t __real_send(int fd, const void* bytes, size_t length, int flags);
extern "C" ssize_t __wrap_send(int fd, const void* bytes, size_t length, int flags)
{
    if (length == 5 && static_cast<const std::uint8_t*>(bytes)[0] == 2) {
        mediaBinding = loopbackBinding(fd);
        controllerBindingAtInit = controllerBinding.load();
    }
    return __real_send(fd, bytes, length, flags);
}

extern "C" ssize_t __real_sendto(int fd, const void* bytes, size_t length, int flags,
                                 const sockaddr* address, socklen_t size);
extern "C" ssize_t __wrap_sendto(int fd, const void* bytes, size_t length, int flags,
                                 const sockaddr* address, socklen_t size)
{
    if (address && size >= sizeof(sockaddr_in) && address->sa_family == AF_INET &&
        reinterpret_cast<const sockaddr_in*>(address)->sin_port == htons(ControllerReceiver::Port)) {
        controllerBinding = loopbackBinding(fd);
        if (rejectRegistration) {
            errno = EACCES;
            return -1;
        }
    }
    return __real_sendto(fd, bytes, length, flags, address, size);
}

class CrtStreamTest : public QObject {
    Q_OBJECT

private slots:
    void restartWithGeneratedGeometry();
    void networkAdapterLifecycle();
};

void CrtStreamTest::restartWithGeneratedGeometry()
{
    const int server = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    QVERIFY(server >= 0);
    const auto closeSocket = qScopeGuard([server] { close(server); });
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(GroovyMister::kDefaultPort);
    QVERIFY(bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);

    const auto ntsc = generate("ntsc", 320, 240, 60.0, CrtScan::Progressive);
    const auto pal = generate("pal", 720, 576, 50.0, CrtScan::Interlaced);
    const ModeEpoch oldEpoch{10};
    const ModeEpoch newEpoch{11};
    auto mailbox = std::make_unique<FrameMailbox>();
    PipeWireAudioCapture audioCapture;
    StreamController controller(*mailbox, audioCapture);
    LoopbackReceiver receiver(server);

    publish(*mailbox, ntsc, oldEpoch);
    QVERIFY(controller.start({"127.0.0.1", false, ntsc, oldEpoch, false, {}, false}));
    receiver.receiveMode(ntsc);
    QCOMPARE(mediaBinding.load(), 0);
    QCOMPARE(receiver.receiveField(ntsc, true), 0);
    controller.stop();
    QVERIFY(receiver.receiveClose());

    // The previous session is joined. Matching dimensions with a stale epoch
    // still cannot trigger CMD_INIT or transmit any part of the new mode.
    publish(*mailbox, pal, oldEpoch);
    QVERIFY(controller.start({"127.0.0.1", false, pal, newEpoch, false, {}, false}));
    QVERIFY(!receiver.readable(120));
    publish(*mailbox, pal, newEpoch);
    receiver.receiveMode(pal);
    const auto firstField = receiver.receiveField(pal, true);
    QVERIFY(firstField >= 0);
    auto previous = receiver.receiveField(pal, false);
    QCOMPARE(previous, 1 - firstField);
    for (const auto picture : {Picture::Geometry, Picture::Viewport}) {
        if (picture == Picture::Viewport) {
            publish(*mailbox, pal, newEpoch);
            unsigned restored = 0;
            for (int i = 0; i < 8 && restored != 3; ++i) {
                bool shifted = false;
                const auto field = receiver.receiveField(pal, false, &shifted);
                QCOMPARE(field, 1 - previous);
                previous = field;
                if (!shifted) restored |= 1u << field;
            }
            QCOMPARE(restored, 3u);
        }
        publish(*mailbox, pal, newEpoch, picture);
        unsigned shiftedParities = 0;
        for (int i = 0; i < 8 && shiftedParities != 3; ++i) {
            bool shifted = false;
            const auto field = receiver.receiveField(pal, false, &shifted);
            QCOMPARE(field, 1 - previous); // No new INIT/SWITCHRES, no parity reset.
            previous = field;
            if (shifted) shiftedParities |= 1u << field;
        }
        QCOMPARE(shiftedParities, 3u);
    }
    controller.stop();
    QVERIFY(receiver.receiveClose());

    AudioFrameCadence ntscPacing(ntsc);
    AudioFrameCadence palPacing(pal);
    QCOMPARE(ntscPacing.next(), 800);
    QCOMPARE(palPacing.next(), 960);
}

void CrtStreamTest::networkAdapterLifecycle()
{
    const auto makeListener = [](std::uint16_t port) {
        const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
        if (fd < 0) return -1;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return fd;
        close(fd);
        return -1;
    };
    const int video = makeListener(GroovyMister::kDefaultPort);
    QVERIFY(video >= 0);
    const auto closeVideo = qScopeGuard([video] { close(video); });
    const int input = makeListener(ControllerReceiver::Port);
    QVERIFY(input >= 0);
    const auto closeInput = qScopeGuard([input] { close(input); });
    const int impostor = makeListener(0);
    QVERIFY(impostor >= 0);
    const auto closeImpostor = qScopeGuard([impostor] { close(impostor); });
    const auto resetMocks = qScopeGuard([] { adapterMissing = false; rejectRegistration = false; });

    LoopbackReceiver media(video);
    LoopbackReceiver controllerPackets(input);
    auto mailbox = std::make_unique<FrameMailbox>();
    PipeWireAudioCapture audio;
    StreamController worker(*mailbox, audio);
    const auto mode = generate("ntsc", 320, 240, 60.0, CrtScan::Progressive);
    const ModeEpoch epoch{1};
    const auto initialDescriptorCount = openDescriptorCount();
    StreamConfig config{"127.0.0.1", false, mode, epoch, false, {}, true, "mc-test-missing"};
    QSignalSpy started(&worker, &StreamController::started);
    QSignalSpy failed(&worker, &StreamController::failed);
    QSignalSpy warnings(&worker, &StreamController::warning);
    publish(*mailbox, mode, epoch);

    QVERIFY(worker.start(config));
    QTRY_COMPARE(failed.size(), 1);
    QVERIFY(failed.takeFirst().front().toString().contains("Network adapter mc-test-missing is unavailable"));
    QTRY_VERIFY(!worker.running());
    QCOMPARE(started.size(), 0);
    QVERIFY(!media.readable(0));
    QVERIFY(!controllerPackets.readable(0));
    QCOMPARE(openDescriptorCount(), initialDescriptorCount);

    config.networkAdapter = "lo";
    rejectRegistration = true;
    QVERIFY(worker.start(config));
    QTRY_COMPARE(failed.size(), 1);
    const auto registrationError = failed.takeFirst().front().toString();
    QVERIFY(registrationError.contains("Controller forwarding on lo failed"));
    QVERIFY(registrationError.contains("Permission denied"));
    QVERIFY(registrationError.contains("VPN policy"));
    QTRY_VERIFY(!worker.running());
    QVERIFY(!media.readable(0));
    QVERIFY(!controllerPackets.readable(0));
    QCOMPARE(openDescriptorCount(), initialDescriptorCount);
    rejectRegistration = false;

    for (int cycle = 0; cycle < 3; ++cycle) {
        mediaBinding = controllerBinding = -1;
        warnings.clear();
        QVERIFY(worker.start(config));
        QVERIFY(std::ranges::equal(controllerPackets.receive(), TriggerRegistration));
        QCOMPARE(controllerBinding.load(), 1);
        media.receiveMode(mode);
        QCOMPARE(mediaBinding.load(), 1);
        QCOMPARE(controllerBindingAtInit.load(), 1);
        QTRY_COMPARE(started.size(), cycle + 1);

        const auto peer = controllerPackets.peer();
        QCOMPARE(peer.sin_addr.s_addr, media.peer().sin_addr.s_addr);
        QVERIFY(peer.sin_port != 0 && peer.sin_port != media.peer().sin_port);
        const auto hasWarning = [&warnings](const QString& message) {
            return std::ranges::any_of(warnings, [&](const auto& args) {
                return args.front().toString().contains(message);
            });
        };
        QVERIFY(hasWarning(QString::fromStdString(udpEndpoint(peer))));
        QVERIFY(hasWarning(QString::fromStdString("Video UDP " + udpEndpoint(media.peer()))));

        std::array<std::uint8_t, 9> snapshot{1};
        const auto sendSnapshot = [&](int source) {
            return sendto(source, snapshot.data(), snapshot.size(), 0,
                reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        };
        QCOMPARE(sendSnapshot(impostor), snapshot.size());
        QTRY_VERIFY(hasWarning("Rejected traffic from unexpected endpoint"));
        QVERIFY(!hasWarning("Valid controller snapshot received"));
        QCOMPARE(sendSnapshot(input), snapshot.size());
        QTRY_VERIFY(hasWarning("Valid controller snapshot received"));
        if (cycle == 2) {
            adapterMissing = true;
            QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 2000);
            QVERIFY(failed.takeFirst().front().toString().contains("Network adapter lo is unavailable"));
            QTRY_VERIFY(!worker.running());
        }
        worker.stop();
        QVERIFY(media.receiveClose(512));
        QCOMPARE(openDescriptorCount(), initialDescriptorCount);
    }
}

QTEST_GUILESS_MAIN(CrtStreamTest)
#include "CrtStreamTest.moc"
