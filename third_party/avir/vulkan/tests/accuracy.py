"""Compare each final integer sample and count pixels with any channel over threshold."""
import argparse
import csv
import tempfile
from pathlib import Path
import numpy as np
from PIL import Image
from workloads import image, resize, SIZES


def cases():
    for size,pattern in zip(SIZES,["desktop","grace-hopper","grid","noise","slant","gradient","zone"]):
        yield size,pattern,3,8,[],0
    for i,pattern in enumerate(("flat","black","white","edge-x","edge-y","slant","impulse",
                                "checker","grid","zone","sweep","gradient","noise","text")):
        yield (99,81,73,59),pattern,1+i%4,8,["--preset","lr"],0
    for i,size in enumerate(((1,1,9,1),(1,97,15,37),(67,1,1,34),(7,83,91,3),
                             (39,39,17,17),(139,97,137,93),(97,67,281,199),(281,199,97,67))):
        for n in (1,2,3,4):
            opts=["--preset","lr","--gamma","--ox",".375","--oy","-.8125"]
            if n==4: opts+=["--alpha",str(3 if i%2 else 0)]
            yield size,"noise",n,16,opts,0
    for bits in (8,16):
        for n in (1,2,3,4):
            for geometry in ((31,23,53,17),(33,29,7,49)):
                yield geometry,"noise",n,bits,["--ox","-2.125","--oy","3.75"],0
    # RGB8 packs four consecutive pixels across row boundaries. Include
    # widths below four and tails with one, two, or three valid pixels.
    for dw,dh in ((1,5),(2,3),(3,1),(1,4)):
        yield (9,7,dw,dh),"noise",3,8,["--ox",".25","--oy","-.5"],0
    # A 64-lane horizontal tile spans more than 1024 source samples.
    yield (4093,9,61,5),"noise",3,8,[],0
    for preset in ("default","lr","low","ulr","high","ultra"):
        yield (77,53,39,67),"impulse",4,8,["--preset",preset,"--gamma","--oy","1.25"],0
    for pattern in ("edge-x","text","grid","zone"):
        for t in range(4):
            yield (181,97,113,71),pattern,1,8,[],t


def main():
    p=argparse.ArgumentParser()
    p.add_argument("exe",type=Path)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--device",default="0")
    p.add_argument("--validation",action="store_true")
    args=p.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    gpu=["--device",args.device]+(["--validation"] if args.validation else [])
    failures=[]
    comparisons=0
    with tempfile.TemporaryDirectory() as d, (args.output/"accuracy.csv").open("w") as report:
        root=Path(d)
        writer=csv.writer(report)
        writer.writerow("case geometry pattern frame backend channels bits options max_per_channel max mae rmse pct_pixels_gt1 pct_pixels_gt2 pct_pixels_gt3".split())
        # Force real integer decimation on both axes. The odd RGB8 width
        # also crosses a row boundary inside a four-pixel packing group.
        decimations=[((383,211,31,19),"noise",1+i%4,16 if i%2 else 8,
                      ["--preset",preset,"--ox",".375","--oy","-.625"]+
                      (["--gamma","--alpha","0"] if i%4==3 else []),0)
                     for i,preset in enumerate(("default","lr","ulr","low","high","ultra"))]
        standard=list(cases())
        for i,(geometry,pattern,n,bits,opts,t) in enumerate(standard+decimations):
            w,h,dw,dh=geometry
            src=image(pattern,w,h,n,bits,t)
            ref=resize(args.exe,root,"avir",src,dw,dh,opts)
            paths=("staged","fused","fused-image")
            if i>=len(standard) or geometry in (SIZES[3], (4093,9,61,5)):
                paths+=("selective",)
            for backend in paths:
                comparisons+=1
                kind="fused" if backend in ("selective","fused-image") else backend
                storage=["--image"] if backend=="fused-image" else ["--retain-decimation"] if backend=="selective" else []
                out=resize(args.exe,root,kind,src,dw,dh,opts+gpu+storage)
                delta=np.abs(out.astype(np.int32)-ref)
                peak=delta.max(axis=2)
                maxerr=int(peak.max())
                mae=float(delta.mean())
                rmse=float(np.sqrt(np.mean(np.square(delta,dtype=np.float64))))
                writer.writerow([i,f"{w}x{h}-{dw}x{dh}",pattern,t,backend,n,bits," ".join(opts),
                    "/".join(map(str,delta.max(axis=(0,1)))),maxerr,mae,rmse,
                    *(100*np.mean(peak>v) for v in (1,2,3))])
                report.flush()
                if maxerr>1 or mae>max(1/delta.size, .001 if bits==8 else .025):
                    Image.fromarray(np.minimum(peak*64,255).astype(np.uint8)).save(args.output/f"error-{i}-{backend}.png")
                    failures.append((i,backend,maxerr,mae))
    if failures: raise SystemExit(f"accuracy failures: {failures}")
    print(f"{comparisons} comparisons passed")


if __name__=="__main__": main()
