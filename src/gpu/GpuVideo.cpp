#include "gpu/GpuVideo.h"
#include "core/Gamma24Tables.h"
#include "plan.hpp"
#include "Shaders.h"

#include <vulkan/vulkan.h>
#include <libplacebo/vulkan.h>
#include <linux/dma-buf.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <tuple>

namespace mistercast {
namespace {

struct FilterParams {
    unsigned count{}, width{}, srcWidth{}, channels{3};
    unsigned bits{8}, gamma{}, alpha{~0u}, vertical{};
    unsigned rowBase{}, weightBase{}, samples{}, tiles{};
    unsigned cropX{}, cropY{}, swapChannels{}, reserved{};
};
struct FinishParams {
    int width, height, contentX, contentY, contentWidth, contentHeight;
    int rotation, geometry, color;
};
struct FilterPass {
    unsigned operation;
    FilterParams params;
    std::size_t bytes;
};

unsigned divUp(unsigned value, unsigned divisor)
{
    return (value + divisor - 1) / divisor;
}

bool rgbOrder(PixelFormat format)
{
    return format == PixelFormat::Rgb || format == PixelFormat::Rgbx || format == PixelFormat::Rgba;
}

bool threeChannels(PixelFormat format)
{
    return format == PixelFormat::Rgb || format == PixelFormat::Bgr;
}

VkFormat dmaFormat(PixelFormat format)
{
    switch (format) {
    case PixelFormat::Bgrx: case PixelFormat::Bgra: return VK_FORMAT_B8G8R8A8_UNORM;
    case PixelFormat::Rgbx: case PixelFormat::Rgba: return VK_FORMAT_R8G8B8A8_UNORM;
    case PixelFormat::Bgr: return VK_FORMAT_B8G8R8_UNORM;
    case PixelFormat::Rgb: return VK_FORMAT_R8G8B8_UNORM;
    }
    return VK_FORMAT_UNDEFINED;
}

struct ImportedImage {
    VkDevice device{};
    VkImage image{};
    VkDeviceMemory memory{};
    pl_gpu gpu{};
    pl_tex texture{};
    ~ImportedImage()
    {
        if (texture) pl_tex_destroy(gpu, &texture);
        if (image) vkDestroyImage(device, image, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }
};

struct Fd {
    int value;
    ~Fd() { if (value >= 0) close(value); }
};

constexpr auto importedUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

struct Resize {
    ContentRect content;
    ScalingGeometry crop;
    avirvk::Config config;
};

Resize resizeFor(const SourceFrame& source, const GpuVideoSettings& settings)
{
    const auto content = contentRect(clampContentViewport(settings.viewport, settings.raster),
                                     settings.raster);
    const auto crop = FrameProcessor::framingGeometry(source, content.width, content.height,
                                                      settings.framing);
    const bool turn = crop.rotation == Rotation::Clockwise90 || crop.rotation == Rotation::CounterClockwise90;
    return {content, crop, {
        static_cast<int>(crop.cropWidth), static_cast<int>(crop.cropHeight),
        turn ? content.height : content.width, turn ? content.width : content.height,
        3, 8, static_cast<avirvk::Preset>(settings.options.preset),
        settings.options.offsetX, settings.options.offsetY, settings.options.gamma
    }};
}

auto configKey(const avirvk::Config& c)
{
    return std::tie(c.width, c.height, c.outWidth, c.outHeight, c.preset, c.offsetX, c.offsetY, c.gamma);
}

std::string uuid(const std::uint8_t* bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned i = 0; i < VK_UUID_SIZE; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}

struct Instance {
    pl_vk_inst value{};
    ~Instance() { pl_vk_inst_destroy(&value); }
};

void logMessage(void*, pl_log_level, const char* message)
{
    std::fprintf(stderr, "Vulkan video: %s\n", message);
}

} // namespace

struct GpuVideo::Impl {
    struct Slot {
        pl_buf readback{};
        std::size_t size{};
        bool busy{};
        std::uint64_t releaseValue{};
        pl_timer scaleTimer{}, finishTimer{};
        Timings timings{};
        IccProcessingSettings cpuIcc;
        std::uint16_t width{}, height{};
        std::vector<std::uint8_t> corrected;
        bool iccApplied{};
    };

    pl_log log{};
    Instance instance;
    pl_vulkan context{};
    pl_gpu gpu{};
    pl_tex source{}, intermediate{};
    unsigned sourceX{}, sourceY{};
    ImportedImage* imported{};
    using ImportKey = std::tuple<dev_t, ino_t, int, int, PixelFormat, std::size_t, std::size_t, std::uint64_t>;
    std::map<ImportKey, std::unique_ptr<ImportedImage>> imports;
    VkSemaphore releaseSemaphore{};
    std::uint64_t releaseValue{};
    bool dmaEnabled{};
    SourceFrame sourceInfo{};
    bool swapChannels{}, colorActive{};
    std::string colorFallback;
    std::array<Slot, 3> framesInFlight;
    unsigned slotCount, group;
    pl_buf dummy{}, coefficients{}, scaled{}, packed{}, geometry{}, color{};
    std::array<pl_buf, 2> scratch{};
    std::map<std::pair<unsigned, bool>, pl_pass> kernels;
    pl_pass finish{};
    avirvk::Config configured{};
    unsigned execution{}, storage{};
    std::vector<FilterPass> passes;
    Modeline geometryMode{};
    CrtGeometrySettings geometrySettings{};
    IccProcessingSettings colorSettings{};
    std::string description;

