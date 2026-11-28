#include "plan.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>

namespace avirvk {
avir::CImageResizerParams parameters(Preset p) {
    switch (p) {
    case Preset::Default: return avir::CImageResizerParamsDef();
    case Preset::LowRinging: return avir::CImageResizerParamsLR();
    case Preset::UltraLowRinging: return avir::CImageResizerParamsULR();
    case Preset::Low: return avir::CImageResizerParamsLow();
    case Preset::High: return avir::CImageResizerParamsHigh();
    case Preset::Ultra: return avir::CImageResizerParamsUltra();
    }
    throw std::invalid_argument("unknown preset");
}
void validate(const Config& c) {
    // Bound signed coordinates in the original header's plan and complexity model.
    for (int n : {c.width, c.height, c.outWidth, c.outHeight})
        if (n < 1 || n > 16384) throw std::invalid_argument("axis outside 1..16384");
    if (c.channels < 1 || c.channels > 4 || (c.bits != 8 && c.bits != 16))
        throw std::invalid_argument("expected 1..4 channels and 8 or 16 bits");
    if (c.alpha != -1 && (c.channels != 4 || (c.alpha != 0 && c.alpha != 3)))
        throw std::invalid_argument("alpha bypass requires four channels and index 0 or 3");
    for (double v : {c.offsetX, c.offsetY})
        if (!std::isfinite(v) || std::abs(v) > 16384) throw std::invalid_argument("invalid offset");
}

using Weights = std::map<int,double>;
static Row compact(const Weights& weights) {
    Row r;
    if (!weights.empty()) {
        r.first = weights.begin()->first;
        r.taps.resize(weights.rbegin()->first - r.first + 1);
        for (auto [i,w] : weights) r.taps[i-r.first] = static_cast<float>(w);
    }
    return r;
}
static Stage compose(const Stage& left, const Stage& right) {
    Stage combined{left.vertical, left.inputLength, {}};
    combined.rows.reserve(right.rows.size());
    std::vector<double> weights(left.inputLength);
    for (const auto& b : right.rows) {
        int first=left.inputLength, end=0;
        for (size_t k=0;k<b.taps.size();++k) {
            if (b.taps[k]==0) continue;
            const Row& a=left.rows.at(b.first+k);
            if (a.taps.empty()) continue;
            first=std::min(first,a.first);
            end=std::max(end,a.first+int(a.taps.size()));
            for (size_t j=0;j<a.taps.size();++j)
                weights[a.first+j]+=double(a.taps[j])*b.taps[k];
        }
        Row row;
        if (end>first) {
            row.first=first;
            row.taps.assign(weights.begin()+first,weights.begin()+end);
            std::fill(weights.begin()+first,weights.begin()+end,0.0);
        }
        combined.rows.push_back(std::move(row));
    }
    return combined;
}
}

namespace avir {
// Keep the CPU header independent of Vulkan and STL containers. All bank and
// position pointers are copied before the next axis reuses their storage.
class VulkanAxisPlanner {
    using Cpu = CImageResizer<>;
    using Step = Cpu::CFilterStep;
    Cpu cpu;
    CImageResizerVars vars;
    Cpu::CFilterSteps steps;
    CDSPFracFilterBankLin<float> bank;
    Step::CRPosBufArray positions;
    CBuffer<char> used;
    int previousMode = -1;
    double previousRatio = 0;

    static avirvk::Stage expand(const Step& s, bool vertical, int prefix, int physical) {
        using namespace avirvk;
        const int r = s.ResampleFactor;
        const int before = s.IsUpsample ? s.OutPrefix : 0;
        const int count = s.OutLen + before + (s.IsUpsample ? s.OutSuffix : 0);
        Stage stage{vertical, physical, {}};
        stage.rows.reserve(count);
        for (int out = 0; out < count; ++out) {
            Weights w;
            // Padding requested from a preceding upsample is real filtered
            // data. Ordinary edges repeat their nearest physical sample.
            auto add = [&](int i, double v) {
                if (v != 0) w[std::clamp(i+prefix, 0, physical-1)] += v;
            };
            if (s.IsUpsample && s.FltOrig.getCapacity()) {
                const int t = out - before;
                if (t % r == 0) add(t/r, 1);
            } else if (s.IsUpsample) {
                const int n = s.Flt.getCapacity();
                for (int k = out % r; k < n; k += r) {
                    int j = (out-k)/r;
                    if (j >= 0 && j < s.InPrefix+s.InLen+s.InSuffix)
                        add(j-s.InPrefix, s.Flt[k]);
                }
                const int p = out - before + s.InPrefix*r;
                const int q = out - (s.InPrefix+s.InLen+s.InSuffix)*r;
                if (p >= 0 && p < s.PrefixDC.getCapacity()) add(0, s.PrefixDC[p]);
                if (q >= 0 && q < s.SuffixDC.getCapacity()) add(s.InLen-1, s.SuffixDC[q]);
            } else if (r) {
                const int center = (out-s.EdgePixelCount)*r;
                for (int k = -s.FltLatency; k <= s.FltLatency; ++k)
                    add(center+k, s.Flt[s.FltLatency+std::abs(k)]);
            } else {
                auto& pos = (*s.RPosBuf)[out];
                const int n = s.FltBank->getFilterLen();
                const bool skip = s.Vars->IsResize2;
                for (int k = 0; k < (skip ? pos.fl : n); k += skip ? 2 : 1) {
                    float tap = pos.ftp[k];
                    if (s.FltBank->getOrder()) tap += pos.x*pos.ftp[n+k];
                    add(pos.SrcOffs/s.Vars->ElCount+k, tap);
                }
            }
            stage.rows.push_back(compact(w));
        }
        return stage;
    }
public:
    explicit VulkanAxisPlanner(const avirvk::Config& c)
        : cpu(c.bits, 0, avirvk::parameters(c.preset)) {
        vars.ElCount = vars.ElCountIO = c.channels;
        vars.fppack = vars.elalign = 1;
        vars.fpalign = fpclass_def<float>::fpalign;
        vars.packmode = 0;
    }
    void axis(std::vector<avirvk::Stage>& plan, int src, int dst, int lines,
              double offset, bool vertical, bool fused, bool retainDecimation) {
        double ratio = double(src)/dst;
        previousMode = cpu.prepareAxis(steps, vars, bank, positions, used, src, dst,
            lines, vertical ? lines : dst, ratio, offset+(ratio-1)*0.5, 1.0,
            previousMode, previousRatio == ratio);
        previousRatio = ratio;
        int prefix = 0, length = src;
        bool startStage = true;
        for (int i = 0; i < steps.getItemCount(); ++i) {
            const auto& s = steps[i];
            auto stage = expand(s, vertical, prefix, length);
            length = static_cast<int>(stage.rows.size());
            prefix = s.IsUpsample ? s.OutPrefix : 0;
            if (fused && !startStage) plan.back() = avirvk::compose(plan.back(), stage);
            else plan.push_back(std::move(stage));
            startStage = retainDecimation && !s.IsUpsample && s.ResampleFactor > 1;
        }
    }
};
}
namespace avirvk {
std::vector<Stage> makePlan(const Config& c, bool fused, bool retainDecimation) {
    validate(c);
    avir::VulkanAxisPlanner planner(c);
    std::vector<Stage> stages;
    planner.axis(stages,c.width,c.outWidth,c.height,c.offsetX,false,fused,retainDecimation);
    planner.axis(stages,c.height,c.outHeight,c.outWidth,c.offsetY,true,fused,retainDecimation);
    return stages;
}
}
