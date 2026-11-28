#include "plan.hpp"
#include <vulkan/vulkan.hpp>
#include "resize_spv.hpp"
#include "image_spv.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace avirvk {
namespace {
using Clock = std::chrono::steady_clock;
using Usage = vk::BufferUsageFlagBits;
using Property = vk::MemoryPropertyFlagBits;
using PipelineStage = vk::PipelineStageFlagBits;
double ms(Clock::time_point start) {
    return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
}
uint32_t word(float f) {
    uint32_t u;
    std::memcpy(&u,&f,4);
    return u;
}
auto key(const Config& c) {
    return std::tie(c.width,c.height,c.outWidth,c.outHeight,c.channels,c.bits,
                    c.preset,c.offsetX,c.offsetY,c.gamma,c.alpha);
}
vk::UniqueInstance instance(bool validation) {
    vk::ApplicationInfo app("avir_compute",1,"AVIR",1,VK_API_VERSION_1_1);
    const char* layer = "VK_LAYER_KHRONOS_validation";
    return vk::createInstanceUnique(vk::InstanceCreateInfo({}, &app,
        validation ? 1u : 0u, validation ? &layer : nullptr));
}
struct Buffer {
    vk::UniqueDeviceMemory memory;
    vk::UniqueBuffer handle;
    vk::DeviceSize bytes = 0, allocation = 0;
    void* mapped = nullptr; // freed implicitly with the memory
};
struct Params {
    uint32_t count, width, srcWidth, channels, bits, gamma, alpha, vertical;
    uint32_t rowBase, weightBase, samples, tiles;
};
struct Pass { uint32_t op; Params p; };
enum Command { Host, Resident, Upload, Download, Commands };
struct Frame {
    Config config{};
    bool fused = false, retainDecimation = false, packRGB = false, hasInput = false, hasOutput = false;
    size_t input = 0, output = 0;
    Buffer hostIn, hostOut, deviceIn, deviceOut, coeff;
    std::array<Buffer,2> scratch;
    Intermediate storage = Intermediate::Buffer;
    vk::UniqueDeviceMemory imageMemory;
    vk::UniqueImage image;
    vk::UniqueImageView view;
    uint64_t imageBytes = 0;
    Memory memory{};
    double planningMs = -1;
    std::string planStats;
    vk::UniqueQueryPool queries;
    uint32_t queryCount = 0;
    std::vector<uint64_t> timestamps;
    vk::UniqueDescriptorPool descriptors;
    std::vector<vk::DescriptorSet> sets;
    std::vector<Pass> passes;
    std::vector<vk::UniqueCommandBuffer> commands;
};
void barrier(vk::CommandBuffer cmd, vk::PipelineStageFlags from, vk::AccessFlags src,
             vk::PipelineStageFlags to, vk::AccessFlags dst) {
    cmd.pipelineBarrier(from,to,{},vk::MemoryBarrier(src,dst),{},{});
}
constexpr auto readWrite = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
}

struct Resizer::Impl {
    vk::UniqueInstance inst;
    vk::PhysicalDevice physical;
    vk::PhysicalDeviceProperties props;
    uint32_t family = 0, timeBits = 0, group, tilePixels;
    vk::UniqueDevice device;
    vk::Queue queue;
    vk::UniqueCommandPool pool;
    vk::UniqueDescriptorSetLayout setLayout;
    vk::UniquePipelineLayout pipelineLayout;
    std::array<vk::UniqueShaderModule,2> shaders;
    std::array<std::array<vk::UniquePipeline,8>,2> pipelines;
    bool supportsImage=false;
    Profiling profiling;
    vk::UniqueFence fence;
    std::unique_ptr<Frame> frame;
    std::unique_ptr<Frame> previous;

