#include "gpu/GpuVideo.h"
#include "core/ScalingExecutor.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string_view>

using namespace mistercast;

int main(int argc, char** argv)
{
    bool software = false;
    std::string_view filter;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--software") software = true;
        else if (arg.starts_with("--input=")) filter = arg.substr(8);
        else return 2;
    }
    try {
        using Clock = std::chrono::steady_clock;
        GpuVideoOptions options;
        GpuVideo gpu(options, software);
        ScalingExecutor executor;
        std::cout << gpu.status() << '\n'
                  << "input,output,pattern,backend,trial,p50_ms,p95_ms,p99_ms,max_ms,hash\n";
        const std::array sizes{std::array{1920,1440,720,576}, std::array{2560,1440,720,498},
            std::array{1920,1080,640,480}, std::array{3840,2160,320,240}, std::array{720,576,720,576},
            std::array{257,193,113,79}};
        for (const auto& dimensions : sizes) {
            const auto [width, height, dw, dh] = dimensions;
            const auto size = std::to_string(width) + 'x' + std::to_string(height);
            if (!filter.empty() && filter != size) continue;
            const Modeline raster{.name={}, .hActive=static_cast<std::uint16_t>(dw),
                .vActive=static_cast<std::uint16_t>(dh)};
            GpuVideoSettings settings{raster, {.scaling=ScalingAlgorithm::LancIR}, {}, {}, {}, options};
            std::vector<std::uint8_t> pixels(std::size_t(width)*height*4);
            std::vector<std::uint8_t> cpu(raster.fullFrameBytes()), scratch(cpu.size());
            SourceFrame frame{pixels.data(), unsigned(width), unsigned(height), width*4, PixelFormat::Bgrx};
            for (const auto noise : {false, true}) {
                std::mt19937 rng(104729);
                for (std::size_t i = 0; i < pixels.size(); ++i) {
                    pixels[i] = noise ? (rng() >> 24) : ((i/4)%width)*255/width;
                }
                const auto initial = pixels;
                for (int trial = 0; trial < 2; ++trial) {
                    for (const bool useGpu : {trial == 1, trial == 0}) {
                        pixels = initial;
                        frame.data = pixels.data();
                        std::array<double, 100> times;
                        std::uint64_t hash = 0xcbf29ce484222325ULL;
                        for (int f = -10; f < static_cast<int>(times.size()); ++f) {
                            // Move pixel data between rows while preserving the input pattern.
                            const auto first = pixels.begin() + std::size_t(width)*4;
                            if (noise) std::rotate(pixels.begin(), first, pixels.end());
                            else {
                                for (int y = 0; y < height; ++y)
                                    std::rotate(pixels.begin() + std::size_t(y)*width*4,
                                        pixels.begin() + std::size_t(y)*width*4+4,
                                        pixels.begin() + std::size_t(y+1)*width*4);
                            }
                            const auto begin = Clock::now();
                            unsigned slot = 0;
                            std::span<const std::uint8_t> output;
                            if (useGpu) {
                                gpu.upload(frame);
                                slot = gpu.submit(settings);
                                output = gpu.completed(slot, true);
                            } else {
                                if (!FrameProcessor::composeViewport(executor, frame, cpu, scratch,
                                        raster, settings.framing, settings.viewport)) return 2;
                                output = cpu;
                            }
                            const auto end = Clock::now();
                            if (output.size() != cpu.size()) return 2;
                            for (const auto value : output) hash = (hash ^ value) * 0x100000001b3ULL;
                            if (useGpu) gpu.release(slot);
                            if (f >= 0) times[f] = std::chrono::duration<double,std::milli>(end-begin).count();
                        }
                        std::ranges::sort(times);
                        std::cout << width << 'x' << height << ',' << dw << 'x' << dh
                                  << ',' << (noise ? "noise" : "gradient")
                                  << ',' << (useGpu ? "gpu-avir-upload" : "cpu-lancir")
                                  << ',' << trial+1 << ',' << (times[49]+times[50])/2
                                  << ',' << times[94] << ',' << times[98] << ',' << times.back()
                                  << ',' << std::hex << hash << std::dec << std::endl;
                    }
                }
            }
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
