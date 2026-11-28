# Vulkan AVIR video processing

MiSTerCast's **Vulkan AVIR** scaling option uses the AVIR image resizing algorithm designed by Aleksey Vaneev. The pinned source is `asdgdg355235/avir` at `f29511e39203cf682268ce1dcf5a97fbaddc59cd`. It includes selective fusion with retained decimation, the packed three-channel final kernel, and the contiguous double-precision coefficient composer added after `51c02c01576b293f764232a80f7e0c7efbd24ea3`.

## Build

On Arch, install the normal MiSTerCast dependencies and a Vulkan driver such as `vulkan-radeon`, plus `vulkan-icd-loader`, `vulkan-headers`, `libplacebo` 7.349 or newer, `glslang`, `spirv-tools`, `python`, `python-numpy`, and `python-pillow`. Install `vulkan-validation-layers` to run the validation tests. The Arch package enables the GPU build.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DMISTERCAST_VULKAN_VIDEO=ON -DMISTERCAST_BUILD_BENCHMARKS=ON \
  -DAVIR_TEST_VALIDATION=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT \
  ctest --test-dir build -R '^gpu_video$' --output-on-failure
```

Use `-DCMAKE_BUILD_TYPE=Debug` in a separate build directory for a Debug build. Use `-DMISTERCAST_VULKAN_VIDEO=OFF` for a CPU-only build. The standalone CLI's SPIR-V is generated and validated at build time. The integrated path embeds GLSL verbatim and libplacebo compiles the selected passes when their variants are first used. Shader compilation and pipeline allocation run on the processing worker.

## Operation

1. Select **Vulkan AVIR** under **Scaling**.
2. Open the cog to select the preset, device, readback depth, capture memory preference, and AVIR execution options. The active pipeline field reports the most recent device, source path, pass dimensions, and timing sample.
3. Select the desktop source through the KDE portal. Choose the source again after changing capture memory, or when changing back to a backend that needs different capture buffers.
4. Start the stream in the selected CRT mode. Tune processing while the source is static to exercise GPU source caching.

The CPU selection uses original CPU AVIR with the selected preset, offsets and gamma setting. Nearest, Bilinear, Area and LANCIR use their existing CPU paths. The Vulkan processing option requires a physical Vulkan GPU in the application. The test and benchmark programs can opt into software Vulkan.

## Formats, copies and synchronization

| Stage | Execution | Format and ownership |
| --- | --- | --- |
| PipeWire DMA-BUF | Compositor and Vulkan | Single-plane DRM modifier image containing 8-bit BGR/RGB or a four-byte RGB layout. Vulkan imports the FD with its pitch and offset. The first AVIR pass samples the imported image and reads the negotiated crop. |
| PipeWire shared memory | CPU staging, then Vulkan | The callback copies logical rows into one bounded pending capture item. libplacebo stages one texture upload from the worker. BGR/RGB ordering is interpreted in the first AVIR gather. |
| AVIR planning | CPU on configuration changes | The existing AVIR coefficient generator, phase and edge rules produce FP32 taps. The active plan lives in a Vulkan storage buffer. |
| AVIR filtering | Vulkan | FP32 samples in buffer or supported RGBA32F image intermediates. Gamma-enabled plans decode sRGB in the first pass and apply AVIR's encoder before quantizing to BGR8. |
| Source retention | Vulkan | The shared-memory texture stays resident. DMA-BUF AVIR samples the imported image, then a GPU-local blit retains the source for static rerenders. |
| Rotation, viewport, geometry and Cabinet V-Size | Vulkan | The final compute pass samples quantized BGR8 in viewport coordinates with black borders. The CPU builds the existing CRT column and row maps. The shader uses exact integer gamma-2.4 weights and thresholds from `Gamma24Tables.h`, including the field-parity mapping from `CrtGeometryPlan`. |
| ICC and VCGT | Vulkan | LittleCMS builds a 64 MiB BGR8 lookup table per profile and calibration selection. All 256³ input codes map to the exact reference output without interpolation. If the lookup cannot be installed and fallback is enabled, LittleCMS runs only on the CRT-sized framebuffer after readback. |
| Packing and readback | Vulkan | Four BGR8 pixels occupy three packed 32-bit words. Each readback copies the final raster to a persistent host-mapped slot. At most three padding bytes are ignored at the end of the allocation. |
| Mailbox, fields, compression and UDP | CPU | Completed BGR24 frames enter the existing mailbox and field-selection code. The mailbox and sender retain their existing CRT-sized copies, pacing, LZ4 and transport. |

The worker owns one libplacebo Vulkan device and cached pipelines. Compatible passes are ordered by libplacebo on the same device. Native Vulkan creates and binds imported images, then hands them to libplacebo with `pl_vulkan_wrap` and `pl_vulkan_release_ex`. The PipeWire stream disables bulk buffer mapping when it advertises DMA-BUF and maps only shared-memory MemFd buffers on demand. The DMA-BUF implicit producer fence is exported and waited on by the worker. The borrowed PipeWire buffer is returned after the timeline confirms foreign-queue ownership release and GPU work is complete. Duplicate FDs and registered buffer identities protect against stale buffer pointers while renegotiating or stopping capture.

The callback retains one newest pending item. Each submitted frame keeps its source generation, sequence, settings revision, modeline epoch, and local dequeue timestamp. A completion must match the current settings and source before entering the mailbox. Readback may be polled asynchronously or waited on by the worker. The CPU consumer takes its existing copy before a staging slot is reusable.

## Reference basis

- `s3gfaultx/mistercast-linux`, `src/capture/PipeWireVideoCapture.cpp` and `src/core/FrameMailbox.cpp`. `processFrame` drains old buffers, `handleParamChanged` negotiates shared memory, and `FrameMailbox::publish` publishes completed rasters with an epoch. The GPU worker extends that path with bounded asynchronous processing. The MiSTerCast branch shares ancestry at `bcb698830119e43a601d90e2226ecd1a7c8954ce`.
- `psakhis/Groovy_MiSTer`, `Groovy.sv` video-format flags and `PoC_FB_interlaced`. The receiver selects BGR interpretation and treats interlaced framebuffer data as fields. GPU output enters the same `FrameFields`, `GroovyVideoEncoder`, and `StreamSession` interfaces.
- `asdgdg355235/avir`, `src/plan.cpp` and `shaders/resize.comp`. MiSTerCast reuses `makePlan` and the FIR, decode and packing kernels. The added shader variant samples capture textures and addresses the crop without the standalone CPU staging path.
- PipeWire's [DMA-BUF sharing reference](https://docs.pipewire.org/devel/page_dma_buf.html) and libplacebo's [Vulkan interop API](https://github.com/haasn/libplacebo/blob/v7.349.0/src/include/libplacebo/vulkan.h) define modifier negotiation and the Vulkan image ownership calls.

## Measurements

Run the standalone seven-size matrix separately from the capture backend. The standalone resident numbers exclude initial upload and final readback by design.

```sh
python third_party/avir/vulkan/benchmarks/run.py build/avir/avir_vulkan \
  --out ./avir-results --rounds 2 --repeat 100 --warmup 10 --groups 64 \
  --backends lancir avir fused selective fused-image --check
