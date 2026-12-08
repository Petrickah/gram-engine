# Episode 5 — reference for the article (2026-12-08)

What happened in Wave 5, in the order it happened, with the numbers, the bugs and the pictures, so the article can be written without digging through the code. The details behind every line are in `.gram.kanban.md` (Tasks 5.0–5.7, Done) and the five Wave 5 documents: `wave-5-real-time.md` (the plan, the DoD, the measurement), `wave-5-denoiser.md` (OIDN), `wave-5-two-level-bvh.md`, `wave-5-hardware-ray-tracing.md` and `wave-5-temporal-reprojection.md`. The pictures and recordings named below are in the episode's folder (`build/episode-5/`, outside the repo, its own `README.md` indexing them); the Mac's (5.2a, 5.2e, 5.4) are on the Mac.

Who wrote what, by the repo's rule: the user wrote what was new to learn (the guides, the BLAS/TLAS, ray queries, the ray tracing pipeline and its shaders, the motion vectors, the temporal shader, the clamp) and ran the tests in the editor; Claude wrote the plumbing (Vulkan extensions, external memory, passes, the scene object, the benchmarks' metadata, the order of passes and the latency ring) and the recordings. OIDN is a library: the article says "integrated", not "wrote".

## The arc in one paragraph

Wave 4 ended with a path tracer that matched Blender's images after thousands of samples: 26 ms a frame for a noisy sample, a minute for a clean picture. Wave 5 asked for a clean image at every frame, with the camera and an object moving: 30 FPS at 1920x1080, one sample per pixel, on an RTX 5060 Ti. It took three things that real-time path tracers use and that the article can show one by one: a learned denoiser (OIDN), hardware ray tracing (ray queries, then a ray tracing pipeline: 13× the hand-written BVH) and a temporal history reprojected with motion vectors. Each one fixed a problem the previous one exposed. The DoD was met (33–35 FPS), the Mac was dropped from it, and the image's last flaw, OIDN's blotches in motion, became the next chapter's question.

## Chapters, with what to tell

### 1. The question and the contract (5.0, 5.1a–c, 2026-12-02 to 12-05)

- Why real time needs both halves: hardware ray tracing without a denoiser gives fast noise; a denoiser without hardware ray tracing doesn't reach 30 FPS (the compute kernel alone: ~25 ms at 1 spp on the RTX before any denoising).
- The DoD, decided up front: 30 FPS sustained, 1080p, 1 spp, RTX, Release, a deterministic motion around a static Stanford dragon.
- **The device:** `VulkanDevice` lists every extension and picks the one with ray queries (the RTX over the Intel iGPU next to it; the M4 Pro has none through MoltenVK).
- **The measurement contract:** every recording and capture writes its settings beside it (path, denoiser, scene, passes off). Two compute baselines with the same settings: identical bit for bit, 61.7 and 61.3 ms. That's what makes every later comparison honest.
- **A detective story (5.1b): black pixels on NVIDIA only.** Rough glass at the critical angle: the code said "refracts", NVIDIA's `refract()` said "total internal reflection" and returned (0,0,0), `normalize()` made it NaN. Apple's compiler rounds both the same way, so the Mac never saw it. Found with a shader colouring each bad sample by where it came from. 64 and 54 black pixels → 0.

### 2. The denoiser: OIDN (5.2a, 5.2b, 5.2e, 2026-12-04)

- Intel Open Image Denoise, Blender's, chosen over a hand-written SVGF. It has no Vulkan backend: Vulkan only shares memory with it (CUDA on Windows, Metal on the Mac).
- **The guides** (albedo and normal), the user's: taken at the pixel's centre, they stair-stepped the edges; taken from the colour's own jittered rays but declared clean, they dotted the outlines; from the colour's rays with `cleanAux` off, smooth edges. A good three-picture story (`docs/wave-5-denoiser.md`).
- **The cost:** on the Mac through host memory the frame went 57 → 118 ms; Metal buffers shared without copies, 158.8 → 147.5 ms at 1080p. On Windows, Vulkan memory exported as NT handles to CUDA: 58.0 → 49.6 ms (balanced, 1080p, compute path). OIDN itself is ~16 ms of network: from here on it is the frame's biggest cost.
- **Its limit, from its own documentation:** the `RT` filter "is not temporally stable". At 1 spp in motion it flickers. Chapter 6 comes from that sentence.
- Picture: `captures/stills/*-1-raw-1spp` against `*-2-oidn-1spp`.

