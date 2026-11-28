#pragma once
#include "plan.hpp"
#include <stdexcept>
#include "../lancir.h"

namespace avirvk {
// Reuse each CPU resizer across all iterations, as a normal caller would.
template<class T>
void cpuResize(const Config& c, const T* in, T* out, avir::CImageResizer<>* avirCPU,
               avir::CLancIR* lancir = nullptr) {
    if (lancir) {
        if (c.gamma || c.preset!=Preset::Default)
            throw std::invalid_argument("LANCIR supports neither AVIR presets nor gamma");
        avir::CLancIRParams vars(0,0,0,0,c.offsetX,c.offsetY);
        if (lancir->resizeImage(in,c.width,c.height,out,c.outWidth,c.outHeight,c.channels,&vars)!=c.outHeight)
            throw std::runtime_error("LANCIR rejected resize");
    } else {
        avir::CImageResizerVars vars;
        vars.UseSRGBGamma=c.gamma;
        vars.AlphaIndex=c.alpha;
        vars.ox=c.offsetX;
        vars.oy=c.offsetY;
        avirCPU->resizeImage(in,c.width,c.height,0,out,c.outWidth,c.outHeight,c.channels,0,&vars);
    }
}
}
