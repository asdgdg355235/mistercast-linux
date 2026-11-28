#include "reference.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <vector>

using namespace avirvk;
namespace {
void require(bool value,const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class Fn>
void mustThrow(Fn fn) {
    try { fn(); } catch (const std::logic_error&) { return; }
    throw std::runtime_error("invalid operation accepted");
}
}
int main(int argc,char** argv) try {
    unsigned device=argc>1 ? std::stoul(argv[1]) : 0;
    Resizer gpu(device,argc>2);
    mustThrow([&]{gpu.process();});
    Config c{37,29,17,11,4,8};
    c.gamma=true;
    c.alpha=3;
    gpu.configure(c);
    std::vector<uint8_t> input(gpu.inputBytes()), out(gpu.outputBytes()), ref(out.size()), previous;
    mustThrow([&]{gpu.process();});
    mustThrow([&]{gpu.download(out.data(),out.size());});
    mustThrow([&]{gpu.upload(input.data(),input.size()-1);});
    avir::CImageResizer<> cpu(8);
    for (unsigned t=0;t<6;++t) {
        for (size_t i=0;i<input.size();++i) input[i]=uint8_t((i*13+t*37)^(i>>5));
        cpuResize(c,input.data(),ref.data(),&cpu);
        gpu.upload(input.data(),input.size());
        mustThrow([&]{gpu.download(out.data(),out.size());});
        gpu.process();
        gpu.download(out.data(),out.size());
        for (size_t i=0;i<out.size();++i)
            require(std::abs(int(out[i])-int(ref[i]))<=1,"resident result differs from CPU");
        previous=out;
        gpu.configure(c); // cache hit must preserve the uploaded frame
        gpu.process();
        gpu.download(out.data(),out.size());
        require(out==previous,"repeated frame changed");
        gpu.resize(input.data(),input.size(),out.data(),out.size());
        require(out==previous,"host and resident paths disagree");
    }
    auto bad=c; bad.width=0;
    mustThrow([&]{gpu.configure(bad);});
    gpu.process();
    gpu.download(out.data(),out.size());
    require(out==previous,"failed reconfiguration destroyed previous frame");
    c.offsetX=.75;
    gpu.configure(c);
    mustThrow([&]{gpu.process();});
    mustThrow([&]{gpu.resize(input.data(),input.size(),out.data(),out.size()-1);});
    c.offsetX=0;
    gpu.configure(c);
    mustThrow([&]{gpu.process();}); // cached buffers must not expose stale frames
    gpu.resize(input.data(),input.size(),out.data(),out.size());
    require(out==previous,"restored plan changed output");
    // Exercise the query pool of each cached frame, including plans with a
    // different number of passes. Readbacks must agree for all tile spans.
    Resizer profiled(device,argc>2,32,Profiling::Passes,128);
    Config rgb{409,121,31,11,3,8};
    KernelOptions split;
    split.retainDecimation=true;
    profiled.configure(rgb,true,Intermediate::Buffer,split);
    input.resize(profiled.inputBytes());
    for (size_t i=0;i<input.size();++i) input[i]=uint8_t(i*23+(i>>3));
    out.resize(profiled.outputBytes());
    auto timing=profiled.resize(input.data(),input.size(),out.data(),out.size());
    require(timing.inputCopyMs>=0 && timing.outputCopyMs>=0,"missing host copy intervals");
    if (timing.shaderMs>=0) {
        require(timing.passes.size()>2,"missing selective FIR timestamps");
        double sum=0;
        for (auto pass:timing.passes) sum+=pass.ms;
        require(std::abs(sum-timing.shaderMs)<1e-6,"pass intervals disagree with shader duration");
    }
    previous=out;
    split.separatePacking=true;
    profiled.configure(rgb,true,Intermediate::Buffer,split);
    profiled.resize(input.data(),input.size(),out.data(),out.size());
    require(out==previous,"packed and separate RGB8 writes differ");
    split.separatePacking=false;
    profiled.configure(rgb,true,Intermediate::Buffer,split);
    mustThrow([&]{profiled.process();});
    profiled.resize(input.data(),input.size(),out.data(),out.size());
    require(out==previous,"cached selective frame differs");
    Resizer unprofiled(device,argc>2,32,Profiling::Off,128);
    unprofiled.configure(rgb,true,Intermediate::Buffer,split);
    timing=unprofiled.resize(input.data(),input.size(),out.data(),out.size());
    require(timing.shaderMs<0 && timing.passes.empty() && out==previous,"query-free result differs");
    return 0;
} catch(const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
