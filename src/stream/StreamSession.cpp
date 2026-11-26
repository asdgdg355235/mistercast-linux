#include "stream/StreamSession.h"

#include "core/AudioFrameCadence.h"
#include "core/FrameFields.h"
#include "core/FrameSequence.h"
#include "stream/GroovyMister.h"

#include <algorithm>
#include <array>
#include <chrono>

namespace mistercast {

StreamSession::StreamSession(
    FrameMailbox& mailbox,
    PipeWireAudioCapture& audioCapture,
    StreamConfig config)
    : mailbox_(mailbox)
    , audioCapture_(audioCapture)
    , config_(std::move(config))
{
}

void StreamSession::run(std::stop_token stopToken)
{
    std::array<std::uint8_t, kMaximumFrameBytes> frame{};
    std::array<std::uint8_t, kMaximumFrameBytes> fieldFrame{};

    FrameCursor captureCursor;
    FrameMetadata frameMetadata;

    const FrameSpec requiredFrame{
        config_.modeline.fullFrameBytes(),
        config_.modeline.hActive,
        config_.modeline.vActive,
        config_.modeEpoch,
    };

    const auto frameDeadline = FrameMailbox::Clock::now() + std::chrono::seconds(3);
    bool matchingFrame = false;
    
    while (!stopToken.stop_requested() && FrameMailbox::Clock::now() < frameDeadline) {
        FrameMetadata candidate;
        if (mailbox_.waitForLatest(
                frame,
                captureCursor,
                candidate,
                requiredFrame,
                std::chrono::milliseconds(100),
                stopToken) == FrameReadResult::Copied) {
            frameMetadata = candidate;
            matchingFrame = true;
            
            break;
        }
    }

    if (!matchingFrame) {
        if (!stopToken.stop_requested()) {
            emit failed(QStringLiteral(
                "No desktop frame for the selected CRT mode arrived within three seconds"));
        }
        
        emit stopped();

        return;
    }

    GroovyMister transport;

    std::string error;
    if (stopToken.stop_requested()) { emit stopped(); return; }
    const auto beforeInit = [&](const UdpRoute& route, std::string& startError) {
        if (stopToken.stop_requested()) return false;
        return !prepareInput || prepareInput(route, startError);
    };
    if (!transport.connect(
            config_.host, config_.audioEnabled, config_.modeline, error,
            GroovyMister::kDefaultPort, config_.networkAdapter, beforeInit)) {
        if (!stopToken.stop_requested()) emit failed(QString::fromStdString(error));
        emit stopped();

        return;
    }

    std::array<std::int16_t, 2'402> audioSamples{};
    std::uint32_t frameNumber = synchronizeFrameNumber(1, transport.status().frame);
    AudioFrameCadence audioCadence(config_.modeline);
    std::size_t nextAudioFrames = config_.audioEnabled ? audioCadence.next() : 0;
    
    if (config_.audioEnabled) {
        const auto startupSamples =
            (nextAudioFrames + audioCapture_.jitterReserveFrames()) * 2;
        audioCapture_.waitForBufferedSamples(
            startupSamples, std::chrono::milliseconds(100), stopToken);
        
        transport.resetSync();
    }
    
    if (stopToken.stop_requested()) {
        transport.close();
        
        emit stopped();

        return;
    }

    const auto& route = transport.route();
    const auto adapter = route.adapter.empty() ? "Automatic (system routing)" : route.adapter;
    emit warning(QString::fromStdString("Network adapter: " + adapter + ". Video UDP " +
        udpEndpoint(route.local) + " -> " + udpEndpoint(route.peer) +
        (route.adapter.empty() ? ". CMD_INIT acknowledged." :
            ". Device binding verified and CMD_INIT acknowledged.")));
    emit started();

    std::array<double, 120> dequeueAgesMs{};
    std::chrono::nanoseconds totalConversion{}, totalGeometry{}, maxGeometry{}, totalPublication{};
    std::chrono::nanoseconds totalIcc{}, maxIcc{};
    std::uint32_t rerenderedFrames{}, geometrySamples{}, iccSamples{};
    double rerenderAgeMs{};
    std::chrono::nanoseconds totalReadyWait{};
    std::chrono::nanoseconds totalCompression{};
    std::chrono::nanoseconds totalCapacityWait{};
    std::chrono::nanoseconds totalSubmission{};
    std::uint64_t totalPayload{};
    std::uint16_t deliveryReserveLines{};
    std::uint32_t statisticFrames{};
    std::uint32_t capturedFrames{};
    std::uint32_t reusedFrames{};
    std::uint32_t droppedFrames{};
    std::uint64_t audioUnderflowPackets{};
    std::uint64_t audioUnderflowFrames{};
    bool warnedCoreAudioDisabled = false;

    const auto failTransport = [&](const std::string& message) {
        const auto adapterError = transport.adapterError();
        emit failed(QString::fromStdString(adapterError.empty() ? message : adapterError));
    };

    const auto sendAudio = [&] {
        if (!config_.audioEnabled) {
            return true;
        }

        const auto audioFrames = nextAudioFrames;
        nextAudioFrames = audioCadence.next();
        const auto sampleCount = audioFrames * 2;
        auto packet = std::span(audioSamples).first(sampleCount);
        const auto read = audioCapture_.read(packet);

        if (read < sampleCount) {
            ++audioUnderflowPackets;
            audioUnderflowFrames += (sampleCount - read) / 2;
        }

        std::fill(
            packet.begin() + static_cast<std::ptrdiff_t>(read), packet.end(), 0);

        if (!transport.sendAudio(packet, error)) {
            failTransport(error);
            return false;
        }

        return true;
    };

    auto nextAdapterCheck = FrameMailbox::Clock::now();
    while (!stopToken.stop_requested()) {
        if (!route.adapter.empty() && FrameMailbox::Clock::now() >= nextAdapterCheck) {
            const auto adapterError = transport.adapterError();
            if (!adapterError.empty()) {
                emit failed(QString::fromStdString(adapterError));
                break;
            }
            nextAdapterCheck = FrameMailbox::Clock::now() + std::chrono::seconds(1);
        }
        const FpgaStatus fpgaStatus = transport.status();
        frameNumber = synchronizeFrameNumber(frameNumber, fpgaStatus.frame);
        const auto preflightStarted = FrameMailbox::Clock::now();
        const auto capacity = transport.prepareFrame();

        if (!capacity.ready) {
            ++droppedFrames;

            if (droppedFrames == 1) {
                emit warning(QString::fromStdString(capacity.warning));
            }

            if (!sendAudio()) {
                break;
            }

            transport.waitSync();
            ++frameNumber;
            continue;
        }

        FrameMetadata newestCapturedAt;
        bool capturedNewFrame = false;
        
        if (mailbox_.tryReadLatest(
                frame, captureCursor, newestCapturedAt, requiredFrame) ==
            FrameReadResult::Copied) {
            frameMetadata = newestCapturedAt;
            capturedNewFrame = true;
        }
        
        if (stopToken.stop_requested()) {
            break;
        }

        const auto sendStarted = FrameMailbox::Clock::now();
        FieldParity field = FieldParity::Field0OddSourceLines;
        std::span<const std::uint8_t> payload(
            frame.data(), config_.modeline.payloadBytes());
        
         if (config_.modeline.interlaced) {
            field = interlacedFieldForFrame(
                frameNumber, fpgaStatus.frame, fpgaStatus.vgaField);
            
            if (!extractInterlacedField(
                    std::span(frame).first(config_.modeline.fullFrameBytes()),
                    config_.modeline,
                    field,
                    fieldFrame)) {
                emit failed(QStringLiteral("Unable to extract the interlaced field"));
                break;
            }

            payload = std::span(fieldFrame).first(config_.modeline.payloadBytes());
        }

        auto videoResult = transport.sendFrame(payload, frameNumber, field);
        videoResult.timings.capacityWait += capacity.wait;

        if (videoResult.status == VideoSubmitStatus::Fatal) {
            failTransport(videoResult.error);

            break;
        }

        if (!sendAudio()) {
            break;
        }

        if (videoResult.status == VideoSubmitStatus::DroppedBeforeCommand) {
            ++droppedFrames;

            if (droppedFrames == 1) {
                emit warning(QString::fromStdString(videoResult.error));
            }

            transport.waitSync();

            ++frameNumber;

            continue;
        }

        if (capturedNewFrame) totalPublication += frameMetadata.processing.publication;
        if (capturedNewFrame && frameMetadata.processing.geometry.count() > 0) {
            totalGeometry += frameMetadata.processing.geometry;
            maxGeometry = std::max(maxGeometry, frameMetadata.processing.geometry);
            ++geometrySamples;
        }
        if (capturedNewFrame && frameMetadata.processing.icc.count() > 0) {
            totalIcc += frameMetadata.processing.icc;
            maxIcc = std::max(maxIcc, frameMetadata.processing.icc);
            ++iccSamples;
        }
        if (capturedNewFrame && frameMetadata.processing.origin == FrameOrigin::GeometryRerender) {
            ++rerenderedFrames;
            rerenderAgeMs = std::chrono::duration<double, std::milli>(
                sendStarted - frameMetadata.capturedAt).count();
        } else if (capturedNewFrame) {
            dequeueAgesMs[capturedFrames] =
                std::chrono::duration<double, std::milli>(
                    sendStarted - frameMetadata.capturedAt).count();
            totalConversion += frameMetadata.processing.origin == FrameOrigin::ModePreview
                ? frameMetadata.processing.conversion + frameMetadata.processing.geometry +
                    frameMetadata.processing.icc + frameMetadata.processing.publication
                : frameMetadata.publishedAt - frameMetadata.capturedAt;
            totalReadyWait += preflightStarted > frameMetadata.publishedAt
                ? preflightStarted - frameMetadata.publishedAt
                : std::chrono::nanoseconds{};
            ++capturedFrames;
        } else {
            ++reusedFrames;
        }

        totalCompression += videoResult.timings.compression;
        totalCapacityWait += videoResult.timings.capacityWait;
        totalSubmission += videoResult.timings.socketSubmission;
        totalPayload += videoResult.timings.transmittedBytes;
        deliveryReserveLines = videoResult.timings.deliveryReserveLines;
        
        ++statisticFrames;

        transport.waitSync();

        if (statisticFrames == dequeueAgesMs.size()) {
            if (config_.audioEnabled && !transport.status().audio &&
                !warnedCoreAudioDisabled) {
                emit warning(QStringLiteral(
                    "The MiSTer core reports network audio disabled; enable audio in the core OSD"));
                warnedCoreAudioDisabled = true;
            }

            auto sortedAges = dequeueAgesMs;
            std::sort(
                sortedAges.begin(),
                sortedAges.begin() + static_cast<std::ptrdiff_t>(capturedFrames));
            
            const auto percentileIndex = [](double percentile, std::size_t count) {
                return std::min(
                    count - 1,
                    static_cast<std::size_t>(
                        percentile * static_cast<double>(count - 1)));
            };

            const auto& transportDiagnostics = transport.diagnostics();
            emit videoDiagnostics(VideoDiagnostics{
                .frameNumber = frameNumber,
                .capturedFrames = capturedFrames,
                .reusedFrames = reusedFrames,
                .rerenderedFrames = rerenderedFrames,
                .processingRevision = frameMetadata.processing.settingsRevision,
                .processingFailures = frameMetadata.processing.failures,
                .averageGeometryUs = geometrySamples == 0 ? 0.0 :
                    std::chrono::duration<double, std::micro>(totalGeometry).count() / geometrySamples,
                .maximumGeometryUs = std::chrono::duration<double, std::micro>(maxGeometry).count(),
                .rerenderAgeMs = rerenderAgeMs,
                .averageIccUs = iccSamples == 0 ? 0.0 :
                    std::chrono::duration<double, std::micro>(totalIcc).count() / iccSamples,
                .maximumIccUs = std::chrono::duration<double, std::micro>(maxIcc).count(),
                .averageVideoPublicationUs = capturedFrames + rerenderedFrames == 0 ? 0.0 :
                    std::chrono::duration<double, std::micro>(totalPublication).count() /
                        (capturedFrames + rerenderedFrames),
                .medianDequeueAgeMs = capturedFrames == 0 ? 0.0 :
                    sortedAges[percentileIndex(0.50, capturedFrames)],
                .p95DequeueAgeMs = capturedFrames == 0 ? 0.0 :
                    sortedAges[percentileIndex(0.95, capturedFrames)],
                .maximumDequeueAgeMs = capturedFrames == 0 ? 0.0 :
                    sortedAges[capturedFrames - 1],
                .averageCaptureProcessingUs = capturedFrames == 0 ? 0.0 :
                    std::chrono::duration<double, std::micro>(totalConversion).count() /
                    capturedFrames,
                .averageReadyWaitUs = capturedFrames == 0 ? 0.0 :
                    std::chrono::duration<double, std::micro>(totalReadyWait).count() /
                    capturedFrames,
                .averageCompressionUs =
                    std::chrono::duration<double, std::micro>(totalCompression).count() /
                    statisticFrames,
                .averageCapacityWaitUs =
                    std::chrono::duration<double, std::micro>(totalCapacityWait).count() /
                    statisticFrames,
                .averageSubmissionUs =
                    std::chrono::duration<double, std::micro>(totalSubmission).count() /
                    statisticFrames,
                .averagePayloadBytes =
                    static_cast<std::uint32_t>(totalPayload / statisticFrames),
                .deliveryReserveLines = deliveryReserveLines,
                .intervalDroppedFrames = droppedFrames,
                .fullLz4Sends = transportDiagnostics.fullLz4Sends,
                .deltaLz4Sends = transportDiagnostics.deltaLz4Sends,
                .deltaContentRejections = transportDiagnostics.deltaContentRejections,
                .deltaSizeRejections = transportDiagnostics.deltaSizeRejections,
                .forcedFullResyncs = transportDiagnostics.forcedFullResyncs,
                .historyInvalidations = transportDiagnostics.historyInvalidations,
            });

            const auto audioCaptureDiagnostics = audioCapture_.diagnostics();

            emit audioDiagnostics(AudioDiagnostics{
                .requestedPackets = transportDiagnostics.audioPacketsRequested,
                .sentPackets = transportDiagnostics.audioPacketsSent,
                .coreDisabledPackets = transportDiagnostics.audioPacketsCoreDisabled,
                .underflowPackets = audioUnderflowPackets,
                .underflowFrames = audioUnderflowFrames,
                .staleFramesDiscarded =
                    audioCaptureDiagnostics.staleSamplesDiscarded / 2,
                .overflowFrames = audioCaptureDiagnostics.overflowSamples / 2,
                .bufferedFrames = audioCaptureDiagnostics.bufferedSamples / 2,
                .jitterReserveFrames = static_cast<std::uint32_t>(
                    audioCapture_.jitterReserveFrames()),
                .socketQueueHighWaterBytes =
                    transportDiagnostics.socketQueueHighWaterBytes,
                .pacingOverruns = transportDiagnostics.pacingOverruns,
                .maximumPacingLatenessMs =
                    std::chrono::duration<double, std::milli>(
                        transportDiagnostics.maximumPacingLateness).count(),
            });

            emit fpgaDiagnostics(FpgaDiagnostics{
                .statusSamples = transportDiagnostics.fpgaStatusSamples,
                .fallbackSamples = transportDiagnostics.fpgaFrameskipSamples,
                .unsyncedSamples = transportDiagnostics.fpgaUnsyncedSamples,
                .queueEmptySamples = transportDiagnostics.fpgaQueueEmptySamples,
            });

            totalConversion = {};
            totalGeometry = {};
            totalPublication = {};
            maxGeometry = {};
            rerenderedFrames = 0;
            geometrySamples = 0;
            totalIcc = {};
            maxIcc = {};
            iccSamples = 0;
            rerenderAgeMs = 0;
            totalReadyWait = {};
            totalCompression = {};
            totalCapacityWait = {};
            totalSubmission = {};

            totalPayload = 0;
            statisticFrames = 0;
            capturedFrames = 0;
            reusedFrames = 0;
            droppedFrames = 0;
        }
        
        ++frameNumber;
    }

    transport.close();
    
    emit stopped();
}

} // namespace mistercast
