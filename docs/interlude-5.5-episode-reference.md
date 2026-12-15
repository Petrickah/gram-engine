# Episode 5.5 — reference for the article (2026-12-15)

What happened in Interlude 5.5 (*Realism*), in the order it happened, with the numbers, the bugs and the pictures, so the article can be written without digging through the code. The details behind every line are in `.gram.kanban.md` (Task 5.5.0 and Tasks 5.8, 5.11–5.13) and in five documents:

- `wave-5-temporal-reprojection.md`, section *Task 5.13* (the guides through glass, the temporal pass before the denoiser);
- `interlude-5.5-dlss.md` (DLSS Ray Reconstruction);
- `interlude-5.5-textured-scenes.md` (Sponza and Bistro);
- `interlude-5.5-restir.md` (ReSTIR DI, step by step);
- `interlude-5.5-why-restir.md` (NEE → ReSTIR DI → ReSTIR GI told end to end, with the final measurements).

The pictures named below are in the episode's folder, `build/episode-5.5/` (outside the repo; its `README.md` indexes them). Everything was recorded on Windows 11, an RTX 5060 Ti, Release, 1920x1080.

**Who wrote what**, by the repo's rule:
- **The user** wrote what was new to learn: the transparent guides, Streamline's integration and RR's inputs, bindless textures, the alpha test, bump and normal maps, spec/gloss, Russian roulette, the CDF's binary search, BLAS compaction, the spotlight's cone, all of ReSTIR DI's shaders, the boiling filter, and ReSTIR GI's temporal and spatial reuse.
- **Claude** wrote the plumbing: the downloads, Streamline's DLLs and swapchain proxies, the `.mtl` reading, the lights as entities, the reservoirs and the frame's stages, the in-place scene switch, ReSTIR GI's candidate and composition, the measurements, and the debugging hunts.
- **DLSS RR and OIDN are libraries:** the article says "integrated", not "wrote".

## The arc in one paragraph

Wave 5 ended at 30 FPS on a Cornell box with a dragon. The image was clean when still, but OIDN's blotches crawled over the walls in motion. Interlude 5.5 asked for three things: no blotches in motion, many lights at one sample per pixel, and a scene as dense as a game's. A denoiser built for time (DLSS Ray Reconstruction) answered the first, at three times the frame rate. Sponza and Bistro answered the third: 2.8 M triangles, 160 textures, 52 lamps, 4000 glowing triangles. That made the second one urgent, because one sample per pixel on Bistro was mostly black. ReSTIR DI cut the raw error of a frame in half by choosing better which light to trace, and ReSTIR GI did the same for the light that bounces. Each step was checked against the path tracer's converged image, and that checking found most of the interlude's bugs.

## Chapters, with what to tell

### 1. Where Wave 5 left the image (Task 5.5.0, 2026-12-08)

- The DoD was met (33–35 FPS), but in motion OIDN's blotches moved. OIDN is a per-frame denoiser fed 1 spp, and the temporal pass's clamp, widened by 15% against trails, let them through.
- One sun over a dragon is far from a game's scene.
- **The interlude's three goals:**
  - the blotches gone in motion, without trails;
  - many lights at 1 spp;
  - a scene with a game's density.

### 2. Clean guides, and a temporal pass before the denoiser (Task 5.13, 2026-12-09)

