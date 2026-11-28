#include "reference.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>

using namespace avirvk;
namespace {
using Clock=std::chrono::steady_clock;
double elapsed(Clock::time_point t) {return std::chrono::duration<double,std::milli>(Clock::now()-t).count();}
int integer(const std::string& s) {
    size_t end;
    int v=std::stoi(s,&end);
    if (end!=s.size()) throw std::invalid_argument("invalid integer: "+s);
    return v;
}
double real(const std::string& s) {
    size_t end;
    double v=std::stod(s,&end);
    if (end!=s.size()) throw std::invalid_argument("invalid number: "+s);
    return v;
}
struct Options {
    Config c{};
    KernelOptions kernels;
    Profiling profiling=Profiling::Aggregate;
    std::string backend, input, output, csv;
    int device=0, group=64, tile=1024, repeat=1, warmup=0;
    bool resident=false, validation=false, image=false;
};
Options parse(int argc,char** argv) {
    if (argc<10) throw std::invalid_argument(
        "usage: avir_vulkan BACKEND IN.raw OUT.raw W H OUT_W OUT_H CHANNELS BITS\n"
        "backends: avir lancir staged fused\n"
        "options: --preset default|lr|ulr|low|high|ultra --gamma --alpha INDEX --ox X --oy Y\n"
        "         --device N --group N --tile N --retain-decimation --separate-pack --image --profile|--no-timestamps --validation --warmup N --repeat N --resident --csv PATH\n"
        "device inventory: avir_vulkan --devices");
    Options o;
    o.backend=argv[1]; o.input=argv[2]; o.output=argv[3];
    o.c={integer(argv[4]),integer(argv[5]),integer(argv[6]),integer(argv[7]),integer(argv[8]),integer(argv[9])};
    const std::map<std::string,Preset> presets{{"default",Preset::Default},{"lr",Preset::LowRinging},
        {"ulr",Preset::UltraLowRinging},{"low",Preset::Low},{"high",Preset::High},{"ultra",Preset::Ultra}};
    for (int i=10;i<argc;++i) {
        std::string arg=argv[i];
        auto value=[&]() -> std::string {if (++i>=argc) throw std::invalid_argument("missing value for "+arg); return argv[i];};
        if (arg=="--gamma") o.c.gamma=true;
        else if (arg=="--retain-decimation") o.kernels.retainDecimation=true;
        else if (arg=="--separate-pack") o.kernels.separatePacking=true;
        else if (arg=="--tile") o.tile=integer(value());
        else if (arg=="--profile") o.profiling=Profiling::Passes;
        else if (arg=="--no-timestamps") o.profiling=Profiling::Off;
        else if (arg=="--image") o.image=true;
        else if (arg=="--resident") o.resident=true;
        else if (arg=="--validation") o.validation=true;
        else if (arg=="--alpha") o.c.alpha=integer(value());
        else if (arg=="--ox") o.c.offsetX=real(value());
        else if (arg=="--oy") o.c.offsetY=real(value());
        else if (arg=="--preset") o.c.preset=presets.at(value());
        else if (arg=="--device") o.device=integer(value());
        else if (arg=="--group") o.group=integer(value());
        else if (arg=="--warmup") o.warmup=integer(value());
        else if (arg=="--repeat") o.repeat=integer(value());
        else if (arg=="--csv") o.csv=value();
        else throw std::invalid_argument("unknown option: "+arg);
    }
    if (o.kernels.retainDecimation && (o.image || o.backend!="fused")) throw std::invalid_argument("--retain-decimation requires fused buffer");
    if (o.image && o.backend!="fused") throw std::invalid_argument("--image requires fused backend");
    validate(o.c);
    if (o.warmup<0 || o.repeat<1 || o.device<0 || o.group<1 || o.tile<1) throw std::invalid_argument("invalid benchmark or device parameter");
    if (o.backend!="fused" && o.backend!="staged" && o.backend!="avir" && o.backend!="lancir")
        throw std::invalid_argument("unknown backend: "+o.backend);
    if (o.resident && (o.backend=="avir" || o.backend=="lancir")) throw std::invalid_argument("resident mode needs Vulkan");
    return o;
}
const char* lancirSimd() {
#if defined(LANCIR_AVX)
    return "AVX";
#elif defined(LANCIR_SSE2)
    return "SSE2";
#elif defined(LANCIR_NEON)
    return "NEON";
#elif defined(LANCIR_WASM)
    return "WASM SIMD128";
#else
    return "scalar";
#endif
}
template<class T> void run(const Options& o) {
    auto c=o.c;
    std::vector<T> in(size_t(c.width)*c.height*c.channels),out(size_t(c.outWidth)*c.outHeight*c.channels);
    const size_t bytes=in.size()*sizeof(T), cap=out.size()*sizeof(T);
    std::ifstream input(o.input,std::ios::binary|std::ios::ate);
    if (!input || input.tellg()!=std::streampos(bytes)) throw std::runtime_error("raw input size does not match geometry");
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(in.data()),bytes)) throw std::runtime_error("input read failed");
    std::unique_ptr<Resizer> gpu;
    std::unique_ptr<avir::CImageResizer<>> cpu;
    std::unique_ptr<avir::CLancIR> lanc;
    std::string name="CPU";
    Memory mem{};
    auto start=Clock::now();
    if (o.backend=="avir") cpu=std::make_unique<avir::CImageResizer<>>(c.bits,0,parameters(c.preset));
    else if (o.backend=="lancir") lanc=std::make_unique<avir::CLancIR>();
    else {
        gpu=std::make_unique<Resizer>(o.device,o.validation,o.group,o.profiling,o.tile);
        gpu->configure(c,o.backend=="fused",o.image ? Intermediate::Image : Intermediate::Buffer,o.kernels);
        mem=gpu->memory(); name=gpu->deviceInfo();
        if (o.resident) gpu->upload(in.data(),bytes);
    }
    double setup=elapsed(start);
    std::ofstream csv;
    if (!o.csv.empty()) {
        csv.exceptions(std::ios::failbit|std::ios::badbit);
        csv.open(o.csv);
        csv<<"iteration,backend,mode,width,height,out_width,out_height,channels,bits,preset,gamma,alpha,offset_x,offset_y,group,storage,device,cpu_reference_threads,compiler,flags,setup_ms,first_resize_ms,total_ms,cpu_ms,upload_ms,shader_ms,readback_ms,submit_wait_ms,allocation_bytes,intermediate_bytes,planning_ms,input_copy_ms,output_copy_ms,pass_ms,plan_stats,tile_pixels,lancir_simd\n";
    }
    std::vector<double> samples;
    Timings last{};
    double firstResize=0;
    for (int i=-o.warmup;i<o.repeat;++i) {
        auto wall=Clock::now();
        auto t=std::clock();
        Timings m{-1,-1,-1,-1,0};
        if (gpu) m=o.resident ? gpu->process() : gpu->resize(in.data(),bytes,out.data(),cap);
        else {
            cpuResize(c,in.data(),out.data(),cpu.get(),lanc.get());
        }
        double latency=elapsed(wall);
        double cpuMs=1000.0*(std::clock()-t)/CLOCKS_PER_SEC;
        if (i==-o.warmup) firstResize=latency;
        if (i<0) continue;
        last=m;
        samples.push_back(latency);
        if (csv.is_open()) csv<<std::setprecision(10)<<i<<','<<o.backend<<','<<(o.resident?"resident":"host")
            <<','<<c.width<<','<<c.height<<','<<c.outWidth<<','<<c.outHeight<<','<<c.channels<<','<<c.bits<<','
            <<int(c.preset)<<','<<c.gamma<<','<<c.alpha<<','<<c.offsetX<<','<<c.offsetY<<','<<o.group<<','<<(o.image?"image":"buffer")<<','
            <<std::quoted(name)<<",1,"<<std::quoted(__VERSION__)<<','<<std::quoted(AVIR_BUILD_FLAGS)<<','
            <<setup<<','<<firstResize<<','<<latency<<','<<cpuMs<<','<<m.uploadMs<<','<<m.shaderMs<<','<<m.readbackMs<<','
            <<m.submitWaitMs<<','<<mem.allocatedBytes<<','<<mem.intermediateBytes<<','
            <<(gpu ? gpu->planningMs() : -1)<<','<<m.inputCopyMs<<','<<m.outputCopyMs<<',';
        if (csv.is_open()) {
            for (size_t j=0;j<m.passes.size();++j) {
                if (j) csv<<'|';
                csv<<m.passes[j].operation<<':'<<m.passes[j].ms;
            }
            csv<<','<<(gpu ? gpu->planStats() : "")<<','<<o.tile<<','<<lancirSimd()<<'\n';
        }
    }
    if (o.resident) gpu->download(out.data(),cap);
    std::ofstream output(o.output,std::ios::binary);
    output.write(reinterpret_cast<const char*>(out.data()),cap);
    output.close();
    if (!output) throw std::runtime_error("output write failed");
    std::sort(samples.begin(),samples.end());
    auto percentile=[&](double p){return samples[size_t(std::ceil(p*samples.size()))-1];};
    double median=(samples[(samples.size()-1)/2]+samples[samples.size()/2])/2;
    std::cout<<name<<"  setup_ms="<<setup<<" first_resize_ms="<<firstResize<<" min_ms="<<samples.front()<<" median_ms="<<median
        <<" p95_ms="<<percentile(.95)<<" p99_ms="<<percentile(.99)<<" max_ms="<<samples.back();
    if (gpu) std::cout<<" last_shader_ms="<<last.shaderMs<<" last_upload_ms="<<last.uploadMs
                      <<" last_readback_ms="<<last.readbackMs<<" last_submit_wait_ms="<<last.submitWaitMs;
    std::cout<<'\n';
}
}
int main(int argc,char** argv) try {
    if (argc==2 && std::string(argv[1])=="--devices") {
        unsigned i=0;
        for (auto& name:Resizer::devices()) std::cout<<i++<<"  "<<name<<'\n';
    } else {
        auto opts=parse(argc,argv);
        if (opts.c.bits==8) run<uint8_t>(opts); else run<uint16_t>(opts);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
