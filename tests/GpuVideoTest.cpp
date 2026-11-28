#include "gpu/GpuVideo.h"
#include "IccFixtures.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <numeric>
#include <random>
#include <unistd.h>

using namespace mistercast;

int main()
{
    GpuVideoOptions options;
    options.framesInFlight = 3;
    options.validation = true;
    std::unique_ptr<GpuVideo> gpu;
    try {
        gpu = std::make_unique<GpuVideo>(options, true);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 77;
    }
    std::mt19937 noise(1);
    for (unsigned variant = 1; variant <= 4; ++variant) {
        options.execution = variant == 4 ? 2 : variant;
        options.storage = variant == 4 ? 2 : 0;
        for (unsigned preset = 0; preset < 6; ++preset) {
            options.preset = preset;
            options.gamma = preset % 2;
            options.offsetX = .375;
            options.offsetY = -.625;
            const Modeline raster{.name={}, .hActive=113, .vActive=80, .interlaced=bool(preset%2)};
            GpuVideoSettings settings{raster, {}, {true, false, 99, 79, -3, 4},
                {true, 3, -2, 1, preset%2 ? -3 : 4, true}, {}, options};
            settings.framing.rotation = static_cast<Rotation>(preset%4);
            const int width = 317, height = 213;
            std::vector<std::uint8_t> pixels(width * height * 4);
            const SourceFrame source{pixels.data(), width, height, width*4, PixelFormat::Rgba};
            std::array<unsigned, 3> framesInFlight;
            std::array<std::vector<std::uint8_t>, 3> reference;
            for (unsigned frame = 0; frame < framesInFlight.size(); ++frame) {
                std::generate(pixels.begin(), pixels.end(), [&] { return noise() >> 24; });
                gpu->upload(source);
                framesInFlight[frame] = gpu->submit(settings);
                auto& expected = reference[frame];
                expected.resize(raster.fullFrameBytes());
                std::vector<std::uint8_t> composed(expected.size());
                if (!GpuVideo::cpuResize(source, settings, composed)) return 1;
                const auto geometry = CrtGeometryPlan::make(raster, settings.geometry);
                if (!geometry) return 1;
                geometry->render(composed, expected, 0, raster.vActive);
            }
            if (gpu->available()) return 1;
            for (int frame = static_cast<int>(framesInFlight.size())-1; frame >= 0; --frame) {
                const auto output = gpu->completed(framesInFlight[frame], true);
                const auto& expected = reference[frame];
                if (output.size() != expected.size()) return 1;
                unsigned total = 0, maxError = 0;
                for (std::size_t i = 0; i < output.size(); ++i) {
                    const unsigned error = std::abs(int(output[i])-int(expected[i]));
                    total += error;
                    maxError = std::max(maxError, error);
                }
                if (maxError > 1 || double(total)/expected.size() > .001) {
                    std::cerr << "variant " << variant << " preset " << preset
                              << " max " << maxError << " mean " << double(total)/expected.size() << '\n';
                    return 1;
                }
                gpu->release(framesInFlight[frame]);
            }
        }
    }
    // Compare all capture layouts with padded source rows, and exercise the
    // other two workgroup widths against the same CPU reference.
    for (const unsigned group : {32u, 128u}) {
        GpuVideoOptions groupOptions;
        groupOptions.workgroup = group;
        GpuVideo layoutGpu(groupOptions, true);
        const Modeline mode{.name={}, .hActive=37, .vActive=29};
        GpuVideoSettings layout{mode, {}, {}, {}, {}, groupOptions};
        const PixelFormat formats[] = {PixelFormat::Bgr, PixelFormat::Rgb, PixelFormat::Bgrx,
            PixelFormat::Rgbx, PixelFormat::Bgra, PixelFormat::Rgba};
        for (const auto format : formats) {
            const unsigned channels = format == PixelFormat::Bgr || format == PixelFormat::Rgb ? 3 : 4;
            constexpr unsigned width = 52, height = 39;
            const auto pitch = (width + 4) * channels;
            std::vector<std::uint8_t> data(pitch*height);
            std::generate(data.begin(), data.end(), [&] { return noise() >> 24; });
            const SourceFrame frame{data.data(), width, height, static_cast<int>(pitch), format};
            std::vector<std::uint8_t> expected(mode.fullFrameBytes());
            if (!GpuVideo::cpuResize(frame, layout, expected)) return 1;
            layoutGpu.upload(frame);
            const auto slot = layoutGpu.submit(layout);
            const auto actual = layoutGpu.completed(slot, true);
            if (actual.size() != expected.size()) return 1;
            unsigned total = 0;
            for (unsigned i = 0; i < actual.size(); ++i) {
                const unsigned error = std::abs(int(actual[i]) - int(expected[i]));
                if (error > 1) return 1;
                total += error;
            }
            if (double(total) / expected.size() > .001) return 1;
            layoutGpu.release(slot);
        }
    }

    // Match the LittleCMS reference byte for byte at the BGR8 stage. Reuse
    // one uploaded frame when changing calibration and replacing the profile.
    options = {};
    const Modeline raster{.name={}, .hActive=32, .vActive=24};
    GpuVideoSettings settings{raster, {}, {}, {}, {}, options};
    std::vector<std::uint8_t> bgr(raster.fullFrameBytes());
    std::generate(bgr.begin(), bgr.end(), [&] { return noise() >> 24; });
    const auto folder = std::filesystem::temp_directory_path() /
        ("mistercast-gpu-video-" + std::to_string(getpid()));
    std::filesystem::create_directory(folder);
    struct RemoveDirectory {
        std::filesystem::path path;
        ~RemoveDirectory() { std::error_code error; std::filesystem::remove_all(path, error); }
    } cleanup{folder};
    gpu->upload({bgr.data(), 32, 24, 32*3, PixelFormat::Bgr});
    for (const bool xyz : {false, true}) {
        const auto file = folder / (xyz ? "xyz.icc" : "matrix.icc");
        if (!icc_test::writeDisplay(file, xyz, true)) return 1;
        const auto transform = IccTransform::load(file);
        if (!transform.transform) return 1;
        for (const bool calibration : {false, true}) {
            settings.icc = {transform.transform, calibration};
            auto slot = gpu->submit(settings);
            const auto output = gpu->completed(slot, true);
            std::vector<std::uint8_t> expected(bgr.size()), resized(bgr.size());
            if (!GpuVideo::cpuResize({bgr.data(), 32, 24, 32*3, PixelFormat::Bgr}, settings, resized) ||
                !transform.transform->apply(resized, expected, 32, 24, calibration) ||
                !std::ranges::equal(output, expected)) {
                std::cerr << "ICC parity failure, XYZ=" << xyz << " VCGT=" << calibration << '\n';
                return 1;
            }
            gpu->release(slot);
        }
    }

}
