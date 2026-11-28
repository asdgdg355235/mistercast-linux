"""Measure end-to-end integer image response, including conversion to code values."""
import argparse
import csv
from pathlib import Path
import tempfile
import numpy as np
from PIL import Image, ImageDraw
from workloads import image, resize


def db(ratio):
    return 20*np.log10(ratio) if ratio>0 else float("-inf")


def ac(a):
    a=a.astype(float)
    return np.sqrt(np.mean((a-a.mean())**2))


def main():
    p=argparse.ArgumentParser()
    p.add_argument("exe",type=Path)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--device",default="0")
    args=p.parse_args()
    args.output.mkdir(exist_ok=True,parents=True)
    records=[]
    with tempfile.TemporaryDirectory() as d:
        root=Path(d)
        def run(be,src,w,h):
            opts=["--device",args.device] if be=="fused" else []
            return resize(args.exe,root,be,src,w,h,opts)
        for be in ("avir","fused","lancir"):
            for dw in (320,720,1536):
                w,h=1024,8
                for nyquist in (.03,.12,.28,.31,.4,.5,.65,.73,.85,.97):
                    x=np.arange(w)
                    band=np.uint16(np.rint(32768+24000*np.cos(np.pi*nyquist*x)))
                    src=np.tile(band[None,:,None],(h,1,1))
                    out=run(be,src,dw,h)
                    # Ignore FIR boundary transients, as in other/frtest.cpp.
                    inp=src[0,32:-32,0]
                    gain=db(ac(out[0,32:-32,0])/ac(inp))
                    back=run(be,out,w,h)[0,32:-32,0].astype(float)
                    err=np.sqrt(np.mean((back-inp)**2))
                    records.append((be,f"{w}-{dw}","sine",nyquist,"gain_db",gain))
                    records.append((be,f"{w}-{dw}","sine",nyquist,"roundtrip_rmse_codes",err))
            for pattern in ("step","diagonal","ramp"):
                w,h,dw,dh=641,197,293,91
                y,x=np.ogrid[:h,:w]
                if pattern=="step": a=np.where(x>=w//2,49152,16384)+0*y
                elif pattern=="diagonal": a=32768+24000*np.cos(np.pi*(.78*x+.71*y))
                else: a=np.broadcast_to(4096+56000*x/(w-1),(h,w))
                src=np.uint16(np.rint(a))[:,:,None]
                out=run(be,src,dw,dh)[:,:,0]
                if pattern=="step":
                    metrics={"overshoot_pct":100*(float(out.max())-49152)/32768,
                             "undershoot_pct":100*(16384-float(out.min()))/32768}
                elif pattern=="diagonal":
                    metrics={"residual_alias_db":db(ac(out[16:-16,32:-32])/ac(src))}
                else:
                    row=out[dh//2].astype(float)
                    ideal=4096+56000*((np.arange(dw)+.5)*w/dw-.5)/(w-1)
                    metrics={"unique_levels":np.unique(row).size,
                             "interior_ramp_rmse_codes":np.sqrt(np.mean((row[20:-20]-ideal[20:-20])**2))}
                for key,value in metrics.items(): records.append((be,f"{w}x{h}-{dw}x{dh}",pattern,"",key,value))
        panels=[]
        for pattern in ("grace-hopper","desktop","zone","text"):
            src=image(pattern,341,193)
            imgs=[]
            for be in ("avir","fused","lancir"):
                a=run(be,src,157,89)
                imgs.append(a)
            # Rightmost panel is the absolute AVIR/GPU difference amplified 64x.
            imgs.append(np.minimum(255,64*np.abs(imgs[0].astype(int)-imgs[1])).astype(np.uint8))
            panels.append(np.concatenate(imgs,axis=1))
        canvas=Image.new("RGB",(628,20+4*89),"white")
        draw=ImageDraw.Draw(canvas)
        for j,title in enumerate(["CPU AVIR","Vulkan AVIR","CPU LANCIR","AVIR difference x64"]):
            draw.text((157*j+4,4),title,fill="black")
        canvas.paste(Image.fromarray(np.concatenate(panels)),(0,20))
        canvas.save(args.output/"comparison.png")
        for pattern in ("edge-x","text","zone","grid"):
            prev=None
            for t in range(8):
                src=image(pattern,257,129,1,frame=t)
                outputs=[run(be,src,121,73).astype(int) for be in ("avir","fused","lancir")]
                repeat=run("fused",src,121,73)
                if np.any(outputs[1]!=repeat): raise RuntimeError("frame repeat mismatch")
                if prev is not None:
                    for i,be in enumerate(("avir","fused","lancir")):
                        temporal=outputs[i]-prev[i]
                        error=temporal-(outputs[0]-prev[0])
                        records.append((be,"257x129-121x73",pattern,t,"temporal_difference_rmse",np.sqrt(np.mean(error**2))))
                prev=outputs
    with (args.output/"quality.csv").open("w") as f:
        writer=csv.writer(f)
        writer.writerow(["backend","geometry","signal","frequency_or_frame","metric","value"])
        writer.writerows(records)

if __name__=="__main__": main()
