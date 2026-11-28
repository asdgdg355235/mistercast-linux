#pragma once

#include "core/CrtGeometry.h"
#include "core/FrameProcessor.h"
#include "core/IccTransform.h"

#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace mistercast {

struct GpuVideoOptions {
    enum class Backend { Automatic, Vulkan, Cpu };
    Backend backend{Backend::Automatic};
    std::string device;
    bool dmaBuf{true}, fallback{true}, asynchronous{true}, validation{};
    unsigned framesInFlight{1}, preset{}, execution{}, storage{}, workgroup{};
    bool gamma{};
    double offsetX{}, offsetY{};
    bool operator==(const GpuVideoOptions&) const = default;
};

struct GpuVideoSettings {
    Modeline raster;
    FramingSettings framing;
    ContentViewport viewport;
    CrtGeometrySettings geometry;
    IccProcessingSettings icc;
    GpuVideoOptions options;
};

struct GpuDmaBuf {
    PixelFormat format;
    int width, height;
    int fd;
    std::size_t offset, pitch;
    std::uint64_t modifier;
    unsigned cropX{}, cropY{}, cropWidth{}, cropHeight{};
};

struct GpuDeviceInfo {
    std::string id, name;
};

class GpuVideo {
public:
    static std::vector<GpuDeviceInfo> devices();
    static bool cpuResize(const SourceFrame&, const GpuVideoSettings&, std::span<std::uint8_t>);
    explicit GpuVideo(const GpuVideoOptions&, bool software = false);
    ~GpuVideo();

    std::string status() const;
    std::vector<std::uint64_t> modifiers(PixelFormat) const;
    bool hasSource() const;
    void clearSource();
    // Each call replaces the source. Submission with no new source rerenders it.
    void upload(const SourceFrame&);
    void import(const GpuDmaBuf&);
    bool available() const;
    unsigned submit(const GpuVideoSettings&);
    // Return an empty span until the GPU has finished. Valid until release().
    std::span<const std::uint8_t> completed(unsigned slot, bool wait = false);
    struct Timings {
        std::chrono::nanoseconds scaling{}, composition{}, submission{};
    };
    Timings timings(unsigned slot);
    void release(unsigned slot);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mistercast
