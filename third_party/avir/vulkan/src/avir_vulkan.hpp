#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace avirvk {
enum class Intermediate { Buffer, Image };
enum class Preset { Default, LowRinging, UltraLowRinging, Low, High, Ultra };
struct Config {
    int width, height, outWidth, outHeight, channels = 3, bits = 8;
    Preset preset = Preset::Default;
    double offsetX = 0, offsetY = 0;
    bool gamma = false;
    int alpha = -1; // AVIR bypasses index 0 or 3 only for four-channel inputs.
};
enum class Profiling { Off, Aggregate, Passes };
struct KernelOptions {
    bool retainDecimation = false;
    bool separatePacking = false; // Force the scalar final pack for comparison.
};
struct PassTiming {
    const char* operation;
    double ms;
};
struct Timings {
    double uploadMs, shaderMs, readbackMs; // negative if timestamps unavailable
    double submitWaitMs, totalMs;
    double inputCopyMs = -1, outputCopyMs = -1;
    std::vector<PassTiming> passes{};
};
struct Memory {
    uint64_t allocatedBytes, intermediateBytes;
};

// A context owns one device queue. Use a separate context per calling thread.
// configure() caches the two most recent plans. All plans share pipelines.
class Resizer {
public:
    static std::vector<std::string> devices();
    explicit Resizer(unsigned device = 0, bool validation = false, unsigned workgroup = 64,
                     Profiling profiling = Profiling::Aggregate, unsigned tilePixels = 1024);
    ~Resizer();
    void configure(const Config&, bool fused = true, Intermediate storage = Intermediate::Buffer,
                   KernelOptions kernels = {});
    std::size_t inputBytes() const;
    std::size_t outputBytes() const;
    Memory memory() const;
    double planningMs() const;
    std::string planStats() const;
    std::string deviceInfo() const;
    // Tightly interleaved channels, little-endian uint8 or uint16 samples.
    Timings resize(const void* input, std::size_t bytes, void* output, std::size_t capacity);
    // Persistent device input and output. upload once, process any number of
    // frames, then download the latest completed result.
    void upload(const void* input, std::size_t bytes);
    Timings process();
    void download(void* output, std::size_t capacity);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
