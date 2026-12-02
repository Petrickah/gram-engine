# The ray tracer on an RTX 5060 Ti, against the M4 Pro (2026-12-02)

The first Windows run of the ray tracer since Wave 2: nine benchmark recordings on an RTX 5060 Ti 16 GB, compared with the M4 Pro (24 GB) numbers of `wave-3-kernel-performance.md` and `wave-3-episode-reference.md`, and the two heaviest captures compared with Blender's references. The kernel is the same on both machines: nothing touched `RayTracer.hlsl`, its `.hlsli` or `RayTracePass.cpp` after `0116a81` (the push-guard fix), the last kernel the Mac measured.

## Settings

- Windows 11, RTX 5060 Ti 16 GB, driver 610.88, MSVC Release (`gram build --config release`), Vulkan without a translation layer.
- Every run: 1 sample per frame, bounces 12 / diffuse 4 / glossy 4 / transmission 12, an SAH tree, AgX, V-Sync off.
- `random-objects`: 3359 triangles, the HDR sky and its sun (one light). `cornell-box`: 1051 triangles, 12 lights.
- The benchmark recorder (Profiler panel, *Until a sample count*), not `GRAM_CAPTURE`: Release's UI was on screen (the Profiler and Ray Tracer panels), which `GRAM_CAPTURE` doesn't have. Its cost is in the frame time (the ImGui pass), not in the ray tracer's GPU time.
- The files: `build/gram-engine/windows/release/benchmarks/2026-12-02_*` (`.csv`, `.json`, `_capture.png`), not in git. Means over every 0.5 s interval but the first (the tree's build and the first frames: the slowest frame, ~49 ms, is always there).

## The recordings

*RT* is the ray tracer's resolution, *RT ms* its pass's GPU time (min–max of the intervals), *frame ms* the whole frame's.

| Recording | Scene | Output → RT | Caustics | Samples | RT ms | Frame ms | FPS | Time to the samples |
|---|---|---|---|---|---|---|---|---|
| 17-56-36 | random-objects | 1920x1080 → 1920x1080 | off | 4096 | 24.87 (24.00–36.33) | 26.23 | 38.3 | 106.6 s |
| 17-58-55 | random-objects | 1920x1080 → 960x540, FSR | off | 4096 | 8.55 | 9.52 | 106.6 | 38.4 s |
| 17-59-58 | random-objects | 1280x720 fixed → 640x360, FSR | off | 4096 | 4.88 | 5.36 | 187.2 | 21.6 s |
| 18-01-46 | cornell-box | 1920x1080 → 1920x1080 | on | 4096 | 25.13 (24.24–38.52) | 26.46 | 38.0 | 107.5 s |
| 18-04-02 | cornell-box | 1920x1080 → 1920x1080 | off | 1024 | 24.51 | 25.83 | 38.7 | 26.3 s |
| 18-05-23 | cornell-box | 1920x1080 → 960x540, FSR | on | 4096 | 8.08 | 9.03 | 111.5 | 36.3 s |
| 18-06-29 | cornell-box | 1920x1080 → 960x540, FSR | off | 1024 | 7.87 | 8.84 | 113.2 | 8.6 s |
| 18-07-18 | cornell-box | 1280x720 → 640x360, FSR | on | 4096 | 4.76 | 5.22 | 191.6 | 21.1 s |
| 18-08-14 | cornell-box | 1280x720 → 640x360, FSR | off | 1024 | 4.75 | 5.21 | 192.1 | 5.0 s |

The post-processing (accumulate, depth of field, tone mapping, resample, sharpen, present, ImGui) costs 1.3 ms at Full HD and 0.5–0.9 ms below it; the frame is the GPU's passes plus almost nothing, so the runs are GPU-bound.

## Against the M4 Pro

| What | M4 Pro | RTX 5060 Ti | Ratio |
|---|---|---|---|
| `random-objects`, 1920x1080, ms/frame | 58.4 (`GRAM_CAPTURE`, after `0116a81`) | 26.2 (RT 24.9) | **2.2×** |
| `cornell-box`, 1920x1080, ms/frame | 71.6 (`GRAM_CAPTURE`, after `0116a81`) | 25.8 (RT 24.5) | **2.8×** |
| Full HD to 4096 samples, `random-objects` | 270 s, 65.1 ms (recorder, 11:44, before `0116a81`) | 106.6 s, 26.2 ms | 2.5× (≈2.2× against the fixed kernel: 270 × 58.4 / 68.3 ≈ 230 s) |
| 720p, 50% + FSR to 4096, `random-objects` | 36.9 s, RT 8.7 ms, frame 9.0 ms (recorder, `11-49-40`, 12 bounces, before `0116a81`: ≈7.4 ms RT after it) | 21.6 s, RT 4.88 ms, frame 5.36 ms | **1.7×** (≈1.5× against the fixed kernel) |
| Caustics on − off, Cornell box | 82.1 vs 81.9 ms (+0.2%) | 25.13 vs 24.51 ms (+2.5%) | — |

- **The scenes cost the same on NVIDIA.** On the M4 Pro `cornell-box` is 23% slower than `random-objects`; on the RTX they're within 2% (24.5 vs 24.9 ms). Cornell's paths are longer (a closed box: no ray escapes to the sky before a limit) and pick among 12 lights; whatever its extra cost on the Mac is, the RTX hides it, which suggests latency the Mac doesn't hide (occupancy) rather than more work. A guess until a profiler shows it.
- **Caustics** cost more on Windows, but the on-run was 4096 samples and the off-run 1024: the longer run has more time at a warm GPU's clock. Not a conclusion until both are recorded with the same count.
- **The lead shrinks at low resolutions:** 2.2× at Full HD, ≈1.5× at 640x360. The same as *Resolution doesn't scale linearly* below: the RTX isn't full there, the M4 Pro (fewer cores) is closer to it.
- **The Mac's numbers are measured differently:** `GRAM_CAPTURE` with nothing else on screen, the frame's time from the log; Windows' come from the recorder with the UI drawn. The UI's own cost is in Windows' frame ms (the ratios above use them), and the ray tracer's GPU time alone makes the RTX look slightly better still (2.3× and 2.9×).

## Resolution doesn't scale linearly

| Rays per frame | RT ms (random-objects) | ms per million rays |
|---|---|---|
| 2.07 M (1920x1080) | 24.87 | 12.0 |
| 0.52 M (960x540) | 8.55 | 16.5 |
| 0.23 M (640x360) | 4.88 | 21.2 |

A quarter of the rays costs a third of the time, a ninth costs a fifth. Below Full HD the RTX isn't full: 0.23 M threads in 8x8 groups are ~3600 groups, a few per SM at the occupancy a heavy kernel allows, and the slowest paths (12 bounces of glass) decide each group's time. The cheap resolutions are the ones paying for the tail.

## The captures against Blender

The two heaviest recordings, 4096 samples at 1920x1080 and 100% (`17-56-36`, "random objects, default lighting"; `18-01-46`, "cornell-box, caustics on"), against `Game/Content/scenes/random-objects/random-objects-render.png` and `Game/Content/scenes/cornell-box/cornell-box.png` (Blender, Cycles, on the M4 Pro). Compared in 8-bit sRGB, pixel by pixel (System.Drawing; no Python on this machine):

| | `random-objects` | `cornell-box` |
|---|---|---|
| Mean RGB, Blender | 171.9 168.7 172.2 | 63.7 59.7 53.5 |
| Mean RGB, Gram | 183.0 177.2 180.6 | 72.9 68.6 62.8 |
| Mean absolute difference (of 255) | 10.3 | 11.7 |
| Pixels whose luminance differs by more than 16 / 32 | 6.8% / 1.5% | 5.7% / 0.09% |
| Pure black pixels, Blender / Gram | 0 / 64 | 0 / 54 |

Geometry, shadows, the camera, the gold and the glass all line up; what differs is the same three things as on the Mac (`wave-3-episode-reference.md`, *Left for later*), plus one that is new:

- **Gram is brighter, evenly.** Grey surfaces: the Cornell box's background 58.5 → 71.0, `random-objects`' ground 201 → 211, the light 232 → 237. A uniform lift of neutral greys is the tone curve, not the light transport: Wrensch's minimal AgX isn't Blender's AgX (Blender also applies its own look and its view transform's inset/outset matrices).
- **Hues: blue drifts to purple, primaries stay purer.** The torus: Blender (19, 63, 161), Gram (59, 57, 171); the cylinder (77, 94, 179) → (82, 74, 186). The Cornell box's green walls (79, 114, 7) → (78, 140, 26), its blue floor (28, 19, 52) → (12, 6, 64). Blender's AgX rotates and desaturates bright primaries (its inset matrix); the minimal fit doesn't. Already known; the fix is a closer AgX (Blender's matrices), not anything in the kernel.
- **Sparkles at the cone's base:** sunlight through glass that only material rays find. Known, the same as on the Mac.
- **New: pure black pixels.** 64 in `random-objects` (most at the cone's tip, around (750–850, 214–222)), 54 in the Cornell box (scattered over the walls and even the light, e.g. (872, 176)). Isolated, never in Blender's. The Cornell box's 1024-sample run has 15 of them, so they grow with the sample count (×3.6 for ×4): single samples that come out NaN (or infinite) and, through the running average, keep their pixel black for the rest of the accumulation. Roughly one bad sample in 140 million. The FSR runs show none (their pixels are fewer, and resampling spreads one). **The Mac has none:** its recorder captures of the same scenes (`11-44-05`, `random-objects` at 4096 samples; `11-53-41` and `11-55-27`, the Cornell box at 1024 with caustics on and off; all 1920x1080 at 100%) have 0 pure black pixels, against Windows' 64 and 15. They were made before `0116a81`, which doesn't change the image (identical bit for bit, `wave-3-kernel-performance.md`). So it's NVIDIA's side: an unwritten `out`, or a division or a `normalize` of a zero vector its compiler handles differently from Apple's (`wave-3-kernel-performance.md` already met per-driver behavior).

## Next

- **Find the NVIDIA-only NaN samples** (the Mac has none, above): a debug check that writes a magenta pixel where `!all(isfinite(color))` finds the paths that make them, and guarding the accumulation against non-finite samples keeps one bad sample from ruining a 4096-sample image.
- **Record caustics on and off with the same sample count** before reading the +2.5%.
- **Nsight Graphics** on this machine (as `wave-3-kernel-performance.md`'s *Next* says) for the kernel's registers and occupancy, and for why low resolutions don't fill the GPU.
- **A closer AgX** if the comparison with Blender should come down to the noise: the brightness and the purple blue are the tone mapping, not the renderer.
