"""Compare the CPU header byte for byte against this fork's pre-Vulkan revision."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

BASE = "f29c2e2783d6aeb276c413f45784660f00c13be5"
ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include "subject.h"
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <vector>

template<class In,class Out> void sample(int target, int channels, bool gamma, int mode, bool square) {
    int w=39, h=square ? 39 : 28, dh=square ? target : 29;
    std::vector<In> input(w*h*channels);
    std::vector<Out> out(target*dh*channels);
    uint32_t seed=91;
    for(auto& v:input) {
        seed=1664525*seed+1013904223;
        v=static_cast<In>((seed>>16) / (sizeof(In)==1 ? 256 : 1));
    }
    avir::CImageResizer<> cpu(sizeof(In)*8,sizeof(Out)*8);
    avir::CImageResizerVars vars;
    vars.UseSRGBGamma=gamma;
    vars.ox=.15;
    vars.oy=-.31;
    vars.AlphaIndex=3;
    vars.BuildMode=mode;
    cpu.resizeImage(input.data(),w,h,0,out.data(),target,dh,channels,0,&vars);
    if(std::fwrite(out.data(),sizeof(Out),out.size(),stdout)!=out.size()) std::exit(1);
}
int main() {
    for(int channels=1;channels<=4;++channels)
        for(bool gamma:{false,true})
            for(int target:{17,39,111})
                for(int mode:{-1,0,1})
                    for(bool square:{false,true}) {
                        sample<uint8_t,uint8_t>(target,channels,gamma,mode,square);
                        sample<uint16_t,uint16_t>(target,channels,gamma,mode,square);
                        sample<uint8_t,uint16_t>(target,channels,gamma,mode,square);
                        sample<uint16_t,uint8_t>(target,channels,gamma,mode,square);
                    }
}
'''


def main():
    p=argparse.ArgumentParser()
    p.add_argument("--cxx",default="c++")
    args=p.parse_args()
    original=subprocess.check_output(["git","show",BASE+":avir.h"],cwd=ROOT)
    digests=[]
    with tempfile.TemporaryDirectory() as d:
        tmp=Path(d)
        (tmp/"probe.cpp").write_text(SOURCE)
        for header in (original,(ROOT/"avir.h").read_bytes()):
            (tmp/"subject.h").write_bytes(header)
            subprocess.run([args.cxx,"-O2","-std=c++17",tmp/"probe.cpp","-o",tmp/"probe"],check=True)
            with (tmp/"output").open("wb") as f: subprocess.run([tmp/"probe"],stdout=f,check=True)
            data=(tmp/"output").read_bytes()
            digests.append(hashlib.sha256(data).hexdigest())
    if digests[0]!=digests[1]: raise SystemExit(f"CPU header output changed: {digests}")
    print(f"576 configurations, {len(data)} output bytes, SHA-256 {digests[0]}")

if __name__=="__main__": main()