    explicit Impl(const GpuVideoOptions& options)
        : slotCount(std::clamp(options.framesInFlight, 1u, 3u)), group(options.workgroup ? options.workgroup : 64)
    {}

    void initialize(const GpuVideoOptions& options, bool software)
    {
        pl_log_params logging{};
        logging.log_cb = logMessage;
        logging.log_level = options.validation ? PL_LOG_INFO : PL_LOG_ERR;
        log = pl_log_create(PL_API_VER, &logging);
        auto instanceParams = pl_vk_inst_default_params;
        instanceParams.debug = options.validation;
        instance.value = pl_vk_inst_create(log, &instanceParams);
        if (!instance.value) throw std::runtime_error("Vulkan instance creation failed");
        auto params = pl_vulkan_default_params;
        params.instance = instance.value->instance;
        params.allow_software = software;
        params.async_compute = false;
        params.async_transfer = false;
        const char* extensions[] = {VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
        params.opt_extensions = extensions;
        params.num_opt_extensions = std::size(extensions);
        if (!options.device.empty()) {
            auto selected = GpuVideo::devices();
            if (std::none_of(selected.begin(), selected.end(), [&](const auto& dev) {return dev.id == options.device;}))
                throw std::runtime_error("selected Vulkan device is absent");
            for (unsigned i = 0; i < VK_UUID_SIZE; ++i)
                params.device_uuid[i] = std::stoi(options.device.substr(i * 2, 2), nullptr, 16);
        }
        context = pl_vulkan_create(log, &params);
        if (!context) throw std::runtime_error("libplacebo could not create the Vulkan device");
        gpu = context->gpu;
        const std::span enabled(context->extensions, context->num_extensions);
        dmaEnabled = std::ranges::all_of(extensions, [&](const char* name) {
            return std::ranges::any_of(enabled, [&](const char* value) { return std::strcmp(value, name) == 0; });
        });
        if (dmaEnabled) {
            pl_vulkan_sem_params semaphore{};
            semaphore.type = VK_SEMAPHORE_TYPE_TIMELINE;
            releaseSemaphore = pl_vulkan_sem_create(gpu, &semaphore);
            dmaEnabled = releaseSemaphore != VK_NULL_HANDLE;
        }
        if (group > static_cast<unsigned>(gpu->glsl.max_group_size[0]) ||
            group > static_cast<unsigned>(gpu->glsl.max_group_threads) || group < 32)
            throw std::runtime_error("unsupported AVIR workgroup size");
        VkPhysicalDeviceDriverProperties driver{};
        driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &driver;
        vkGetPhysicalDeviceProperties2(context->phys_device, &properties);
        description = std::string(properties.properties.deviceName) + " / " + driver.driverInfo
            + " / " + uuid(gpu->uuid);
        dummy = makeBuffer(4);
        std::uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(context->phys_device, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(context->phys_device, &familyCount, families.data());
        const auto family = context->queue_compute.index;
        if (family < familyCount && families[family].timestampValidBits) {
            for (auto& slot : std::span(framesInFlight).first(slotCount)) {
                slot.scaleTimer = pl_timer_create(gpu);
                slot.finishTimer = pl_timer_create(gpu);
            }
        }
    }

    ~Impl()
    {
        if (gpu) {
            pl_gpu_finish(gpu);
            imports.clear();
            if (releaseSemaphore) pl_vulkan_sem_destroy(gpu, &releaseSemaphore);
            for (auto& slot : framesInFlight) {
                pl_buf_destroy(gpu, &slot.readback);
                if (slot.scaleTimer) pl_timer_destroy(gpu, &slot.scaleTimer);
                if (slot.finishTimer) pl_timer_destroy(gpu, &slot.finishTimer);
            }
            for (auto& [key, pass] : kernels) pl_pass_destroy(gpu, &pass);
            pl_pass_destroy(gpu, &finish);
            pl_tex_destroy(gpu, &source);
            pl_tex_destroy(gpu, &intermediate);
            for (auto* buffer : {&dummy, &coefficients, &scaled, &packed, &geometry, &color,
                                 &scratch[0], &scratch[1]})
                pl_buf_destroy(gpu, buffer);
            pl_vulkan_destroy(&context);
        }
        pl_vk_inst_destroy(&instance.value);
        pl_log_destroy(&log);
    }

    pl_buf makeBuffer(std::size_t bytes, const void* data = nullptr, bool readback = false) const
    {
        pl_buf_params params{};
        params.size = (bytes + 3) & ~std::size_t{3};
        params.storable = !readback;
        params.host_readable = params.host_mapped = readback;
        params.initial_data = data;
        auto buffer = pl_buf_create(gpu, &params);
        if (!buffer) throw std::runtime_error("Vulkan buffer allocation failed");
        return buffer;
    }

    void resizeBuffer(pl_buf& buffer, std::size_t bytes)
    {
        if (buffer && buffer->params.size >= bytes) return;
        auto next = makeBuffer(bytes);
        pl_buf_destroy(gpu, &buffer);
        buffer = next;
    }

    pl_pass compile(const char* shader, std::string preamble, std::span<pl_desc> descriptors,
                    std::size_t pushBytes)
    {
        const auto glsl = "#version 450\n" + preamble + shader;
        pl_pass_params params{};
        params.type = PL_PASS_COMPUTE;
        params.descriptors = descriptors.data();
        params.num_descriptors = static_cast<int>(descriptors.size());
        params.push_constants_size = pushBytes;
        params.glsl_shader = glsl.c_str();
        auto pass = pl_pass_create(gpu, &params);
        if (!pass) throw std::runtime_error("libplacebo rejected the video compute shader");
        return pass;
    }

    pl_pass kernel(unsigned op, bool image)
    {
        const auto key = std::pair{op, image};
        if (auto found = kernels.find(key); found != kernels.end()) return found->second;
        pl_desc desc[] = {
            {"Input", PL_DESC_BUF_STORAGE, 0, PL_DESC_ACCESS_READONLY},
            {"Output", PL_DESC_BUF_STORAGE, 1, PL_DESC_ACCESS_WRITEONLY},
            {"Plan", PL_DESC_BUF_STORAGE, 2, PL_DESC_ACCESS_READONLY},
            {"intermediate", PL_DESC_STORAGE_IMG, 3, PL_DESC_ACCESS_READWRITE},
            {"captured", PL_DESC_SAMPLED_TEX, 4, PL_DESC_ACCESS_READONLY}
        };
        std::vector<pl_desc> bindings(desc, desc+3);
        if (image) bindings.push_back(desc[3]);
        if (op == 0 || op == 3) bindings.push_back(desc[4]);
        std::string preamble = "#define AVIR_CAPTURE\n#define AVIR_GROUP " + std::to_string(group)
            + "\n#define AVIR_OP " + std::to_string(op) + '\n';
        if (image) preamble += "#define AVIR_STORAGE_IMAGE\n";
        const auto pass = compile(avirShader, preamble, bindings, sizeof(FilterParams));
        kernels.emplace(key, pass);
        return pass;
    }

    void configure(const avirvk::Config& config, unsigned variant, unsigned layout)
    {
        const bool image = layout == 2;
        const bool fused = variant != 1;
        const bool retained = variant == 3;
        if (image && (!fused || retained)) throw std::runtime_error("RGBA32F requires fused AVIR");
        if (configKey(config) == configKey(configured) && variant == execution && layout == storage) return;
        const auto stages = avirvk::makePlan(config, fused, retained);
        std::vector<unsigned> table;
        if (config.gamma) {
            for (int i = 0; i < 256; ++i)
                table.push_back(std::bit_cast<unsigned>(avir::convertSRGB2Lin(std::uint8_t(i), 1.0f/255)));
        }
        FilterParams p{};
        p.width = p.srcWidth = config.width;
        p.gamma = config.gamma;
        p.count = config.width * config.height * 3;
        std::vector<FilterPass> next;
        if (!fused) next.push_back({0, p, p.count * sizeof(float)});
        unsigned width = config.width, height = config.height;
        for (const auto& stage : stages) {
            p.srcWidth = width;
            if (stage.vertical) height = stage.rows.size();
            else width = stage.rows.size();
            p.width = width;
            p.vertical = stage.vertical;
            p.rowBase = table.size();
            p.weightBase = p.rowBase + 3 * stage.rows.size();
            table.resize(p.weightBase);
            unsigned rowWord = p.rowBase;
            for (const auto& row : stage.rows) {
                table[rowWord++] = row.first;
                table[rowWord++] = table.size() - p.weightBase;
                table[rowWord++] = row.taps.size();
                for (float tap : row.taps) table.push_back(std::bit_cast<unsigned>(tap));
            }
            unsigned op = fused ? 5 : 1;
            if (fused && next.empty()) op = 3;
            else if (fused && &stage == &stages.back()) op = config.gamma ? 4 : 6;
            if (op == 3) {
                p.tiles = table.size();
                for (std::size_t first = 0; first < stage.rows.size(); first += group) {
                    int low = stage.inputLength, high = 0;
                    for (auto j = first; j < std::min(first + group, stage.rows.size()); ++j) {
                        const auto& row = stage.rows[j];
                        if (row.taps.empty()) continue;
                        low = std::min(low, row.first);
                        high = std::max(high, row.first + static_cast<int>(row.taps.size()));
                    }
                    table.push_back(low);
                    table.push_back(std::max(high-low, 0));
                }
            }
            p.samples = width * height * 3;
            p.count = fused ? width * height : p.samples;
            if (op == 6) p.count = divUp(p.count, 4);
            next.push_back({op, p, std::size_t(p.samples / 3) * (op == 3 || op == 5 ? 4 : 3) * sizeof(float)});
        }
        if (next.back().operation != 6) {
            p.count = divUp(p.samples, 4);
            next.push_back({2, p, 0});
        }
        if (image) {
            pl_tex_params params{};
            params.w = config.outWidth;
            params.h = config.height;
            params.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_STORABLE);
            params.storable = true;
            if (!params.format || !pl_tex_recreate(gpu, &intermediate, &params))
                throw std::runtime_error("RGBA32F storage images are unavailable");
        }
        for (std::size_t i = 0; i < next.size(); ++i) {
            const auto op = next[i].operation;
            const bool useImage = image && op >= 3;
            kernel(op, useImage);
            if (i+1 < next.size() && !(useImage && op == 3)) resizeBuffer(scratch[i%2], next[i].bytes);
        }
        resizeBuffer(scaled, std::size_t(config.outWidth) * config.outHeight * 3);
        auto nextCoefficients = makeBuffer(table.size() * sizeof(unsigned), table.data());
        pl_buf_destroy(gpu, &coefficients);
        coefficients = nextCoefficients;
        passes = std::move(next);
        configured = config;
        execution = variant;
        storage = layout;
    }

    void run(pl_pass pass, std::span<pl_desc_binding> descriptors, void* push,
             unsigned count, unsigned size, unsigned rows = 0, pl_timer timer = nullptr) const
    {
        pl_pass_run_params params{};
        params.pass = pass;
        params.desc_bindings = descriptors.data();
        params.push_constants = push;
        params.timer = timer;
        const auto groups = divUp(count, size);
        const auto columns = std::min(groups, static_cast<unsigned>(gpu->limits.max_dispatch[0]));
        const auto lines = rows ? rows : divUp(groups, columns);
        if (!columns || lines > static_cast<unsigned>(gpu->limits.max_dispatch[1]))
            throw std::runtime_error("Vulkan dispatch exceeds device limits");
        params.compute_groups[0] = columns;
        params.compute_groups[1] = lines;
        params.compute_groups[2] = 1;
        pl_pass_run(gpu, &params);
    }

    void scale(const Resize& resize, const GpuVideoOptions& options, pl_timer timer)
    {
        configure(resize.config, options.execution, options.storage);
        for (std::size_t i = 0; i < passes.size(); ++i) {
            auto [op, params, bytes] = passes[i];
            params.cropX = resize.crop.cropX + sourceX;
            params.cropY = resize.crop.cropY + sourceY;
            params.swapChannels = swapChannels;
            const bool image = storage == 2 && op >= 3;
            const bool captured = op == 0 || op == 3;
            const bool last = i+1 == passes.size();
            const auto input = captured || (image && op != 3) ? dummy : scratch[(i+1)%2];
            const auto output = last ? scaled : image && op == 3 ? dummy : scratch[i%2];
            // The input is inactive in a captured-image pass and in an image-backed vertical pass.
            std::array<pl_desc_binding, 5> args{};
            args[0].object = input;
            args[1].object = output;
            args[2].object = coefficients;
            unsigned count = 3;
            if (image) args[count++].object = intermediate;
            if (captured) args[count++].object = imported ? imported->texture : source;
            run(kernel(op, image), std::span(args).first(count), &params,
                op == 3 ? params.width : params.count, group,
                op == 3 ? params.count / params.width : 0, timer);
        }
    }

    void prepareGeometry(const GpuVideoSettings& settings)
    {
        const auto& mode = settings.raster;
        if (geometry && mode.hActive == geometryMode.hActive && mode.vActive == geometryMode.vActive &&
            mode.interlaced == geometryMode.interlaced && geometrySettings == settings.geometry) return;
        const auto plan = CrtGeometryPlan::make(mode, settings.geometry);
        if (!plan) throw std::runtime_error("invalid CRT geometry");
        std::vector<std::uint32_t> values;
        for (unsigned x = 0; x < plan->width(); ++x) values.push_back(plan->sourceColumn(x));
        for (unsigned y = 0; y < plan->height(); ++y) {
            const auto row = plan->sourceRow(y);
            values.push_back(row.first);
            values.push_back(row.second);
            values.push_back(row.weight);
        }
        values.insert(values.end(), gamma24::decode.begin(), gamma24::decode.end());
        values.insert(values.end(), gamma24::thresholds.begin(), gamma24::thresholds.end());
        auto next = makeBuffer(values.size()*sizeof(values[0]), values.data());
        pl_buf_destroy(gpu, &geometry);
        geometry = next;
        geometryMode = mode;
        geometrySettings = settings.geometry;
    }

    void prepareColor(const IccProcessingSettings& settings)
    {
        if (settings == colorSettings && color) return;
        // Input and output are BGR8. An exhaustive lookup preserves LittleCMS
        // rounding and VCGT ordering even for steep or discontinuous CLUTs.
        std::vector<std::uint32_t> table(1u << 24);
        constexpr unsigned width = 256, height = 256;
        std::vector<std::uint8_t> input(width * height * 3), output(input.size());
        for (unsigned red = 0; red < 256; ++red) {
            for (unsigned index = 0; index < width*height; ++index) {
                input[index*3] = index & 255;
                input[index*3+1] = index >> 8;
                input[index*3+2] = red;
            }
            if (!settings.transform->apply(input, output, width, height, settings.applyCalibration))
                throw std::runtime_error("LittleCMS could not generate the exact BGR8 lookup table");
            for (unsigned index = 0; index < width*height; ++index) {
                table[(red<<16) + index] = unsigned(output[index*3]) | (unsigned(output[index*3+1]) << 8)
                    | (unsigned(output[index*3+2]) << 16);
            }
        }
        auto next = makeBuffer(table.size()*sizeof(table[0]), table.data());
        pl_buf_destroy(gpu, &color);
        color = next;
        colorSettings = settings;
    }
};

std::vector<GpuDeviceInfo> GpuVideo::devices()
{
    Instance instance{pl_vk_inst_create(nullptr, &pl_vk_inst_default_params)};
    if (!instance.value) return {};
    std::uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance.value->instance, &count, nullptr) != VK_SUCCESS) return {};
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance.value->instance, &count, devices.data()) != VK_SUCCESS) return {};
    std::vector<GpuDeviceInfo> result;
    for (auto device : devices) {
        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &id;
        vkGetPhysicalDeviceProperties2(device, &properties);
        if (properties.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
            result.push_back({uuid(id.deviceUUID), properties.properties.deviceName});
    }
    return result;
}

