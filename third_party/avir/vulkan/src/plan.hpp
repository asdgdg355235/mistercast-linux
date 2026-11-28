#pragma once
#include "avir_vulkan.hpp"
#include "../avir.h"

namespace avirvk {
struct Row {
    int first = 0;
    std::vector<float> taps;
};
struct Stage {
    bool vertical;
    int inputLength;
    std::vector<Row> rows;
};
avir::CImageResizerParams parameters(Preset);
void validate(const Config&);
std::vector<Stage> makePlan(const Config&, bool fused, bool retainDecimation = false);
}
