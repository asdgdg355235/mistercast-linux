"""Deterministic raw workloads shared by the quality and latency harnesses."""
from pathlib import Path
import subprocess
import numpy as np
from PIL import Image, ImageDraw

FIXTURES = Path(__file__).resolve().parent / "fixtures"
SIZES = [(1920,1440,720,576), (2560,1440,720,498), (1920,1080,640,480),
         (3840,2160,320,240), (640,480,1280,960), (720,576,720,576), (257,193,113,79)]


def image(pattern, width, height, channels=3, bits=8, frame=0):
    dtype = np.uint8 if bits == 8 else np.uint16
    top = (1 << bits) - 1
    y,x = np.ogrid[:height,:width]
    if pattern == "noise":
        return np.random.default_rng(104729+frame).integers(0, top+1, (height,width,channels), dtype=dtype)
    if pattern in ("desktop", "grace-hopper"):
        with Image.open(FIXTURES / (pattern+".png")) as im:
            rgb = np.asarray(im.convert("RGB").resize((width,height), Image.Resampling.BILINEAR))
        return (rgb.astype(dtype)*(top//255))[:,:,:channels].copy()
    if pattern == "text":
        im = Image.new("L", (width,height), 24)
        draw = ImageDraw.Draw(im)
        for line in range(0,height,14):
            draw.text((5-frame,line), "AVIR 0123456789 / Filter coefficients", fill=224)
        a = np.asarray(im)/255
    elif pattern == "flat": a = .375
    elif pattern == "black": a = 0.
    elif pattern == "white": a = 1.
    elif pattern == "edge-x": a = x >= width//2+frame
    elif pattern == "edge-y": a = y >= height//2
    elif pattern == "slant": a = x-0.37*y > width*.31+frame
    elif pattern == "impulse": a = ((x==0)&(y==0))|((x==width//2)&(y==height//2))|((x==width-1)&(y==height-1))
    elif pattern == "checker": a = (x+y+frame)%2
    elif pattern == "grid": a = ((x+frame)%5==0)|(y%7==0)
    elif pattern == "zone": a = .5+.48*np.cos(.006*((x-width/2+frame)**2+(y-height/2)**2))
    elif pattern == "sweep": a = .5+.48*np.cos(np.pi*(x+frame)**2/width)
    elif pattern == "gradient": a = (x+2*y)/max(width-1+2*(height-1),1)
    else: raise ValueError(pattern)
    a=np.broadcast_to(np.asarray(a,dtype=float),(height,width))
    bands=[np.rint((a if i%2==0 else 1-a)*top).astype(dtype) for i in range(channels)]
    if channels==4: bands[3]=np.broadcast_to(((3*x+7*y+frame)%(top+1)).astype(dtype),(height,width))
    return np.stack(bands,axis=-1)


def resize(exe, root, backend, src, dw, dh, options=()):
    h,w,n=src.shape
    src.tofile(root/"input.raw")
    cmd=[str(exe),backend,str(root/"input.raw"),str(root/"output.raw"),str(w),str(h),str(dw),
         str(dh),str(n),str(8*src.dtype.itemsize),*map(str,options)]
    proc=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    if proc.returncode or "Validation Error" in proc.stdout or "VUID-" in proc.stdout:
        raise RuntimeError(f"{cmd}\n{proc.stdout}")
    return np.fromfile(root/"output.raw",src.dtype).reshape(dh,dw,n)