GpuVideo::GpuVideo(const GpuVideoOptions& options, bool software) : impl_(std::make_unique<Impl>(options))
{
    impl_->initialize(options, software);
}
GpuVideo::~GpuVideo() = default;

std::string GpuVideo::status() const
{
    const auto& c = *impl_;
    std::string status = c.description;
    if (!c.passes.empty()) {
        status += " / " + std::to_string(c.passes.size()) + " AVIR dispatches, " +
            std::to_string(c.coefficients->params.size / 4) + " plan words, " +
            (c.storage == 2 ? "RGBA32F image" : "FP32 buffer") + ", " +
            std::to_string(c.group) + " lanes";
        for (const auto& pass : c.passes) {
            if (pass.operation == 0 || pass.operation == 2) continue;
            const auto pixels = pass.operation == 6 ? pass.params.samples / 3
                : pass.operation == 1 ? pass.params.count / 3 : pass.params.count;
            status += " / " + std::string(pass.params.vertical ? "V " : "H ") +
                std::to_string(pass.params.width) + "x" + std::to_string(pixels / pass.params.width);
        }
        if (c.colorActive) status += " / LittleCMS BGR8 lookup";
        if (!c.colorFallback.empty()) status += " / CPU ICC fallback: " + c.colorFallback;
    }
    return status;
}
bool GpuVideo::hasSource() const { return impl_->source || impl_->imported; }
void GpuVideo::clearSource() { pl_tex_destroy(impl_->gpu, &impl_->source); }

