// Included after PipeWireVideoCapture's private types are defined.
struct PipeWireVideoCapture::GpuWorker {
    using Clock = FrameMailbox::Clock;
    struct DmaLease {
        PipeWireVideoCapture& capture;
        pw_buffer* buffer;
        std::uint64_t bufferId;
        GpuDmaBuf image;
        DmaLease(PipeWireVideoCapture& owner, pw_buffer* buf, std::uint64_t id, GpuDmaBuf descriptor)
            : capture(owner), buffer(buf), bufferId(id), image(descriptor) {}
        ~DmaLease()
        {
            const bool lock = !pw_thread_loop_in_thread(capture.loop_);
            if (lock) pw_thread_loop_lock(capture.loop_);
            const auto found = capture.registeredBuffers_.find(buffer);
            if (found != capture.registeredBuffers_.end() && found->second.id == bufferId)
                pw_stream_queue_buffer(capture.stream_, buffer);
            if (lock) pw_thread_loop_unlock(capture.loop_);
            close(image.fd);
        }
    };
    struct Work {
        FrameOrigin origin{};
        std::uint64_t generation{}, sequence{};
        Clock::time_point capturedAt{};
        SourceFrame source{};
        std::vector<std::uint8_t> pixels;
        std::unique_ptr<DmaLease> dma;
    };
    struct Completion {
        unsigned slot;
        Work metadata;
        ProcessingSettings settings;
        Clock::time_point submittedAt;
    };

    PipeWireVideoCapture& capture;
    std::mutex mutex;
    std::condition_variable wake;
    std::optional<Work> pending;
    std::vector<std::uint8_t> spare;
    bool rerender{};
    std::uint64_t sequence{};
    std::jthread worker;
    QString lastStatus;

    explicit GpuWorker(PipeWireVideoCapture& owner) : capture(owner) {}
    void start(std::unique_ptr<GpuVideo> context, GpuVideoOptions options)
    {
        worker = std::jthread([this, context = std::move(context), options = std::move(options)]
                              (std::stop_token stop) mutable { run(stop, std::move(context), options); });
    }

    void stop()
    {
        if (!worker.joinable()) return;
        worker.request_stop();
        wake.notify_one();
        worker.join();
        pending.reset();
    }

    void enqueue(const SourceFrame* source, Clock::time_point at)
    {
        std::lock_guard lock(mutex);
        if (!pending) {
            pending.emplace();
            pending->pixels.swap(spare);
        }
        auto& work = *pending;
        work.origin = FrameOrigin::Capture;
        work.capturedAt = at;
        work.generation = capture.sourceGeneration_.load();
        work.sequence = ++sequence;
        work.dma.reset();
        work.source = {};
        if (source) {
            const auto channels = source->format == PixelFormat::Bgr || source->format == PixelFormat::Rgb ? 3 : 4;
            const auto row = std::size_t(source->width) * channels;
            const auto stride = source->stride ? std::ptrdiff_t(source->stride) : std::ptrdiff_t(row);
            work.pixels.resize(row * source->height);
            for (unsigned y = 0; y < source->height; ++y)
                std::copy_n(source->data + y*stride, row, work.pixels.data() + y*row);
            work.source = {nullptr, source->width, source->height, static_cast<std::int32_t>(row), source->format};
        }
        wake.notify_one();
    }

    void enqueueDma(pw_buffer* buffer, std::uint64_t id, GpuDmaBuf image, Clock::time_point at)
    {
        auto lease = std::make_unique<DmaLease>(capture, buffer, id, image);
        std::lock_guard lock(mutex);
        pending.emplace();
        pending->dma = std::move(lease);
        pending->origin = FrameOrigin::Capture;
        pending->capturedAt = at;
        pending->generation = capture.sourceGeneration_.load();
        pending->sequence = ++sequence;
        wake.notify_one();
    }

    void requestRerender()
    {
        std::lock_guard lock(mutex);
        rerender = true;
        wake.notify_one();
    }