    Impl(unsigned index, bool validation, unsigned wg, Profiling prof, unsigned tile) : inst(instance(validation)), group(wg), tilePixels(tile), profiling(prof) {
        const auto devices = inst->enumeratePhysicalDevices();
        if (index >= devices.size()) throw std::invalid_argument("Vulkan device index out of range");
        physical = devices[index];
        props = physical.getProperties();
        if (props.apiVersion < VK_API_VERSION_1_1) throw std::runtime_error("Vulkan 1.1 required");
        if (!tilePixels || tilePixels>props.limits.maxComputeSharedMemorySize/16)
            throw std::invalid_argument("tile exceeds device shared memory");
        if (!group || group > props.limits.maxComputeWorkGroupInvocations ||
            group > props.limits.maxComputeWorkGroupSize[0]) throw std::invalid_argument("unsupported workgroup size");
        auto families = physical.getQueueFamilyProperties();
        while (family < families.size() && !(families[family].queueFlags & vk::QueueFlagBits::eCompute)) ++family;
        if (family == families.size()) throw std::runtime_error("device has no compute queue");
        timeBits = families[family].timestampValidBits;
        float priority = 1;
        vk::DeviceQueueCreateInfo qc({},family,1,&priority);
        device = physical.createDeviceUnique(vk::DeviceCreateInfo({},qc));
        queue = device->getQueue(family,0);
        pool = device->createCommandPoolUnique(vk::CommandPoolCreateInfo({},family));
        std::array<vk::DescriptorSetLayoutBinding,4> bindings;
        for (uint32_t i=0; i<3; ++i) bindings[i] = vk::DescriptorSetLayoutBinding(
            i,vk::DescriptorType::eStorageBuffer,1,vk::ShaderStageFlagBits::eCompute);
        bindings[3]=vk::DescriptorSetLayoutBinding(3,vk::DescriptorType::eStorageImage,1,vk::ShaderStageFlagBits::eCompute);
        setLayout = device->createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo({},bindings));
        vk::PushConstantRange range(vk::ShaderStageFlagBits::eCompute,0,sizeof(Params));
        pipelineLayout = device->createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo({},*setLayout,range));
        shaders[0]=device->createShaderModuleUnique(vk::ShaderModuleCreateInfo({},sizeof(resizeCode),resizeCode));
        shaders[1]=device->createShaderModuleUnique(vk::ShaderModuleCreateInfo({},sizeof(imageCode),imageCode));
        const auto features=physical.getFormatProperties(vk::Format::eR32G32B32A32Sfloat).optimalTilingFeatures;
        supportsImage=bool(features & vk::FormatFeatureFlagBits::eStorageImage);
        fence = device->createFenceUnique({});
    }
    vk::Pipeline pipeline(uint32_t operation, bool image) {
        auto& cached=pipelines[image][operation];
        if (!cached) {
            std::array<vk::SpecializationMapEntry,3> entries{{{0,0,4},{1,4,4},{2,8,4}}};
            uint32_t data[]{group,operation,tilePixels};
            vk::SpecializationInfo spec(entries.size(),entries.data(),sizeof(data),data);
            vk::PipelineShaderStageCreateInfo stage({},vk::ShaderStageFlagBits::eCompute,*shaders[image],"main",&spec);
            cached=device->createComputePipelineUnique({},vk::ComputePipelineCreateInfo({},stage,*pipelineLayout)).value;
        }
        return *cached;
    }
    Buffer buffer(vk::DeviceSize bytes, vk::BufferUsageFlags usage, bool host) {
        Buffer b;
        b.bytes = (bytes+3)&~vk::DeviceSize(3);
        if ((usage & Usage::eStorageBuffer) && b.bytes > props.limits.maxStorageBufferRange)
            throw std::length_error("buffer exceeds device maxStorageBufferRange");
        b.handle = device->createBufferUnique(vk::BufferCreateInfo({},b.bytes,usage));
        auto req = device->getBufferMemoryRequirements(*b.handle);
        auto types = physical.getMemoryProperties();
        vk::MemoryPropertyFlags required = host ? Property::eHostVisible | Property::eHostCoherent : Property::eDeviceLocal;
        uint32_t i = 0;
        while (i < types.memoryTypeCount && (!(req.memoryTypeBits & (1u<<i)) ||
            (types.memoryTypes[i].propertyFlags & required) != required)) ++i;
        if (i == types.memoryTypeCount) throw std::runtime_error("required Vulkan memory type unavailable");
        b.allocation = req.size;
        b.memory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(req.size,i));
        device->bindBufferMemory(*b.handle,*b.memory,0);
        if (host) b.mapped = device->mapMemory(*b.memory,0,b.bytes);
        return b;
    }
    void submit(vk::CommandBuffer cmd) {
        device->resetFences(*fence);
        auto info = vk::SubmitInfo();
        info.setCommandBuffers(cmd);
        queue.submit(info,*fence);
        if (device->waitForFences(*fence,true,UINT64_MAX) != vk::Result::eSuccess)
            throw std::runtime_error("Vulkan fence wait failed");
    }
    auto commands(unsigned count) {
        return device->allocateCommandBuffersUnique(vk::CommandBufferAllocateInfo(*pool,vk::CommandBufferLevel::ePrimary,count));
    }
    static void copy(vk::CommandBuffer cmd,const Buffer& from,const Buffer& to) {
        cmd.copyBuffer(*from.handle,*to.handle,vk::BufferCopy(0,0,from.bytes));
    }
    void configure(const Config& c, bool fused, Intermediate storage, KernelOptions kernels) {
        const bool retainDecimation=kernels.retainDecimation;
        const bool packRGB=fused && !kernels.separatePacking && c.channels==3 && c.bits==8 && !c.gamma;
        const bool useImage=storage==Intermediate::Image;
        if (retainDecimation && (!fused || useImage)) throw std::invalid_argument("retaining decimation requires fused buffer mode");
        if (useImage && (!fused || !supportsImage)) throw std::invalid_argument("RGBA32F storage image requires fused mode and format support");
        auto matches=[&](const std::unique_ptr<Frame>& candidate) {
            return candidate && key(candidate->config)==key(c) &&
                candidate->packRGB==packRGB && candidate->retainDecimation==retainDecimation && candidate->fused==fused && candidate->storage==storage;
        };
        if (matches(frame)) return;
        if (matches(previous)) {
            frame.swap(previous);
            frame->hasInput=frame->hasOutput=false;
            return;
        }
        auto planStart=Clock::now();
        auto stages = makePlan(c,fused,retainDecimation);
        double planMs=ms(planStart);
        previous.reset();
        auto next = std::make_unique<Frame>();
        Frame& f = *next;
        f.planningMs=planMs;
        std::ostringstream stats;
        f.config=c;
        f.fused=fused;
        f.retainDecimation=retainDecimation;
        f.storage=storage;
        uint32_t samples=c.width*c.height*uint32_t(c.channels);
        f.input=size_t(samples)*(c.bits/8);
        f.output=size_t(c.outWidth)*c.outHeight*c.channels*(c.bits/8);
        f.hostIn=buffer(f.input,Usage::eTransferSrc,true);
        f.hostOut=buffer(f.output,Usage::eTransferDst,true);
        f.deviceIn=buffer(f.input,Usage::eStorageBuffer|Usage::eTransferDst,false);
        f.deviceOut=buffer(f.output,Usage::eStorageBuffer|Usage::eTransferSrc,false);
        std::vector<uint32_t> table;
        if (c.gamma) {
            unsigned n=1u<<c.bits;
            for (unsigned i=0;i<n;++i) {
                float v=c.bits==8 ? avir::convertSRGB2Lin(uint8_t(i),1.0f/255)
                                  : avir::convertSRGB2Lin(uint16_t(i),1.0f/65535);
                table.push_back(word(v));
            }
        }
        Params p{samples,uint32_t(c.width),uint32_t(c.width),uint32_t(c.channels),
                 uint32_t(c.bits),uint32_t(c.gamma),uint32_t(c.alpha),0,0,0,samples,0};
        f.packRGB=packRGB;
        if (!fused) f.passes.push_back({0,p});
        size_t peak[2]={fused ? 4 : size_t(samples)*4,4};
        int w=c.width,h=c.height;
        for (auto& stage:stages) {
            p.srcWidth=w;
            if (stage.vertical) h=stage.rows.size();
            else w=stage.rows.size();
            p.width=w;
            p.count=uint32_t(w)*h*c.channels;
            p.vertical=stage.vertical;
            p.rowBase=table.size();
            p.weightBase=p.rowBase+3*stage.rows.size();
            table.resize(p.weightBase);
            uint32_t k=p.rowBase;
            for (const Row& row:stage.rows) {
                table[k++]=row.first;
                table[k++]=table.size()-p.weightBase;
                table[k++]=row.taps.size();
                for (float v:row.taps) table.push_back(word(v));
            }
            size_t slot=f.passes.size()%2;
            // First pass unpacks, last pass writes interleaved channels. Retained
            // internal decimators and their successors exchange vec4 pixels.
            uint32_t op=1;
            if (fused) {
                op=5;
                if (f.passes.empty()) op=3;
                else if (&stage==&stages.back()) op=packRGB ? 6 : 4;
            }
            const unsigned lanes=(op==3 || op==5) ? 4 : c.channels;
            const size_t bytes=size_t(w)*h*lanes*sizeof(float);
            uint64_t fallback=0;
            if (op==3) {
                p.tiles=table.size();
                for (size_t x=0;x<stage.rows.size();x+=group) {
                    int low=stage.inputLength, high=0;
                    for (size_t j=x;j<std::min(x+group,stage.rows.size());++j) {
                        const auto& row=stage.rows[j];
                        if (row.taps.empty()) continue;
                        low=std::min(low,row.first);
                        high=std::max(high,row.first+int(row.taps.size()));
                    }
                    if (high-low>int(tilePixels)) fallback+=h;
                    table.push_back(low);
                    table.push_back(std::max(high-low,0));
                }
            }
            if (profiling==Profiling::Passes) {
                uint64_t taps=0;
                size_t maxTaps=0;
                for (const auto& row:stage.rows) {
                    taps+=row.taps.size();
                    maxTaps=std::max(maxTaps,row.taps.size());
                }
                if (stats.tellp()>0) stats << '|';
                stats << (stage.vertical ? 'V' : 'H') << ':' << stage.inputLength << '>' << stage.rows.size()
                      << ':' << maxTaps << ':' << taps*4 << ':' << taps*(stage.vertical ? w : h)
                      << ':' << fallback << ':' << (op==6 ? ((f.output+3)/4)*4 : bytes);
            }
            if (fused) p.count=uint32_t(w)*h;
            if (op==6) {
                p.samples=p.count*c.channels;
                p.count=(p.count+3)/4;
            }
            if (op!=6 && !(op==3 && useImage)) peak[slot]=std::max(peak[slot],bytes);
            f.passes.push_back({op,p});
        }
        p.samples=uint32_t(w)*h*c.channels;
        p.count=(f.output+3)/4;
        if (!packRGB) f.passes.push_back({2,p});
        for (unsigned i=0;i<2;++i) f.scratch[i]=buffer(peak[i],Usage::eStorageBuffer,false);
        f.coeff=buffer(table.size()*4,Usage::eStorageBuffer|Usage::eTransferDst,false);
        if (useImage) {
            const vk::Format format=vk::Format::eR32G32B32A32Sfloat;
            f.image=device->createImageUnique(vk::ImageCreateInfo({},vk::ImageType::e2D,format,
                vk::Extent3D(c.outWidth,c.height,1),1,1,vk::SampleCountFlagBits::e1,
                vk::ImageTiling::eOptimal,vk::ImageUsageFlagBits::eStorage));
            auto req=device->getImageMemoryRequirements(*f.image);
            auto types=physical.getMemoryProperties();
            uint32_t i=0;
            while (i<types.memoryTypeCount && (!(req.memoryTypeBits & (1u<<i)) ||
                !(types.memoryTypes[i].propertyFlags & Property::eDeviceLocal))) ++i;
            if (i==types.memoryTypeCount) throw std::runtime_error("no device-local image memory");
            f.imageMemory=device->allocateMemoryUnique(vk::MemoryAllocateInfo(req.size,i));
            device->bindImageMemory(*f.image,*f.imageMemory,0);
            f.view=device->createImageViewUnique(vk::ImageViewCreateInfo({},*f.image,vk::ImageViewType::e2D,
                format,{},vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor,0,1,0,1)));
            f.imageBytes=req.size;
        }
        auto staging=buffer(table.size()*4,Usage::eTransferSrc,true);
        std::memcpy(staging.mapped,table.data(),table.size()*4);
        auto init=commands(1);
        (*init[0]).begin(vk::CommandBufferBeginInfo{});
        if (useImage) {
            vk::ImageMemoryBarrier transition({},vk::AccessFlagBits::eShaderWrite,
                vk::ImageLayout::eUndefined,vk::ImageLayout::eGeneral,VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED,*f.image,{vk::ImageAspectFlagBits::eColor,0,1,0,1});
            init[0]->pipelineBarrier(PipelineStage::eTopOfPipe,PipelineStage::eComputeShader,{},{},{},transition);
        }
        copy(*init[0],staging,f.coeff);
        (*init[0]).end();
        submit(*init[0]);
        f.memory.intermediateBytes=f.scratch[0].allocation+f.scratch[1].allocation+f.imageBytes;
        f.memory.allocatedBytes=f.memory.intermediateBytes+f.coeff.allocation+
            f.hostIn.allocation+f.hostOut.allocation+f.deviceIn.allocation+f.deviceOut.allocation;
        uint32_t n=f.passes.size();
        std::array<vk::DescriptorPoolSize,2> size{{{vk::DescriptorType::eStorageBuffer,n*3},
            {vk::DescriptorType::eStorageImage,n}}};
        f.descriptors=device->createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo({},n,size));
        std::vector<vk::DescriptorSetLayout> layouts(n,*setLayout);
        f.sets=device->allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*f.descriptors,layouts));
        for (uint32_t i=0;i<n;++i) {
            if (useImage) {
                vk::DescriptorImageInfo info({},*f.view,vk::ImageLayout::eGeneral);
                device->updateDescriptorSets(vk::WriteDescriptorSet(f.sets[i],3,0,1,vk::DescriptorType::eStorageImage,&info),{});
            }
            const Buffer& in=i ? f.scratch[(i-1)%2] : f.deviceIn;
            const Buffer& out=i+1==n ? f.deviceOut : f.scratch[i%2];
            std::array<vk::DescriptorBufferInfo,3> infos{{{*in.handle,0,in.bytes},
                {*out.handle,0,out.bytes},{*f.coeff.handle,0,f.coeff.bytes}}};
            for (uint32_t j=0;j<3;++j) device->updateDescriptorSets(
                vk::WriteDescriptorSet(f.sets[i],j,0,1,vk::DescriptorType::eStorageBuffer,nullptr,&infos[j]),{});
        }
        f.planStats=stats.str();
        if (timeBits && profiling!=Profiling::Off) {
            f.queryCount=profiling==Profiling::Passes ? n+3 : 4;
            f.timestamps.resize(f.queryCount);
            f.queries=device->createQueryPoolUnique(vk::QueryPoolCreateInfo({},vk::QueryType::eTimestamp,f.queryCount));
        }
        f.commands=commands(Commands);
        for (int mode=0;mode<Commands;++mode) record(f,Command(mode));
        previous=std::move(frame);
        frame=std::move(next);
    }
    void record(Frame& f, Command mode) {
        auto cmd=*f.commands[mode];
        cmd.begin(vk::CommandBufferBeginInfo{});
        barrier(cmd,PipelineStage::eAllCommands,readWrite,PipelineStage::eAllCommands,readWrite);
        bool run=mode==Host || mode==Resident;
        auto stamp=[&](uint32_t i, PipelineStage stage) {
            if (f.queries && run) cmd.writeTimestamp(stage,*f.queries,i);
        };
        if (f.queries && run) cmd.resetQueryPool(*f.queries,0,f.queryCount);
        stamp(0,PipelineStage::eTopOfPipe);
        if (mode==Host || mode==Upload) {
            copy(cmd,f.hostIn,f.deviceIn);
            barrier(cmd,PipelineStage::eTransfer,vk::AccessFlagBits::eTransferWrite,
                    PipelineStage::eComputeShader,vk::AccessFlagBits::eShaderRead);
        }
        stamp(1,PipelineStage::eBottomOfPipe);
        if (f.queries && run) barrier(cmd,PipelineStage::eBottomOfPipe,{},PipelineStage::eComputeShader,{});
        if (run) {
            for (size_t i=0;i<f.passes.size();++i) {
                auto& pass=f.passes[i];
                const bool usesImage=f.image && pass.op>=3;
                uint32_t operation=pass.op;
                if (operation==3 && f.config.bits==8 && f.config.channels==3 && !f.config.gamma)
                    operation=7;
                cmd.bindPipeline(vk::PipelineBindPoint::eCompute,pipeline(operation,usesImage));
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute,*pipelineLayout,0,f.sets[i],{});
                cmd.pushConstants(*pipelineLayout,vk::ShaderStageFlagBits::eCompute,0,sizeof(Params),&pass.p);
                uint32_t blocks=(pass.p.count-1)/group+1;
                uint32_t gx=std::min(blocks,props.limits.maxComputeWorkGroupCount[0]);
                uint32_t gy=(blocks-1)/gx+1;
                if (pass.op==3) {
                    gx=(pass.p.width-1)/group+1;
                    gy=pass.p.count/pass.p.width;
                }
                if (gy>props.limits.maxComputeWorkGroupCount[1]) throw std::length_error("dispatch too large");
                cmd.dispatch(gx,gy,1);
                if (profiling==Profiling::Passes && f.queries && i+1<f.passes.size()) {
                    stamp(uint32_t(i+2),PipelineStage::eBottomOfPipe);
                    barrier(cmd,PipelineStage::eBottomOfPipe,{},PipelineStage::eComputeShader,{});
                }
                if (i+1<f.passes.size()) barrier(cmd,PipelineStage::eComputeShader,vk::AccessFlagBits::eShaderWrite,
                        PipelineStage::eComputeShader,vk::AccessFlagBits::eShaderRead);
            }
        }
        if (f.queries) stamp(f.queryCount-2,PipelineStage::eBottomOfPipe);
        if (f.queries && mode==Host) barrier(cmd,PipelineStage::eBottomOfPipe,{},PipelineStage::eTransfer,{});
        if (mode==Host || mode==Download) {
            barrier(cmd,PipelineStage::eComputeShader,vk::AccessFlagBits::eShaderWrite,
                    PipelineStage::eTransfer,vk::AccessFlagBits::eTransferRead);
            copy(cmd,f.deviceOut,f.hostOut);
            barrier(cmd,PipelineStage::eTransfer,vk::AccessFlagBits::eTransferWrite,
                    PipelineStage::eHost,vk::AccessFlagBits::eHostRead);
        }
        if (f.queries) stamp(f.queryCount-1,PipelineStage::eBottomOfPipe);
        cmd.end();
    }
    Frame& ready() const {
        if (!frame) throw std::logic_error("configure the resizer first");
        return *frame;
    }
    Timings run(Command mode,const void* src,size_t bytes,void* dst,size_t capacity) {
        Frame& f=ready();
        auto start=Clock::now();
        bool input=mode==Host || mode==Upload, output=mode==Host || mode==Download;
        if (input && (!src || bytes!=f.input)) throw std::invalid_argument("incorrect input size");
        if (output && (!dst || capacity<f.output)) throw std::invalid_argument("insufficient output capacity");
        if (mode==Resident && !f.hasInput) throw std::logic_error("upload input before processing");
        if (mode==Download && !f.hasOutput) throw std::logic_error("process input before downloading");
        Timings t{-1,-1,-1,0,0};
        auto copyStart=profiling==Profiling::Passes ? Clock::now() : Clock::time_point{};
        if (input) {
            std::memcpy(f.hostIn.mapped,src,f.input);
            std::memset(static_cast<char*>(f.hostIn.mapped)+f.input,0,f.hostIn.bytes-f.input);
            if (profiling==Profiling::Passes) t.inputCopyMs=ms(copyStart);
        }
        auto submitStart=Clock::now();
        submit(*f.commands[mode]);
        t.submitWaitMs=ms(submitStart);
        if (output) {
            if (profiling==Profiling::Passes) copyStart=Clock::now();
            std::memcpy(dst,f.hostOut.mapped,f.output);
            if (profiling==Profiling::Passes) t.outputCopyMs=ms(copyStart);
        }
        if (input) f.hasInput=true;
        if (mode==Upload) f.hasOutput=false;
        if (mode==Host || mode==Resident) {
            f.hasOutput=true;
            if (f.queries) {
                auto& values=f.timestamps;
                auto result=device->getQueryPoolResults(*f.queries,0,f.queryCount,values.size()*8,values.data(),8,vk::QueryResultFlagBits::e64);
                if (result!=vk::Result::eSuccess) throw std::runtime_error("timestamp query incomplete");
                uint64_t mask=UINT64_MAX>>(64-timeBits);
                auto delta=[&](size_t a,size_t b) {return ((values[b]-values[a])&mask)*double(props.limits.timestampPeriod)/1e6;};
                t.uploadMs=mode==Host ? delta(0,1) : 0;
                t.shaderMs=delta(1,f.queryCount-2);
                if (profiling==Profiling::Passes) {
                    for (size_t i=0;i<f.passes.size();++i) {
                        const Pass& pass=f.passes[i];
                        const char* label=pass.op==6 ? "vertical_pack" : pass.op==0 ? "unpack" : pass.op==2 ? "pack" :
                            pass.p.vertical ? "vertical" : "horizontal";
                        t.passes.push_back({label,delta(i+1,i+2)});
                    }
                }
                t.readbackMs=mode==Host ? delta(f.queryCount-2,f.queryCount-1) : 0;
            }
        }
        t.totalMs=ms(start);
        return t;
    }
};
std::vector<std::string> Resizer::devices() {
    auto inst=instance(false);
    std::vector<std::string> names;
    for (auto d:inst->enumeratePhysicalDevices()) names.emplace_back(d.getProperties().deviceName.data());
    return names;
}
Resizer::Resizer(unsigned i,bool v,unsigned group,Profiling prof,unsigned tile):impl(std::make_unique<Impl>(i,v,group,prof,tile)) {}
Resizer::~Resizer()=default;
void Resizer::configure(const Config& c,bool fused,Intermediate storage, KernelOptions kernels) { impl->configure(c,fused,storage,kernels); }
size_t Resizer::inputBytes() const {return impl->ready().input;}
size_t Resizer::outputBytes() const {return impl->ready().output;}
double Resizer::planningMs() const {return impl->ready().planningMs;}
std::string Resizer::planStats() const {return impl->ready().planStats;}
Memory Resizer::memory() const {
    Memory m=impl->ready().memory;
    if (impl->previous) {
        m.allocatedBytes+=impl->previous->memory.allocatedBytes;
        m.intermediateBytes+=impl->previous->memory.intermediateBytes;
    }
    return m;
}
std::string Resizer::deviceInfo() const {
    auto& p=impl->props;
    std::ostringstream s;
    s<<p.deviceName.data()<<" driver="<<p.driverVersion<<" Vulkan="<<VK_VERSION_MAJOR(p.apiVersion)<<"."
     <<VK_VERSION_MINOR(p.apiVersion)<<"."<<VK_VERSION_PATCH(p.apiVersion)<<" type="<<vk::to_string(p.deviceType);
    return s.str();
}
Timings Resizer::resize(const void* src,size_t bytes,void* dst,size_t cap) {return impl->run(Host,src,bytes,dst,cap);}
void Resizer::upload(const void* src,size_t bytes) {impl->run(Upload,src,bytes,nullptr,0);}
Timings Resizer::process() {return impl->run(Resident,nullptr,0,nullptr,0);}
void Resizer::download(void* dst,size_t cap) {impl->run(Download,nullptr,0,dst,cap);}
}