void GpuVideo::upload(const SourceFrame& source)
{
    auto& context = *impl_;
    const auto channels = threeChannels(source.format) ? 3 : 4;
    // A byte-wise host format preserves component order. The first AVIR pass
    // interprets the capture layout while gathering taps.
    if (!source.data || !source.width || !source.height ||
        (source.stride != 0 && source.stride < std::int64_t(source.width) * channels))
        throw std::invalid_argument("invalid or negative-stride Vulkan upload");
    const auto format = pl_find_fmt(context.gpu, PL_FMT_UNORM, channels, 8, 8, PL_FMT_CAP_SAMPLEABLE);
    if (!format) throw std::runtime_error("Vulkan capture upload format unavailable");
    pl_tex_params texture{};
    texture.w = source.width;
    texture.h = source.height;
    texture.format = format;
    texture.sampleable = texture.host_writable = true;
    if (!pl_tex_recreate(context.gpu, &context.source, &texture))
        throw std::runtime_error("Vulkan source texture allocation failed");
    pl_tex_transfer_params transfer{};
    transfer.tex = context.source;
    transfer.row_pitch = source.stride ? source.stride : std::size_t(source.width) * channels;
    transfer.ptr = const_cast<std::uint8_t*>(source.data);
    if (!pl_tex_upload(context.gpu, &transfer))
        throw std::runtime_error("Vulkan source upload failed");
    context.sourceX = context.sourceY = 0;
    context.sourceInfo = {nullptr, source.width, source.height, 0, source.format};
    context.swapChannels = rgbOrder(source.format);
}

