"""Write one raw sample per operation, identical input across all backends."""
import argparse
import csv
import hashlib
import json
import os
import platform
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tests"))
from workloads import image, SIZES
import numpy as np


def summarize(rows):
    fields=("total_ms","shader_ms","upload_ms","readback_ms","submit_wait_ms","cpu_ms")
    summary={}
    for key in fields:
        a=[float(r[key]) for r in rows if float(r[key])>=0]
        if a:
            q=np.percentile(a,[95,99],method="inverted_cdf")
            summary.update({key+"_"+stat:float(value) for stat,value in
                            zip(("min","median","p95","p99","max"),(min(a),np.median(a),*q,max(a)))})
    return summary


def main():
    p=argparse.ArgumentParser()
    p.add_argument("exe",type=Path)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--device",default="0")
    p.add_argument("--host-only",action="store_true")
    p.add_argument("--rounds",type=int,default=1,help="reverse backend order on alternate rounds")
    p.add_argument("--no-timestamps",action="store_true",help="disable device queries for latency comparisons")
    p.add_argument("--profile",action="store_true",help="enable detailed GPU and host-phase measurements")
    p.add_argument("--check",action="store_true",help="compare each Vulkan output with CPU AVIR outside measured calls")
    p.add_argument("--tile",type=int,help="override decoded pixels per horizontal tile")
    p.add_argument("--groups",type=int,nargs="+",default=[64])
    p.add_argument("--repeat",type=int,default=100)
    p.add_argument("--warmup",type=int,default=10)
    p.add_argument("--backends",nargs="+",choices=("avir","lancir","staged","fused","fused-image","selective","separate-pack"))
    p.add_argument("--image",action="store_true",help="also benchmark the RGBA32F storage-image intermediate")
    p.add_argument("--size",action="append",metavar="W,H,DW,DH")
    args=p.parse_args()
    if args.no_timestamps and args.profile: p.error("conflicting profiling modes")
    sizes=[tuple(map(int,s.split(","))) for s in args.size] if args.size else SIZES
    args.out.mkdir(exist_ok=True,parents=True)
    info={"platform":platform.platform(),"cpu":platform.processor(),"affinity":sorted(os.sched_getaffinity(0)),
          "warmup":args.warmup,"iterations":args.repeat,"devices":subprocess.check_output([args.exe,"--devices"],text=True)}
    cpuinfo=Path("/proc/cpuinfo")
    if cpuinfo.exists(): info["cpu_model"]=next((s.partition(":")[2].strip() for s in cpuinfo.read_text().splitlines() if s.startswith("model name")),"unknown")
    if shutil.which("vulkaninfo"):
        info["vulkaninfo"]=subprocess.run(["vulkaninfo","--summary"],capture_output=True,text=True).stdout
    if args.rounds<1: p.error("--rounds must be positive")
    build=args.exe.resolve().parent
    repo=subprocess.run(["git","-C",str(build),"rev-parse","HEAD"],capture_output=True,text=True)
    info.update(revision=repo.stdout.strip() or "unknown", executable=str(args.exe.resolve()),
                binary_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest(),
                device_index=args.device, rounds=args.rounds, profile=args.profile, no_timestamps=args.no_timestamps,
                lp_num_threads=os.environ.get("LP_NUM_THREADS"), cpu_reference_threads=1)
    (args.out/"environment.json").write_text(json.dumps(info,indent=2)+"\n")
    order=args.backends or (["avir","lancir","staged","fused"] + (["fused-image"] if args.image else []))
    summaries=[]
    with tempfile.TemporaryDirectory() as d, (args.out/"samples.csv").open("w") as raw:
        writer=None
        root=Path(d)
        for run in range(args.rounds):
            for w,h,dw,dh in sizes:
                for pattern in ("gradient","noise"):
                    image(pattern,w,h).tofile(root/"in.raw")
                    if args.check:
                        subprocess.run(list(map(str,[args.exe,"avir",root/"in.raw",root/"reference.raw",
                                                      w,h,dw,dh,3,8])),check=True,stdout=subprocess.DEVNULL)
                        reference=np.fromfile(root/"reference.raw",np.uint8).astype(np.int16)
                    for be in (order if run%2==0 else reversed(order)):
                        gpu=be in ("staged","fused","fused-image","selective","separate-pack")
                        for g in args.groups if gpu else [64]:
                            for resident in (False,True) if gpu and not args.host_only else (False,):
                                cmd=[args.exe,("fused" if be in ("fused-image","selective","separate-pack") else be),root/"in.raw",root/"out.raw",w,h,dw,dh,3,8,"--csv",root/"sample.csv",
                                     "--warmup",args.warmup,"--repeat",args.repeat,"--group",g,"--device",args.device]
                                if be=="separate-pack": cmd.append("--separate-pack")
                                if gpu and args.tile is not None: cmd.extend(["--tile",args.tile])
                                if be=="selective": cmd.append("--retain-decimation")
                                if gpu and args.no_timestamps: cmd.append("--no-timestamps")
                                if gpu and args.profile: cmd.append("--profile")
                                if be=="fused-image": cmd.append("--image")
                                if resident: cmd.append("--resident")
                                subprocess.run(list(map(str,cmd)),check=True,stdout=subprocess.DEVNULL)
                                with (root/"sample.csv").open() as f: samples=list(csv.DictReader(f))
                                if writer is None:
                                    writer=csv.DictWriter(raw,fieldnames=["round","pattern","variant",*samples[0]])
                                    writer.writeheader()
                                writer.writerows(dict(round=run+1,pattern=pattern,variant=be,**row) for row in samples)
                                raw.flush()
                                label=dict(round=run+1,pattern=pattern,geometry=f"{w}x{h}-{dw}x{dh}",backend=be,
                                           mode="resident" if resident else "host",group=g)
                                summaries.append(dict(**label,**summarize(samples)))
                                if args.check and gpu:
                                    delta=np.abs(reference-np.fromfile(root/"out.raw",np.uint8))
                                    peak,mae=int(delta.max()),float(delta.mean())
                                    summaries[-1].update(max_error=peak,mae=mae)
                                    if peak>1 or mae>max(.001,1/delta.size):
                                        raise RuntimeError(f"{label}: max error {peak}, MAE {mae}")
                                print(*label.values(),summaries[-1]["total_ms_median"],flush=True)
    grouped={}
    for row in summaries:
        key=tuple(row[k] for k in ("pattern","geometry","backend","mode","group"))
        grouped.setdefault(key,[]).append(row["total_ms_median"])
    variation=[dict(zip(("pattern","geometry","backend","mode","group"),key),
                    rounds=len(values),median_ms=statistics.median(values),
                    min_median_ms=min(values),max_median_ms=max(values)) for key,values in grouped.items()]
    for name,rows in (("variation",variation),("summary",summaries)):
        with (args.out/(name+".csv")).open("w") as f:
            writer=csv.DictWriter(f,fieldnames=list(dict.fromkeys(k for row in rows for k in row)))
            writer.writeheader()
            writer.writerows(rows)

if __name__=="__main__": main()