- **The pane in front of the box:** OIDN was given the pane as its guides, a flat white surface, while the colour showed the dragon behind it. Two fixes (the user's):
  - the guides follow the colour ray's own choice;
  - then `TransparentGuides` walks through up to 4 see-through layers, each weighted by its share (the pane 25%, the dragon 75%). Clean in one frame.
- **A second temporal pass, before OIDN, on the noisy frame:**
  - *Bilinear history:* a coarse grain, since blended noise is correlated and OIDN keeps it as texture.
  - *Nearest-pixel history:* smooth walls.
- **The best OIDN gives:** both passes, 30.6 FPS on the dragon's orbit, and still blotchy in motion. That became the baseline for RR.

### 3. DLSS Ray Reconstruction (Task 5.8, 2026-12-09/10)

- **What it is:** denoising and upscaling in one network that keeps its own history. It takes the 1-spp frame at a lower resolution, the guides (diffuse and specular albedo, normal + roughness, depth, motion) and one jitter per frame.
- **The gate:** NVIDIA's forums said RR needs an application ID from NVIDIA. It didn't: `slIsFeatureSupported` returned `eOk` with a custom engine type. A good opening.
- **Bugs worth a sentence:**
  - Streamline's extension names were pointers into its DLL, and a `std::string` copy dangled.
  - **The jitter had the wrong sign on both axes.** A still image shook, and the sign was found by flipping each axis live.
  - **A crash on exit after every RR run:** the manual hooking requires the swapchain calls to go through Streamline's proxies. Six function pointers later, a clean shutdown.
- **The numbers** (the dragon's orbit, 1080p out):

  | Chain | FPS |
  |---|---|
  | OIDN + temporal | 29.2 |
  | RR DLAA | 55.6 |
  | RR Quality | 89.6 |
  | RR Ultra Performance | 176.2 |

  No trails, even from 640x360. **Goal 1 met.**
- Pictures: `captures/5.8-first-look/` (the first frame is already clean), `captures/5.8-measured/`.

### 4. Sponza and Bistro (Task 5.12, 2026-12-11/12)

- **The scenes:**
  - Crytek's Sponza: 262 k triangles;
  - Amazon Lumberyard's Bistro: 2.8 M triangles outside, 1 M inside.

  Both come from McGuire's archive, CC BY, downloaded at configure time.
- **The loader learned other exporters:**
  - 3ds Max's `g` groups;
  - materials switching inside a group;
  - centimetres;
  - `Tf 1 1 1` that isn't glass;
  - a grey `map_Kd` on glass meant for alpha blending.
- **Textures, bindless** (the user's): every texture in one descriptor array, sampled through `NonUniformResourceIndex`. Also an any-hit alpha test, bump and normal maps, and CryEngine's spec/gloss, read only after measuring the pixels.
- **The frame-time story:** Bistro's exterior cost **760 ms** a frame. The cause wasn't the textures or the geometry, but `SampleLight` walking 4096 area lights linearly at every hit. A binary search took it to **21.9 ms** (38 FPS with RR Quality).
- **Light:** textured, Bistro still looked like night, because a glowing texture isn't a light. The lamps became entities:
  - 35 point lights, 17 spotlights and the sky's sun;
  - each spotlight's direction found by splitting its lens into parts (`SplitLens`);
  - a colour-temperature slider (a black body, 1000–12 000 K).
- **Goal 3 met.** It opened goal 2 wide: NEE among 52 lamps and 4000 glowing triangles.

### 5. ReSTIR DI (Task 5.11, 2026-12-12 to 12-15) — the longest chapter

- **The problem in one picture:** NEE at 1 spp, mostly black dots (`comparisons/restir-raw-1spp.png`, top left). It picks one light at random, and most are behind walls.
- **The steps** (the user's shaders, `interlude-5.5-restir.md`):
  1. **The indirect clamp:** the wine glasses' fireflies.
  2. **`SampleLight` split** into a pick and an evaluation.
  3. **RIS with 32 candidates:** −15% raw RMSE, −19% after OIDN, +7% of the time.
  4. **Temporal reuse.**
  5. **Spatial reuse.**
- **The frame split into stages:** four raygen shaders in one pipeline (primary rays into a visibility buffer, RIS + temporal, spatial, shading). RIS + temporal went from 26.6 to 21.9 ms on the way.
- **The detective story: `if (blocked) reservoirBlocked = true;`.** Written as an assignment, the flag was right; written as an `if`, it was wrong in ~88% of pixels, so the shading had been emptying nearly every reservoir. No reason was found in the source. With the flag fixed, temporal reuse finally worked: raw RMSE 49 → 29.
- **Initial visibility** (RTXDI's): trace the winner before it becomes history, +1.2 ms.
- **A search for nondeterminism:** two identical runs differed in 0.45% of pixels (RIS) up to 54% (spatial, where feedback grows it).
  - Every stage was traced twice in one frame and compared bit by bit; the SPIR-V's `OpUndef`s, the barriers and the CPU's bytes were checked.
  - Nothing found. The rest was accepted as the measurement's noise floor (~2%), and the user called them "little happy accidents".
- **The boiling filter** (the user's): a reservoir far above its GPU wave's mean is dropped. Set to 0.7 by eye in motion with RR: the boiling lights on the façades disappear.
- Pictures: `comparisons/restir-raw-1spp.png`, `restir-raw-1spp-detail.png` (the brick building: NEE's dots against DI's readable façade).

### 6. ReSTIR GI (Task 5.11, 2026-12-15)

- **Why:** DI fixes the light straight from the lamps. The light bouncing off lit walls (the arcade's glow, the cobbles lit by the façades) still came from NEE at the next bounces.
- **The sample:** the point x_s the first bounce reached, and the light L_o leaving it.
  - Claude wrote the capture and the composition.
  - The user wrote the temporal reuse, and the spatial reuse with the Jacobian (the distance and angle correction) and a shadow ray.
- **Two bugs, and how they were found:**
  - **The glowing window frames:** a wall borrowed the window pane's reservoir. Its weight was built for glass, where the opaque part is rare. Fix: only neighbours with the same material (`comparisons/gi-windows-glow.png`).
  - **The Cornell box +13%:** found by a correctness test, a suggestion from outside the project: the furnace and the Cornell box, accumulated without clamp or boiling, against the path tracer.
    - The elimination: a constant target, a 1-frame history and another seed didn't change it. Without history it vanished, and with the raw candidate as history it was fine.
    - The cause: a path that went through glass kept M = 0 instead of 1, so the history came through undiluted and the bounce was counted twice. One line.
    - After it, all three scenes within 0.4% (`comparisons/gi-cornell-bug.png`).
  - **The dots on the doorstep, the kerb and the scooter (step 10):** seen by the user through RR once GI became the default.
    - Fireflies held in the history: the candidate is now clamped like the path.
    - Surfaces GI can't reuse (smooth, glass, transparent) counted as empty frames for their neighbours, and got their bounce twice: the doorstep's riser lost 18%, the far panes gained 4–8%.
    - Fix: GI only on rough, opaque surfaces; elsewhere the path keeps its own bounce.
    - After it, all three scenes within 0.6% of the path tracer, and the doorstep clean through RR.
- **The result:** see the table below. GI brings back the ~3% that DI's combination darkens. With RR, DI temporal + GI is the closest image to the truth measured, at 29.3 FPS.

### 7. Switching scenes without restarting (2026-12-15)

- **The bug:** after a scene change from the editor's menu, DLSS was gone. The switch restarted the application in the same process, and a second `slInit` crashed inside Streamline.
- **The fix, the user's idea:** reload only the scene. Empty the World and the mesh store, populate again, rebind the sky and the textures. The renderer, Streamline and every panel setting stay. Sponza → Cornell → Bistro → Sponza: no validation errors, RR stays on, and VRAM goes back to 1449 MiB.
- **What it exposed:** Bistro takes 23 s to load in Release and 92 s in Debug, and the window turns "Not Responding" meanwhile. That became Task 5.16.

### 8. Where it ends

- **The three goals are met:** RR (no blotches, no trails), ReSTIR DI and GI (many lights, and their bounce, at 1 spp), Sponza and Bistro.
- **The honest caveat for the article:** on a *still* camera, both denoisers already hide most of NEE's noise. With OIDN + temporal, NEE and ReSTIR measure the same. ReSTIR's raw gain (an RMSE of 58 → 29) matters most in motion, where the denoiser's history is thrown away. That's where the defaults were chosen, by eye, not by the table.
- **Left in the interlude's column, optional:**
  - 5.16: Bistro's loading;
  - 5.17: Bistro's frame rate (ray tracing is 25–31 of 29–35 ms);
  - 5.15: auto exposure;
  - 5.14: the spheres in hardware.
- **Open for ReSTIR:** the unbiased combination (MIS weights instead of 1/M).
- **Next:** Wave 6, the rasterizer.

## Numbers in one table

| What | Before | After |
|---|---|---|
| The dragon's orbit, OIDN + temporal → RR Quality | 29.2 FPS | 89.6 FPS (Ultra Performance 176) |
| Bistro exterior's frame, linear → binary search of the area lights | 760 ms | 21.9 ms |
| Bistro exterior, 1-spp raw RMSE: NEE → ReSTIR DI temporal | 58.53 | 30.80 |
| … → + ReSTIR GI spatial | 30.80 | 28.80 (27.85 after step 10) |
| Bistro exterior, 1 spp + DLSS RR, RMSE: NEE → DI temporal + GI | 19.36 | 17.73 (18.25 after step 10) |
| Bistro exterior, 1 spp + OIDN + temporal, RMSE: NEE → DI temporal + GI | 14.82 | 15.10 |
| Pixels with a wrong "blocked" flag | ~88% | 0% |
| ReSTIR GI on the Cornell box, 256 spp (path tracer: 68.24) | 77.16 (+13%) | 68.22 |
| Bistro's doorstep riser, 128 spp, GI temporal (GI off: 60.12) | 49.23 | 60.12 |
| Bistro exterior, RR Quality: NEE → DI temporal + GI spatial | 35.0 FPS | 29.3 FPS |
| Bistro's loading, Release / Debug | — | 23 s / 92 s (Task 5.16) |

## Pictures worth putting in the article

1. The pane's guides, before and after `TransparentGuides` (Task 5.13).
2. RR's first frame against OIDN's (`captures/5.8-first-look/dragon-1-*`, `dragon-2-*`), and the FPS bars of `captures/5.8-measured/`.
3. Bistro before its lamps were lights (night) and after: to be captured if the article wants it (Task 5.12 kept none).
4. **NEE → ReSTIR DI → DI + GI → reference**, raw at 1 spp (`comparisons/restir-raw-1spp.png`, and the close-up `restir-raw-1spp-detail.png`). The strongest picture of the episode.
5. The same four through DLSS RR (`comparisons/restir-rr.png`): close to each other. The caveat in one image.
6. The glowing window frames, before and after (`comparisons/gi-windows-glow.png`).
7. The Cornell box: GI off, GI with the bug, GI fixed (`comparisons/gi-cornell-bug.png`).
8. **To record (the user's):** a short clip in motion, NEE against DI temporal + GI through RR. What the still pictures can't show.