std::vector<std::uint64_t> GpuVideo::modifiers(PixelFormat format) const
{
    if (!impl_->dmaEnabled) return {};
    const auto physical = impl_->context->phys_device;
    const auto vkFormat = dmaFormat(format);
    VkDrmFormatModifierPropertiesListEXT list{};
    list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    VkFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    properties.pNext = &list;
    vkGetPhysicalDeviceFormatProperties2(physical, vkFormat, &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> candidates(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = candidates.data();
    vkGetPhysicalDeviceFormatProperties2(physical, vkFormat, &properties);
    std::vector<std::uint64_t> result;
    for (const auto& candidate : candidates) {
        if (candidate.drmFormatModifierPlaneCount != 1 ||
            !(candidate.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) continue;
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier{};
        modifier.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
        modifier.drmFormatModifier = candidate.drmFormatModifier;
        VkPhysicalDeviceExternalImageFormatInfo external{};
        external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        external.pNext = &modifier;
        VkPhysicalDeviceImageFormatInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        info.pNext = &external;
        info.format = vkFormat;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = importedUsage;
        VkExternalImageFormatProperties externalProperties{};
        externalProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 queried{};
        queried.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        queried.pNext = &externalProperties;
        if (vkGetPhysicalDeviceImageFormatProperties2(physical, &info, &queried) == VK_SUCCESS &&
            (externalProperties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
            result.push_back(candidate.drmFormatModifier);
    }
    return result;
}

void GpuVideo::import(const GpuDmaBuf& frame)
{
    auto& c = *impl_;
    struct stat allocation{};
    if (c.imported || fstat(frame.fd, &allocation) != 0 || allocation.st_size <= 0 || frame.width <= 0 ||
        frame.height <= 0 || frame.offset >= std::uint64_t(allocation.st_size) ||
        frame.pitch < std::size_t(frame.width) * (threeChannels(frame.format) ? 3u : 4u))
        throw std::runtime_error("invalid DMA-BUF allocation metadata");

    // DMA-BUF reservation fences are snapshotted before the first read.
    // This wait runs on the processing worker. The PipeWire lease prevents a
    // producer write until the final GPU ownership release has completed.
    dma_buf_export_sync_file dependency{DMA_BUF_SYNC_READ, -1};
    if (ioctl(frame.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &dependency) != 0)
        throw std::runtime_error("DMA-BUF implicit synchronization is unavailable");
    Fd ready{dependency.fd};
    pollfd pollReady{ready.value, POLLIN, 0};
    if (poll(&pollReady, 1, 100) != 1 || !(pollReady.revents & POLLIN))
        throw std::runtime_error("DMA-BUF producer fence did not signal");

    Impl::ImportKey key{allocation.st_dev, allocation.st_ino, frame.width, frame.height, frame.format,
        frame.offset, frame.pitch, frame.modifier};
    auto found = c.imports.find(key);
    if (found == c.imports.end()) {
        const auto supported = modifiers(frame.format);
        if (std::ranges::find(supported, frame.modifier) == supported.end() || c.imports.size() == 32)
            throw std::runtime_error("DMA-BUF modifier or import pool is unsupported");
        auto img = std::make_unique<ImportedImage>();
        img->device = c.context->device;
        img->gpu = c.gpu;
        VkSubresourceLayout plane{};
        plane.offset = frame.offset;
        plane.rowPitch = frame.pitch;
        VkImageDrmFormatModifierExplicitCreateInfoEXT drm{};
        drm.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        drm.drmFormatModifier = frame.modifier;
        drm.drmFormatModifierPlaneCount = 1;
        drm.pPlaneLayouts = &plane;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.pNext = &drm;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &external;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = dmaFormat(frame.format);
        info.extent = {unsigned(frame.width), unsigned(frame.height), 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = importedUsage;
        if (vkCreateImage(img->device, &info, nullptr, &img->image) != VK_SUCCESS)
            throw std::runtime_error("Vulkan could not create the DMA-BUF image");
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(img->device, img->image, &req);
        const auto getFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            vkGetDeviceProcAddr(img->device, "vkGetMemoryFdPropertiesKHR"));
        VkMemoryFdPropertiesKHR fdProperties{};
        fdProperties.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (!getFdProps || getFdProps(img->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                     frame.fd, &fdProperties) != VK_SUCCESS)
            throw std::runtime_error("Vulkan could not query DMA-BUF memory types");
        const auto types = req.memoryTypeBits & fdProperties.memoryTypeBits;
        if (!types || req.size > std::uint64_t(allocation.st_size))
            throw std::runtime_error("DMA-BUF memory size or type is incompatible with the image");
        Fd fd{fcntl(frame.fd, F_DUPFD_CLOEXEC, 0)};
        if (fd.value < 0) throw std::runtime_error("DMA-BUF descriptor duplication failed");
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = img->image;
        VkImportMemoryFdInfoKHR import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        import.pNext = &dedicated;
        import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        import.fd = fd.value;
        VkMemoryAllocateInfo memory{};
        memory.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        memory.pNext = &import;
        memory.allocationSize = req.size;
        memory.memoryTypeIndex = std::countr_zero(types);
        if (vkAllocateMemory(img->device, &memory, nullptr, &img->memory) != VK_SUCCESS)
            throw std::runtime_error("Vulkan DMA-BUF memory import failed");
        fd.value = -1;
        if (vkBindImageMemory(img->device, img->image, img->memory, 0) != VK_SUCCESS)
            throw std::runtime_error("Vulkan DMA-BUF image binding failed");
        pl_vulkan_wrap_params wrap{};
        wrap.image = img->image;
        wrap.format = info.format;
        wrap.width = frame.width;
        wrap.height = frame.height;
        wrap.usage = info.usage;
        img->texture = pl_vulkan_wrap(c.gpu, &wrap);
        if (!img->texture || !img->texture->params.sampleable || !img->texture->params.blit_src)
            throw std::runtime_error("libplacebo could not wrap the imported image");
        found = c.imports.emplace(key, std::move(img)).first;
    }
    pl_tex_params cache = found->second->texture->params;
    cache.blit_src = false;
    cache.blit_dst = true;
    if (!pl_tex_recreate(c.gpu, &c.source, &cache))
        throw std::runtime_error("Vulkan static-source texture allocation failed");
    pl_vulkan_release_params release{};
    release.tex = found->second->texture;
    release.layout = VK_IMAGE_LAYOUT_GENERAL;
    release.qf = VK_QUEUE_FAMILY_FOREIGN_EXT;
    pl_vulkan_release_ex(c.gpu, &release);
    c.imported = found->second.get();
    c.sourceX = frame.cropX;
    c.sourceY = frame.cropY;
    c.sourceInfo = {nullptr, frame.cropWidth ? frame.cropWidth : unsigned(frame.width),
        frame.cropHeight ? frame.cropHeight : unsigned(frame.height), 0, frame.format};
    c.swapChannels = true; // Vulkan exposes the formats in logical RGB order.
}

bool GpuVideo::available() const
{
    return std::ranges::any_of(std::span(impl_->framesInFlight).first(impl_->slotCount),
                               [](const auto& slot) { return !slot.busy; });
}

unsigned GpuVideo::submit(const GpuVideoSettings& settings)
{
    auto& context = *impl_;
    if (!hasSource() || !available() || !validCrtGeometryRaster(settings.raster))
        throw std::runtime_error("source, readback slot or CRT raster unavailable");
    unsigned index = 0;
    while (context.framesInFlight[index].busy) ++index;
    auto& slot = context.framesInFlight[index];
    if (settings.geometry.effective()) context.prepareGeometry(settings);
    slot.cpuIcc = {};
    slot.iccApplied = false;
    slot.width = settings.raster.hActive;
    slot.height = settings.raster.vActive;
    context.colorActive = false;
    if (settings.icc.transform) {
        try {
            if (!context.colorFallback.empty() && context.colorSettings == settings.icc)
                throw std::runtime_error(context.colorFallback);
            context.prepareColor(settings.icc);
            context.colorActive = true;
            context.colorFallback.clear();
        } catch (const std::exception& error) {
            if (!settings.options.fallback || pl_gpu_is_failed(context.gpu)) throw;
            context.colorFallback = error.what();
            context.colorSettings = settings.icc;
            pl_buf_destroy(context.gpu, &context.color);
            slot.cpuIcc = settings.icc;
        }
    } else {
        context.colorFallback.clear();
    }
    const auto resize = resizeFor(context.sourceInfo, settings);
    const auto submittedAt = std::chrono::steady_clock::now();
    slot.timings = {};
    context.scale(resize, settings.options, slot.scaleTimer);
    slot.releaseValue = 0;
    if (context.imported) {
        // AVIR samples the original image. The copy is retained for static
        // rerenders after PipeWire takes its lease back.
        pl_tex_blit_params copy{};
        copy.src = context.imported->texture;
        copy.dst = context.source;
        pl_tex_blit(context.gpu, &copy);
        pl_vulkan_hold_params hold{};
        hold.tex = context.imported->texture;
        hold.layout = VK_IMAGE_LAYOUT_GENERAL;
        hold.qf = VK_QUEUE_FAMILY_FOREIGN_EXT;
        hold.semaphore = {context.releaseSemaphore, ++context.releaseValue};
        if (!pl_vulkan_hold_ex(context.gpu, &hold))
            throw std::runtime_error("Vulkan DMA-BUF ownership release failed");
        slot.releaseValue = context.releaseValue;
        context.imported = nullptr;
    }

    FinishParams layout{settings.raster.hActive, settings.raster.vActive,
        resize.content.x, resize.content.y, resize.content.width, resize.content.height,
        static_cast<int>(settings.framing.rotation), settings.geometry.effective(),
        context.colorActive};
    const auto bytes = settings.raster.fullFrameBytes();
    const auto words = divUp(bytes, 4);
    context.resizeBuffer(context.packed, words*4);
    if (!slot.readback || slot.readback->params.size != words*4) {
        auto next = context.makeBuffer(words*4, nullptr, true);
        pl_buf_destroy(context.gpu, &slot.readback);
        slot.readback = next;
    }
    if (!context.finish) {
        pl_desc desc[] = {
            {"Filtered", PL_DESC_BUF_STORAGE, 0, PL_DESC_ACCESS_READONLY},
            {"Frame", PL_DESC_BUF_STORAGE, 1, PL_DESC_ACCESS_WRITEONLY},
            {"Geometry", PL_DESC_BUF_STORAGE, 2, PL_DESC_ACCESS_READONLY},
            {"Color", PL_DESC_BUF_STORAGE, 3, PL_DESC_ACCESS_READONLY}
        };
        context.finish = context.compile(finishShader, {}, desc, sizeof(layout));
    }
    const auto geometry = layout.geometry ? context.geometry : context.dummy;
    const auto color = layout.color ? context.color : context.dummy;
    pl_desc_binding bindings[4]{};
    bindings[0].object = context.scaled;
    bindings[1].object = context.packed;
    bindings[2].object = geometry;
    bindings[3].object = color;
    context.run(context.finish, bindings, &layout, divUp(words, 3), 64, 0, slot.finishTimer);
    pl_buf_copy(context.gpu, slot.readback, 0, context.packed, 0, words*4);
    pl_gpu_flush(context.gpu);
    if (pl_gpu_is_failed(context.gpu)) throw std::runtime_error("Vulkan submission failed");
    slot.timings.submission = std::chrono::steady_clock::now() - submittedAt;
    slot.size = bytes;
    slot.busy = true;
    return index;
}

std::span<const std::uint8_t> GpuVideo::completed(unsigned index, bool wait)
{
    auto& context = *impl_;
    auto& slot = context.framesInFlight.at(index);
    if (!slot.busy) return {};
    if (pl_gpu_is_failed(context.gpu)) throw std::runtime_error("Vulkan readback failed");
    while (pl_buf_poll(context.gpu, slot.readback, wait ? UINT64_MAX : 0)) {
        if (pl_gpu_is_failed(context.gpu)) throw std::runtime_error("Vulkan readback failed");
        if (!wait) return {};
    }
    if (slot.releaseValue) {
        std::uint64_t released = 0;
        if (vkGetSemaphoreCounterValue(context.context->device, context.releaseSemaphore, &released) != VK_SUCCESS)
            throw std::runtime_error("Vulkan DMA-BUF completion query failed");
        if (released < slot.releaseValue) return {};
    }
    const std::span<const std::uint8_t> pixels(slot.readback->data, slot.size);
    if (!slot.cpuIcc.transform) return pixels;
    if (!slot.iccApplied) {
        slot.corrected.resize(slot.size);
        if (!slot.cpuIcc.transform->apply(pixels, slot.corrected, slot.width, slot.height,
                                          slot.cpuIcc.applyCalibration))
            throw std::runtime_error("CRT-sized CPU ICC fallback failed");
        slot.iccApplied = true;
    }
    return slot.corrected;
}

GpuVideo::Timings GpuVideo::timings(unsigned index)
{
    auto& slot = impl_->framesInFlight.at(index);
    const auto collect = [&](pl_timer timer, std::chrono::nanoseconds& total) {
        if (!timer) return;
        while (const auto elapsed = pl_timer_query(impl_->gpu, timer))
            total += std::chrono::nanoseconds(elapsed);
    };
    collect(slot.scaleTimer, slot.timings.scaling);
    collect(slot.finishTimer, slot.timings.composition);
    return slot.timings;
}

void GpuVideo::release(unsigned index)
{
    timings(index);
    impl_->framesInFlight.at(index).busy = false;
}

bool GpuVideo::cpuResize(const SourceFrame& source, const GpuVideoSettings& settings,
                         std::span<std::uint8_t> output)
{
    if (!validCrtGeometryRaster(settings.raster) || output.size() < settings.raster.fullFrameBytes()) return false;
    const auto resize = resizeFor(source, settings);
    ScalingInput input;
    if (!prepareScalingInput(source, resize.crop, input)) return false;
    const auto& c = resize.config;
    const auto& content = resize.content;
    std::vector<std::uint8_t> resized(std::size_t(c.outWidth) * c.outHeight * 3);
    std::vector<std::uint8_t> crop(std::size_t(c.width) * c.height * 3);
    for (int y = 0; y < c.height; ++y) {
        const auto* row = input.pixels + y * input.stride;
        for (int x = 0; x < c.width; ++x) {
            auto* target = &crop[(std::size_t(y) * c.width + x) * 3];
            target[0] = row[x * input.channels + input.blue];
            target[1] = row[x * input.channels + 1];
            target[2] = row[x * input.channels + input.red];
        }
    }
    avir::CImageResizer<> cpu(8, 8, avirvk::parameters(c.preset));
    avir::CImageResizerVars vars;
    vars.UseSRGBGamma = c.gamma;
    vars.ox = c.offsetX;
    vars.oy = c.offsetY;
    cpu.resizeImage(crop.data(), c.width, c.height, 0, resized.data(), c.outWidth, c.outHeight, 3, 0, &vars);
    const auto visible = visibleContentRect(content, settings.raster);
    std::ranges::fill(output.first(settings.raster.fullFrameBytes()), 0);
    for (int y = visible.y; y < visible.y + visible.height; ++y) {
        for (int x = visible.x; x < visible.x + visible.width; ++x) {
            const auto dx = x - content.x, dy = y - content.y;
            int sx = dx, sy = dy;
            switch (settings.framing.rotation) {
            case Rotation::None: break;
            case Rotation::Clockwise90: sx = dy; sy = content.width-1-dx; break;
            case Rotation::CounterClockwise90: sx = content.height-1-dy; sy = dx; break;
            case Rotation::Flip180: sx = content.width-1-dx; sy = content.height-1-dy; break;
            }
            std::copy_n(&resized[(std::size_t(sy) * c.outWidth + sx) * 3], 3,
                        &output[(std::size_t(y) * settings.raster.hActive + x) * 3]);
        }
    }
    return true;
}

} // namespace mistercast