### 3. A scene to measure with (5.3, 2026-12-05)

- The Cornell box with the Stanford dragon (201 031 triangles, unreduced) and Blender's Suzanne spinning next to it; the Stanford terms forbid animating the dragon, so it stays still and Suzanne moves (the bunny was the plan).
- `Transform` and `Camera` components (the user's); the motion in Rust as functions of time, no state: Suzanne at 60°/s, the camera swinging ±30° around the dragon every 8 s.
- A fixed 1/60 s step under benchmarks, so a moving recording is the same frames on every run.
- The cost it exposed: moving anything rebuilt the whole triangle tree, 81 ms with the dragon.

### 4. Two levels (5.4, 2026-12-06)

- A tree per mesh (BLAS), built once, and a tree over the instances (TLAS), rebuilt when one moves: 81 ms → ~0.003 ms per move. The shape hardware ray tracing wants.
- The refactor before it was checked by captures identical bit for bit before and after, a habit worth a sentence.
- The price on the static frame (M4 Pro): the dragon 66 → 77 ms, won back by reading each triangle's corners in one 48-byte read and its normals only for the closest hit (88 → 74 ms on the kernel).

### 5. Hardware ray tracing (5.5, 2026-12-07 to 12-08)

- **Ray queries first** (the user's): the same compute kernel, its BVH walk replaced by the GPU's. random-objects: RayTracer **32.6 → 2.8 ms, 29 → 174 FPS**. With OIDN on, 50.6 FPS: the denoiser now costs more than the ray tracing.
- **Then a ray tracing pipeline of its own** (the user's: the pipeline, the shader binding table, `traceRaysKHR`, raygen/miss/closest hit). Plumbing first: the path tracer moved into a shared header (SPIR-V identical byte for byte), the scene into its own object that every path binds.
- **The three paths compared** (Release, 20 s, ray tracer's ms, still): dragon 5.13 pipeline · 5.14 ray queries · 68.5 software BVH; random-objects 3.79 · 4.00 · 45.1. The 4096-sample images differ only by noise (0.015 per 8-bit channel).
- **The decision:** the compute kernel is switched off at build time; the pipeline is the path, the only one that writes motion vectors. A device without one (the Mac) draws no scene until Wave 6's rasterizer.
- Pictures: `captures/paths-4096/` (the three paths, same image), `captures/story/dragon-*-64spp`. Graph: `benchmarks/5.5-paths`.

### 6. Time as a sample (5.6, 2026-12-08) — the longest chapter

- **The idea:** keep last frame's image and move it to where each point is now (motion vectors from the previous camera and transforms), so a still pixel averages many frames even while things move; reject it where the point wasn't visible (depth).
- **Motion vectors** (the user's), shown as colour: black when paused, the orbit red, the spheres' bob green, black bands where points at the dragon's depth stay put. First bug: the previous camera's position not subtracted, wrong for any camera off the origin. Pictures: `captures/story/motion-vectors-*`.
- **The temporal shader** (the user's): bilinear history, `1/(n+1)` blend with `n` in alpha, capped while moving.
- **Three problems, three fixes:**
  - *The glass pane in front of the box*: its motion and depth were used for everything behind it, ghosts of the dragon. The primary hit now goes through smooth glass (up to 4 layers).
  - *Fleas on the edges*: a bilinear depth across a silhouette is a depth nothing has, so edges were always rejected. Four history pixels, each tested on its own depth (SVGF's trick).
  - *OIDN on the temporal image*: a "satin" grain in motion. The reprojected history's noise is spatially correlated; OIDN is trained on independent noise and keeps it as texture. **The order reversed**: OIDN on the raw frame, the temporal pass after it on the denoised image. Picture: `comparisons/oidn-compare.png`, `order-compare.png`.
- **A subtle one:** OIDN's output is 2–3 frames late (async), so the temporal pass must use the motion vectors and depth of *that* frame. A ring of the last 4 frames hands it the right ones.
- **The user's verdict:** noise gone in motion, nothing sparkles, the glass reads as a shop window; slight trails on the dragon.

### 7. The DoD (5.7, 2026-12-08)

- **Trails at full speed**, denoiser on or off: an edge pixel's colour is a blend (antialiasing, the lens) while its depth is the wall's, so the history passes the depth test and the wall's motion drags it. Picture: `comparisons/trails.png`.
- **TAA's neighbourhood clamp** (the user's): the history limited to the 3x3 range of the denoised frame. Exact, it let OIDN's blotches back in on flat walls (`clamp.png`); widened by 15% of the colour, the blotches settle and the trails stay gone (`margin.png`). Off without a denoiser: a noisy frame's range is its noise.
- **The numbers** (two 20 s runs on the orbit, pipeline + OIDN + temporal, 1080p, 1 spp): **33.1 and 34.6 FPS, slowest second 32.5 FPS, slowest frame 33.6 ms.** The GPU passes take ~16 ms; the rest is waiting for OIDN. Graph: `benchmarks/5.7-final/dod`.
- **The Mac, dropped** (the user's decision): no hardware ray tracing, the compute kernel optimized as far as it goes and off, no motion vectors. "It was a good experiment"; real time on the Mac is rasterization, without a dive into Metal.

### 8. What it isn't yet → Interlude 5.5

- Side by side, `captures/stills/*-2-oidn-1spp`, `*-3-oidn-temporal` and `*-4-reference-4096spp` show how far one sample per pixel gets: clean still, close to the reference; in motion, OIDN's blotches move.
- They come from a per-frame denoiser at 1 spp, which the 15% margin lets through. Games solve that with denoisers built for a temporal history (DLSS Ray Reconstruction, NRD) and with better samples (ReSTIR), on scenes far denser than a box with a dragon.
- Next: **Interlude 5.5 — Realism**: DLSS Ray Reconstruction measured against OIDN + Temporal, ReSTIR DI, Bistro or Sponza. Wave 6 stays the rasterizer.

## Numbers in one table

| What | Before | After |
|---|---|---|
| NaN pixels on NVIDIA (4096 spp) | 64 / 54 | 0 |
| OIDN on the Mac, 1080p, host → shared | 158.8 ms | 147.5 ms |
| OIDN on Windows, 1080p, host → shared (balanced) | 58.0 ms | 49.6 ms |
| Moving an object, dragon scene (rebuild) | 81 ms | ~0.003 ms (TLAS) |
| RayTracer, random-objects, software BVH → ray queries | 32.6 ms | 2.8 ms |
| RayTracer, dragon still: compute / ray queries / pipeline | 68.5 ms | 5.14 / 5.13 ms |
| Temporal pass alone, 1080p | — | 1.47 ms (0.60 before the ring) |
| The DoD, dragon orbit, 1080p, 1 spp | target 30 FPS | 33.1 / 34.6 FPS, slowest frame 33.6 ms |

## Pictures worth putting in the article

1. Raw 1 spp → OIDN 1 spp → OIDN + Temporal → 4096 reference, the dragon (`captures/stills/`).
2. The three paths at 4096 samples, identical (`captures/paths-4096/`), with the bar graph of their times.
3. Motion vectors as colour (`captures/story/motion-vectors-dragon`).
4. The satin, then the order reversed (`comparisons/oidn-compare.png`, `order-compare.png`).
5. Trails → exact clamp → 15% margin (`comparisons/trails.png`, `clamp.png`, `margin.png`).
6. The DoD's FPS graph with the axis from 0 (`benchmarks/5.7-final/dod`, `--zero`).