build/src/gpu/gpu_video_benchmark > ./mistercast-processing.csv
```

The MiSTerCast harness uses the six standalone output sizes that fit the current 720×576 CRT raster bound. It runs 100 completed changing frames after ten warmup frames in each of two trials. It measures CPU LANCIR composition or Vulkan source upload through completed BGR24. It excludes live PipeWire, mailbox and UDP. Pass `--software` when testing llvmpipe.

For a live Radeon measurement, select **Vulkan AVIR** and reproduce the capture with shared memory, then choose automatic DMA-BUF and reselect the source. Check the active memory type in the cog. Repeat with the same progressive and interlaced timings, AVIR preset, ICC profile and CRT controls. Record the GPU intervals separately from capture-to-readback wall time, existing stream frame age, compression and UDP submission measurements. Verify that CPU fallback stays disabled for the GPU measurements. Keep a separate record for each readback depth and concurrent rendering load.

### Software Vulkan results

Tests ran on a Xeon Platinum 8573C with Mesa llvmpipe 25.0.7 and LLVM 19.1.7. The standalone numbers are medians in milliseconds from the first complete trial, pooled across 100 gradient and 100 noise completions per row. Standalone host-to-host includes both transfers. Resident timings cover repeat dispatch of the resident input. Other checks used the same machine during this run.

| Input → output | CPU LANCIR | CPU AVIR | Fused host-to-host | Fused resident |
| --- | ---: | ---: | ---: | ---: |
| 1920×1440 → 720×576 | 23.829 | 132.630 | 208.432 | 192.857 |
| 2560×1440 → 720×498 | 29.655 | 143.209 | 185.757 | 165.967 |
| 1920×1080 → 640×480 | 12.540 | 81.830 | 107.753 | 104.488 |
| 3840×2160 → 320×240 | 39.905 | 116.346 | 263.280 | 227.777 |
| 640×480 → 1280×960 | 9.206 | 37.824 | 46.955 | 46.143 |
| 720×576 → 720×576 | 4.671 | 22.141 | 20.184 | 19.606 |
| 257×193 → 113×79 | 0.220 | 1.727 | 2.543 | 2.266 |

The integrated shared-memory harness for 257×193 → 113×79 used the same changing frames for both backends in both trials. Times below use the published code and stop at completed BGR24. The ranges span both trials.

| Pattern | Backend | p50 ms | p95 ms | p99 ms | Max ms |
| --- | --- | ---: | ---: | ---: | ---: |
| gradient | cpu-lancir | 0.33–0.41 | 0.47–0.93 | 1.66–2.69 | 2.35–3.47 |
| gradient | gpu-avir-upload | 3.66–4.22 | 5.82–12.43 | 6.93–20.96 | 7.17–23.18 |
| noise | cpu-lancir | 0.36–0.43 | 0.59–0.76 | 1.19–3.87 | 2.71–8.66 |
| noise | gpu-avir-upload | 3.87–4.33 | 7.14–7.44 | 11.40–11.80 | 11.41–26.08 |

llvmpipe missed the CPU LANCIR latency target. The software driver and CPU runs share CPU resources. Radeon throughput and live capture-to-send latency need separate measurements.

## Verification limits

Release and Debug GPU builds completed, along with a Release CPU-only build. The 25-test Release run passed 21 tests and skipped two network namespace tests and the real gamepad check. The controller IPC test failed at AF_UNIX socket creation with `EPERM` on the unchanged baseline and the integrated build.

Mesa llvmpipe 25.0.7 exercises changing shared-memory inputs, staged and fused AVIR, RGBA32F storage images, retained decimation, CRT composition, packed tails and exact LittleCMS LUT and VCGT output. The capture tests cover six RGB/BGR byte layouts with padded rows at workgroup widths 32 and 128, plus a static-source rerender in a new modeline epoch. The original AVIR suite completed 314 comparisons under its published acceptance criteria. The original AVIR accuracy suite permits one differing sample in very small cases. On llvmpipe, its 34-sample 16-bit case `67×1 → 1×34` has a mean error of 1/34 code, above a strict 0.025-code ceiling even though every sample is within one code.

Direct capture and live delivery require an RX 6950 XT, KDE Wayland, and a connected Groovy_MiSTer. This workspace has no DRM render node. Multi-plane imports, PipeWire explicit sync timelines, a DMA-BUF format-conversion fallback, and automatic recovery from a failed capture renegotiation still need implementation and hardware validation. For now, a failed DMA-BUF import requests shared-memory renegotiation when fallback is enabled. If the producer does not reformat in place, choose **Shared memory** and select the source again. A full device rebuild needs a fresh source frame. There is no Radeon capture-to-send result in the software measurements.