    void status(const QString& value)
    {
        if (lastStatus == value) return;
        lastStatus = value;
        capture.publishGpuStatus(value, capture.generation_.load());
    }

    static bool sameDevice(const GpuVideoOptions& a, const GpuVideoOptions& b)
    {
        return std::tie(a.device, a.validation, a.framesInFlight, a.workgroup) ==
            std::tie(b.device, b.validation, b.framesInFlight, b.workgroup);
    }

    void run(std::stop_token stop, std::unique_ptr<GpuVideo> gpu, GpuVideoOptions active)
    {
        std::optional<GpuVideoOptions> unavailable;
        std::vector<Completion> completions;
        completions.reserve(3);
        Work lastSource;
        std::uint64_t published = 0;
        auto lastReport = Clock::time_point{};
        QString path;
        while (!stop.stop_requested()) {
            std::optional<Work> next;
            try {
                for (auto it = completions.begin(); it != completions.end();) {
                    auto output = gpu->completed(it->slot, !it->settings.gpu.asynchronous);
                    if (output.empty()) { ++it; continue; }
                    {
                        std::lock_guard frame(capture.frameMutex_);
                        std::lock_guard settings(capture.settingsMutex_);
                        if (capture.running_ && capture.settings_.revision == it->settings.revision &&
                            capture.sourceGeneration_.load() == it->metadata.generation &&
                            it->metadata.sequence >= published) {
                            published = it->metadata.sequence;
                            const auto& raster = it->settings.raster;
                            capture.mailbox_.publish(output, raster.hActive, raster.vActive,
                                it->settings.epoch, it->metadata.capturedAt,
                                {.origin = it->metadata.origin, .settingsRevision = it->settings.revision,
                                 .conversion = Clock::now() - it->submittedAt});
                            capture.lastPublishedRevision_ = it->settings.revision;
                        }
                    }
                    if (Clock::now() - lastReport >= std::chrono::seconds(2)) {
                        const auto times = gpu->timings(it->slot);
                        const auto micros = [](auto duration) {
                            return std::chrono::duration<double, std::micro>(duration).count();
                        };
                        status(path + QStringLiteral(" · AVIR %1 µs · compose/geometry/color/pack %2 µs"
                                                      " · submit %3 µs · capture to readback %4 µs"
                                                      " · %5 bytes read back · %6 in flight")
                            .arg(micros(times.scaling), 0, 'f', 0)
                            .arg(micros(times.composition), 0, 'f', 0)
                            .arg(micros(times.submission), 0, 'f', 0)
                            .arg(micros(Clock::now() - it->metadata.capturedAt), 0, 'f', 0)
                            .arg(output.size()).arg(completions.size()));
                        lastReport = Clock::now();
                    }
                    gpu->release(it->slot);
                    it = completions.erase(it);
                }

                {
                    std::unique_lock lock(mutex);
                    // A 250 us timeout is only armed while GPU work is outstanding.
                    const auto ready = [&] {
                        return stop.stop_requested() ||
                            ((pending || rerender) && (!gpu || gpu->available()));
                    };
                    if (completions.empty()) wake.wait(lock, ready);
                    else wake.wait_for(lock, std::chrono::microseconds(250), ready);
                    if (stop.stop_requested()) break;
                    if (!ready()) continue;
                    next.swap(pending);
                    if (!next && !rerender) continue;
                    rerender = false;
                }
                const auto settings = capture.settingsSnapshot();
                if (next && next->dma && (!settings.framing.vulkanAvir ||
                    settings.gpu.backend == GpuVideoOptions::Backend::Cpu || !settings.gpu.dmaBuf)) {
                    capture.downgradeCapture();
                    continue;
                }
                if (!settings.framing.vulkanAvir) {
                    gpu.reset();
                    completions.clear();
                    lastSource = {};
                    if (next && next->generation == capture.sourceGeneration_.load()) {
                        next->source.data = next->pixels.data();
                        capture.convertSource(next->source.width ? &next->source : nullptr, next->capturedAt, next->generation, settings.revision);
                    }
                    continue;
                }
                if (next && next->generation != capture.sourceGeneration_.load()) continue;
                if (!next && lastSource.generation != capture.sourceGeneration_.load()) continue;
                if (next && !next->source.width && !next->dma) {
                    lastSource = {};
                    if (gpu) gpu->clearSource();
                    capture.convertSource(nullptr, next->capturedAt, next->generation, settings.revision);
                    continue;
                }
                const auto& picked = next ? *next : lastSource;
                if (settings.gpu.backend != GpuVideoOptions::Backend::Cpu &&
                    (!unavailable || !sameDevice(*unavailable, settings.gpu))) {
                    if (!gpu || !sameDevice(active, settings.gpu)) {
                        gpu.reset();
                        completions.clear();
                        gpu = std::make_unique<GpuVideo>(settings.gpu);
                        active = settings.gpu;
                    }
                    if (next) {
                        if (next->dma) gpu->import(next->dma->image);
                        else {
                            next->source.data = next->pixels.data();
                            gpu->upload(next->source);
                        }
                    }
                    if (!gpu->hasSource()) continue;
                    const auto startedAt = Clock::now();
                    const auto slot = gpu->submit({settings.raster, settings.framing, settings.viewport,
                                                  settings.geometry, settings.icc, settings.gpu});
                    Work metadata;
                    metadata.origin = next ? next->origin : FrameOrigin::GeometryRerender;
                    metadata.generation = picked.generation;
                    metadata.sequence = picked.sequence;
                    const bool imported = next && next->dma;
                    if (imported) metadata.dma = std::move(next->dma);
                    metadata.capturedAt = picked.capturedAt;
                    if (next) {
                        lastSource.generation = next->generation;
                        lastSource.sequence = next->sequence;
                        lastSource.capturedAt = next->capturedAt;
                        std::lock_guard lock(mutex);
                        if (next->pixels.capacity() > spare.capacity()) next->pixels.swap(spare);
                    }
                    completions.push_back({slot, std::move(metadata), settings, startedAt});
                    if (next) path = (imported
                        ? QStringLiteral("Vulkan AVIR · direct DMA-BUF · GPU source cache · %1")
                        : QStringLiteral("Vulkan AVIR · shared-memory upload · %1")).arg(
                        QString::fromStdString(gpu->status()));
                    else if (lastSource.generation == picked.generation)
                        path = QStringLiteral("Vulkan AVIR · GPU cached source · %1").arg(
                            QString::fromStdString(gpu->status()));
                    continue;
                }
                const bool cpu = settings.gpu.backend == GpuVideoOptions::Backend::Cpu;
                if (next && next->dma) {
                    capture.downgradeCapture();
                    continue;
                }
                if (cpu || settings.gpu.fallback) {
                    if (next) {
                        next->source.data = next->pixels.data();
                        capture.convertSource(&next->source, next->capturedAt, next->generation, settings.revision);
                    } else {
                        capture.rerender();
                    }
                    if (cpu) status(QStringLiteral("CPU AVIR"));
                }
            } catch (const std::exception& error) {
                const auto settings = capture.settingsSnapshot();
                if (!next || !next->dma) unavailable = settings.gpu;
                gpu.reset();
                completions.clear();
                lastSource = {};
                status(QStringLiteral("%1 · %2").arg(
                    settings.gpu.fallback ? QStringLiteral("CPU AVIR fallback") : QStringLiteral("Vulkan AVIR stopped"),
                    QString::fromUtf8(error.what())));
                if (next && next->dma && settings.gpu.fallback) {
                    capture.downgradeCapture();
                } else if (next && next->source.width && settings.gpu.fallback) {
                    next->source.data = next->pixels.data();
                    capture.convertSource(&next->source, next->capturedAt, next->generation, settings.revision);
                } else if (!settings.gpu.fallback) {
                    std::lock_guard frame(capture.frameMutex_);
                    capture.mailbox_.invalidate();
                }
            }
        }
        gpu.reset();
        completions.clear();
    }
};
