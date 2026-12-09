# Wave 5 — Temporal accumulation and reprojection (Task 5.6, done 2026-12-08)

## The problem

`Accumulate` averages the frames while nothing moves. Any change restarts it: the camera, an instance, a sphere. In motion, then, the denoiser gets a 1-sample frame every frame, and OIDN, which denoises each frame on its own, makes a different guess each time, so the image flickers.

The fix is to keep a **history** through motion:
- For each pixel, find where its point was in the previous frame. This is **reprojection**, and the offset between the two positions is the **motion vector**.
- Read the old color there, and blend it with the new frame.
- Throw the history away where the point wasn't visible before (a **disocclusion**: what Suzanne uncovers as she turns), or where what's there is something else.

When nothing moves, every point stays where it was and the history length grows without a cap. That is exactly `Accumulate`'s running average, so the temporal pass generalizes it.

Done when (from the kanban): in the repeatable motion the noise drops, and no old silhouette of Suzanne or old camera frame is left as a trail.

## Steps

| # | What | Who |
|---|------|-----|
| 1 | The inputs. The previous values: the camera's (`prev_position`, `prev_right`, `prev_up`, `prev_forward` in the uniform), each instance's `PrevObjectToWorld`, each sphere's `prev_position`; the first frame and a scene change have previous = current. `HitRecord` learns what it hit (an instance, a sphere, or nothing). A `motion` output. A fixed time step while recording (`time = frame / fps`), so a moving benchmark shows the same frames every run. The temporal pass's `.pass.ron` (a compute pass: the history read and written by the same shader), its C++ pass with the history images, and an empty shader that copies the frame through | Claude — **done 2026-12-08** (below) |
| 2 | **Motion vectors**, in the raygen. From `PrimaryHit`'s point `P`, its position one frame ago: through the instance (`PrevObjectToWorld * WorldToObject * P`), the sphere (`P - position + prev_position`), or `P` itself; then into the previous camera. For the sky, only the camera's rotation counts (a direction, not a point). Written as `pixel - previous pixel`, and shown in a debug view | user — **done 2026-12-08** |
| 3 | **The temporal pass.** Read the history at the previous pixel (bilinear: it rarely lands on a pixel's centre), check it (outside the image; depth or normal too different from what was there: a disocclusion), blend with `1 / (n + 1)`, where `n` is the pixel's history length kept in alpha, capped while anything moves (a setting, around 16–32: older frames would leave trails) and uncapped when everything is still. Write the result and the new history | user — **done 2026-12-08** |
| 4 | Wiring: the temporal pass in `Accumulate`'s place before `Denoise`, `Accumulate` kept selectable for comparisons (as the compute path was); the denoiser's albedo and normal guides averaged the same way, or per frame. The sample count (`m_AccumulatedSamples`) from the temporal pass's history length: with Accumulate off it stays at one frame's, so a capture or a recording waiting for N samples never ends (seen 2026-12-08 with `GRAM_CAPTURE="4:…"`) | Claude — **done 2026-12-08** |
| 5 | Checks: still, captures as `Accumulate`'s apart from noise (the same average, other arithmetic: blending vs the shader); moving, `GRAM_BENCHMARK` on the dragon's orbit and Suzanne's spin, the denoised image compared with and without, no trails; the pass's cost | both — **done 2026-12-08** |

## Notes

- **Why the camera's own vectors, not a matrix.** The ray tracer's camera is `position`, `right`, `up`, `forward`, `tan_half_fov_y` and `aspect` (`CalculateRay`). A point `P` lands in it at `d = P - position`, `z = dot(d, forward)`, `ndc = (dot(d, right) / (z * aspect * tanHalfFovY), dot(d, up) / (z * tanHalfFovY))`. The previous camera is the same formula with the previous vectors.
- **Which point.** `PrimaryHit`'s pinhole ray through the pixel's centre, which the depth output already uses. The samples' own rays are jittered and go through the lens, so their first hits vary within the pixel.
- **Glass and mirrors.** What a reflection or a refraction shows moves differently from the surface. The motion vector is the surface's, so a reflection smears a little in motion. Every real-time path tracer accepts this at first; the history cap keeps it short.
- **Later, optional:** a variance estimate and an à-trous filter (SVGF, Schied et al. 2017) as a spatial denoiser of our own; the same motion vectors feed FSR 2.2 (5.9) and DLSS (5.8).

## Step 1 (done, 2026-12-08)

- **The previous values.** The uniform's `prev_position`, `prev_right`, `prev_up` and `prev_forward` hold the camera as the last frame drew it. `RayTracingScene::UpdateParams` keeps it in `m_LastCamera`; on the first frame the previous camera is the current one. `InstanceData::PrevObjectToWorld` and `SphereData::PrevPosition` are filled by `PackScene`: each element gets its own value from last frame, found by its place in the World's order before any tree reorders it. A list that grew or shrank, or an instance whose geometry changed, gets previous = current. The packed copies keep these fields zero, so the change detection still sees only motion. When nothing changed, the uploaded arrays get previous = current, so a motion that has stopped isn't left in them.
- **What was hit.** `HitRecord` has `Instance` and `Sphere`, each an index into `Instances` or `Spheres`, or `g_NoObject`. Every walk sets them: `HitSpheres` and `HitBVH` for the spheres, `HitInstances`, `HitInstancesInline` and the pipeline's `HitInstancesPipeline` for the meshes.
- **The `motion` output** (`rgba32f`, the scene's fifth) is bound by `Bind`. Nothing writes it yet: step 2 does.
- **The temporal pass.** `Temporal.pass.ron` is a compute pass. Its uniform holds `reset`, `moving`, `max_history` and `depth_tolerance`. It samples this frame's `color`, `motion` and `depth`, plus last frame's `history` (alpha: the history length) and `history_depth`, and writes `result`. Two history images that swapped every frame would have needed different descriptors per frame, so after the dispatch `TemporalPass` copies `result` into `history` and the scene's depth into `history_depth` instead (two blits, nearest). `Temporal.hlsl` copies the frame through for now.
- **Where it sits.** It writes into Accumulate's output (which is now also a storage image), so Denoise and the passes after it read whichever of the two ran. It is off by default. To try it, turn Accumulate off and Temporal on in the Profiler panel, or use `GRAM_DISABLE_PASSES=Accumulate GRAM_ENABLE_PASSES=Temporal` (the new variable for the other direction). Disabled, it marks its history stale, so it starts over when enabled again. Its fill lambda sets `moving` from `RayTracingScene::HasChanged()` and takes `MaxHistory` (32) and `DepthTolerance` (5%) from `main.cpp`'s `m_Temporal`.
- **Fixed time step.** With `GRAM_BENCHMARK`, `GameAPILoader::SetFixedTimeStep(1/60)` advances the game by 1/60 s per frame, so frame N shows the same scene on every run.

Checked: the dragon at 64 samples through Accumulate as before, and one frame through the temporal pass, both with the validation layers quiet.

## Steps 2–3 (done, 2026-12-08, the user's)

- **Motion vectors** (`RayTracing.hlsl`'s `RayGen`, the pipeline path only: the compute kernel doesn't write `motion`). `PrevCameraProjection(d, size, valid)` projects a vector from the previous camera's position into the previous image, `valid` when it was in front (`z > 0`). Callers pass `prevP - Params.PrevPosition` for a point (a sphere's or an instance's, as in step 2's row) and the primary ray's direction for the sky. Written as `pixel + 0.5 - previous pixel`, `w` = valid.
  - The debug view, `abs(motion) * 0.1` in place of the image: black everywhere while paused. On book, every bobbing sphere one flat green (a translation along y; nearly black at the top or bottom of its cos), the ground and the sky black. On the dragon's orbit, mostly red (horizontal), the sky brightest, and black vertical bands on the side walls: the camera turns around the dragon, so points at its depth stay put in the image, nearer ones slide one way and farther ones the other, and `abs` shows the zero crossing as black.
  - The first version passed the previous world position itself, without subtracting the previous camera's position: wrong for any camera away from the origin, even still.
- **The temporal pass** (`Temporal.hlsl`). `Reset` writes this frame alone. Otherwise the history is sampled bilinearly at `prevPixel = pixel + 0.5 - motion`, and kept when the point was in front of the previous camera, inside the image, and at a depth within `DepthTolerance` (5%) of this frame's (the history's depth sampled bilinearly too, so an edge between depths fails it: conservative). `n` = the history's alpha, or 0 when rejected; capped to `MaxHistory` while `Moving`; the result is `lerp(history, color, 1 / (n + 1))` with alpha `n + 1`. A rejection view (red where the history was dropped) shows only the box's silhouette against the sky while the camera orbits.
- **Seen in motion** (dragon, Accumulate and Denoise off): less noise than one frame, still some; a slight motion blur; on the glass, fireflies look like impurities carried by the surface. Expected, and for later:
  - The blur: the history is resampled bilinearly every frame, and each resample softens it a little, over up to 32 frames. The usual cures are a sharper history filter (Catmull–Rom, 5 or 9 taps) and a shorter cap while moving.
  - The glass: a reflection or a refraction moves differently from the surface, and the motion vector is the surface's (Notes, *Glass and mirrors*). A firefly kept for up to 32 frames then looks stuck to it.
  - Neighbourhood clamping (the history clamped to this frame's 3x3 colour range, as in TAA) fixes lag in raster TAA but helps little at 1 sample per pixel, where the neighbourhood is mostly noise. The denoiser in step 4 does the rest.

## Step 4 (done, 2026-12-08)

- **One of the two.** `main.cpp`'s `UseTemporal(bool)` enables Temporal or Accumulate and disables the other (both write the same image), then restarts the accumulation. It's chosen by the *Debug/Accumulation* panel (two radio buttons, plus *Max history* and *Depth tolerance*, and the history's length), or by `GRAM_ACCUMULATION=accumulate|temporal`. The default is Temporal on the `pipeline` path, the only one writing motion vectors (on the compute paths `motion`'s `w` stays 0, so every pixel's history is rejected: one frame, as the panel says). The Profiler's checkboxes and `GRAM_DISABLE_PASSES`/`GRAM_ENABLE_PASSES` still override it.
- **The sample count.** The temporal fill counts the history's length as the shader does where nothing is rejected: 1 after a reset, else one more each frame, capped to `MaxHistory` while anything moves. `m_AccumulatedSamples` is that times the samples per frame, and the fill calls `UpdateCapture`, as Accumulate's does. A capture waiting for N samples ends again on a still scene. While anything moves the count stays at `(MaxHistory + 1) * samples`, so a recording *until a sample count* only makes sense still. `RestartAccumulation` (a recording's start, Take Picture) restarts the history too (`m_Temporal.Restart`).
- **Accumulate's bypass** no longer copied its input into the output while Temporal wrote it (0.29 ms → 0). Undone when the order was reversed (below): the denoiser needs the frame.
- **The denoiser's guides** are each frame's own with Temporal (the ray tracer's `AccumulatedFrames` is 0 while Accumulate is disabled). The first hit's albedo and normal are nearly noise-free at one sample, and averaging them would need a reprojected history of their own.
- **The benchmark setting** `accumulation`: `temporal, max history 32, depth tolerance 5%`, `accumulate` or `none`.

Checked (Release, RTX 5060 Ti, dragon, Denoise off):
- **Still, 64-sample captures.** Both end (`capture_frames` 64). Temporal against Accumulate: a mean difference of 0.24 per 8-bit channel. About 0.2% of the pixels differ by up to 88, all in noisy places; the cause isn't confirmed, but a frame offset between the two averages would explain it.
- **Moving, 5 s recordings.** Temporal costs 0.60 ms, Accumulate 0.29, for 106 and 113 FPS. With OIDN on, the profiler showed Temporal at 2–2.6 ms and the other passes' times jumping too: the denoiser's asynchronous work overlaps them.

## After step 4: glass, edges and the denoiser (2026-12-08)

- **Glass in front.** Both Cornell boxes have a `FrontGlass` pane (`d 0.25`, `Tf 1`). The primary hit was the pane, so the motion vectors and the depth were the pane's for everything seen through it. The history of the whole interior was read from the wrong place and never rejected, which showed as ghosts of the dragon. `PrimaryHit` now goes through smooth glass and mostly transparent surfaces (`Transmission > 0 && Roughness < 0.1`, or `Transparency > 0.5`, the rule the denoiser's guides follow): the same ray, `tmin` moved past the surface, up to 4 layers, one `HitScene` call site in a loop. The depth output and the post-process depth of field see the surface behind the pane too (the user's).
- **The motion's end** restarts the history (`main.cpp`'s temporal fill, `m_Temporal.WasMoving`, Claude's). What the history kept of the motion, its trails and its blur, otherwise stayed for hundreds of frames, its weight shrinking only as `1/n`.
- **Edges.** A bilinear history depth across a silhouette is a depth nothing has, so every edge pixel was rejected each frame and stayed at one sample. The fleas gathered along the outlines. `Temporal.hlsl` now loads the 4 history pixels around `prevPixel`, keeps those whose own depth matches, and averages the kept ones with their bilinear weights, as SVGF does (the user's).
- **The denoiser on the temporal image doesn't work in motion.** Release captures, dragon, Denoise on:
  - Accumulate moving: one sample a frame, and OIDN cleans it, if blotchy and flickering.
  - Temporal moving: OIDN leaves a satin-like grain.
  - Temporal still: clean.

  The reprojected history is resampled between pixels every frame, so its noise is spatially correlated: soft specks instead of independent grains. OIDN is trained on independent per-pixel noise and keeps the specks as texture. Still, the motion is 0 and the reads land on pixel centres, so nothing is mixed. Real-time denoisers (SVGF, NRD, DLSS Ray Reconstruction) have a spatial filter made for the history's output; OIDN doesn't. Decided with the user: the order is reversed, OIDN on the current frame and the temporal pass after it, on the denoised image, for stability.

## The order reversed: the denoiser, then the temporal pass (2026-12-08, Claude)

- **Where.** The temporal pass is added after `Denoise` and reads its output, the denoised frame (`clean`: the accumulated color where OIDN isn't linked). It writes its own image, copied back into `clean` after the dispatch, so `DepthOfField` and the passes after it read the same image whether it runs or not. With Temporal, Accumulate is disabled and copies the frame through to the denoiser (its bypass counts no samples then). OIDN gets one frame's independent noise, which it removes; the temporal pass only keeps the denoised frames from flickering.
- **The denoiser's latency.** At frame N, `DenoisePass` outputs frame N - 2's image (sync) or N - 3's (async, the default), on both its paths: `GetLatency()`. The temporal pass's color is that frame's, so its motion vectors, its depth and its `Moving` must be too. `TemporalPass` keeps the last 4 frames' motion and depth in a ring (copied every frame), hands the shader the ones `latency` frames old (`m_DelayedMotion`, `m_DelayedDepth`), and keeps `Moving` the same way. The history depth is the delayed depth the result was made with. A change of latency (the denoiser switched off or on, async toggled) restarts the history, and so does a ring not yet `latency` frames full (the first frames, after a bypass). The panel shows the latency.
- **The count and the reset moved into the pass.** `TemporalPass::Fill` decides the reset (a new history image, a restart asked by the game, the delayed motion's end, the ring not full yet) and counts the history's length (`GetHistoryFrames`); `SetOnFrame` hands it to `main.cpp` for `m_AccumulatedSamples` and the capture. The game's fill now only gives this frame's `Moving`, a restart request and the settings.
- **Copies, not blits.** The ring's, the history's and the write-back copies are `copyImage` (same size and format), a blit only if the sizes ever differ. Disabled, the pass records nothing; the ring and the history start over when it's enabled again.

Checked (Release, RTX 5060 Ti, dragon orbiting, 1920x1080, 1 spp; Debug with the validation layers quiet, a 40-sample capture ending):
- **Images, Denoise on.** Moving with Temporal: clean and smooth, no ghosts, Suzanne slightly soft. Accumulate moving: blotchy, as OIDN on one frame is. Temporal still: clean.
- **Costs, 5 s recordings, ms.**

  | | RayTracing | Denoise | Temporal | frame | FPS |
  |---|---|---|---|---|---|
  | Temporal + Denoise | 6.54 | 3.96 | 2.96 | 30.8 | 32.5 |
  | Accumulate + Denoise | 5.99 | 3.98 | 0 | 29.4 | 34.0 |
  | Temporal, no denoiser | 5.09 | — | 1.47 | 10.3 | 97.2 |
  | Accumulate, no denoiser | 5.02 | — | 0 | 8.9 | 111.8 |

  Temporal costs 1.47 ms alone: the dispatch plus 7 copies of 1080p float images, the ring's 4 included. With OIDN running alongside, the profiler puts it at ~3 ms. The frame is OIDN's: ~30 ms with it, ~10 without. Smaller formats for the ring (motion in `rg16f`) would cut the copies if it matters.

## Step 5 and the close (2026-12-08)

The user's check in the editor, still and moving, with the front glass and without it (hidden through its mesh index):
- the noise is gone in motion, and nothing sparkles;
- surfaces are smooth;
- through the glass the scene reads as a shop window, its light diffuse over what's inside;
- slight motion trails remain on the dragon.

The recordings and captures above are the measured part. Task 5.6 is closed with that. For later, if the trails matter: a sharper history filter (Catmull–Rom), a shorter cap while moving, or a clamp of the history to the denoised frame's neighbourhood (TAA's), which works on a clean image where it didn't on a noisy one.

## The neighbourhood clamp (Task 5.7, 2026-12-08)

The DoD's recordings showed trails at the orbit's full speed, with the denoiser on or off, so they came from this pass, not from the denoiser's latency. Their cause is the edges. An edge pixel's colour is blended (antialiasing, the lens's blur) while its depth is the surface behind, so the depth test keeps the blend, and that surface's motion drags it.

The fix is TAA's: in motion, the history is clamped to the range of the denoised frame's 3x3 neighbourhood (the user's). On a flat wall that range is nearly zero, so an exact clamp let OIDN's frame-to-frame blotches back in. It is widened by `clamp_margin` times the range's top (15% by default, the *Debug/Accumulation* panel's *Clamp margin*). `main.cpp` passes -1, no clamp, when the denoiser is off: a noisy frame's range is its noise. Results in `docs/wave-5-real-time.md`, *The DoD, measured*.

## Task 5.13: the guides through the pane, and a temporal pass before the denoiser (2026-12-09)

**The guides.** The Cornell box's front pane is rough glass (`Pr 0.5`) and mostly transparent (`d 0.25`). `RayColor` gave OIDN the pane as its guides, a flat white surface with one normal over the whole box, while the color showed the dragon through it. The fix is the user's, in two steps (`PathTracing.hlsli`):
- **A:** the guides are fixed only once `Scatter` doesn't pass through (`passThrough`), so they follow the color ray's own choice. On a still image the accumulated guides average to the right mix. In motion each frame's are noisy (pane or dragon, at random), and OIDN blotched behind the pane.
- **B:** at the camera's first hit on a see-through surface, `TransparentGuides` walks the same ray straight through up to 4 layers, adding each one's albedo and normal in its share (`1 - Transparency` of what is left). The pane gets 25%, what's behind it 75%: clean in one frame.

**The color.** With clean guides the blotches left in motion are OIDN's own, from a 1-spp color. Accumulate fixes them still, but it restarts on every motion. So a second `TemporalPass` now runs before the denoiser, on the noisy frame (Claude's plumbing):
- **Name:** `TemporalBefore`, so the profiler and `GRAM_DISABLE_PASSES` tell the two apart.
- **No latency:** the frame is this one.
- **No clamp:** a noisy frame's 3x3 range is its noise.
- **Where it writes:** back into Accumulate's output, which the denoiser reads.

`GRAM_TEMPORAL_ORDER=after|before|both` and the *Debug/Accumulation* panel's *Order* choose where the passes run. *Max history before* caps the first one's history separately.

**Nearest or bilinear.** The uniform's `nearest_history` (the user's code in `Temporal.hlsl`): with 1, the history is read from the one pixel nearest the point's last place, with its depth test, instead of 4 blended. `GRAM_TEMPORAL_NEAREST=0|1` sets it. The same pass before OIDN gives two different results:
- **Bilinear:** a coarse grain, worse than 5.6's satin. The blended history's noise is correlated between neighbours, and OIDN keeps it as texture.
- **Nearest:** each pixel keeps its own average, its noise uncorrelated, and OIDN removes it. The walls come out smooth.

The price is trails at the edges: without a clamp, the nearest pixel drags them along. A short history before (4 frames) keeps them short, and the clamp of the pass after the denoiser cuts the rest.

**Measured** (Release, RTX 5060 Ti, the dragon's orbit, 1080p, 1 spp; 5 s each, `benchmarks/5.13-order/`, the last frame's capture beside each):

| Order | RayTracing ms | frame ms | FPS |
|---|---|---|---|
| Accumulate + OIDN (one frame) | 8.6 | 30.3 | 33.0 |
| after (5.6) | 11.3 | 31.4 | 31.8 |
| before, bilinear | 10.1 | 32.0 | 31.3 |
| before, nearest | 11.3 | 31.5 | 31.7 |
| both, nearest | 11.8 | 33.6 | 29.7 |
| **both, nearest, 4 before, 32 after (10 s, the default)** | 11.0 | 32.7 | **30.6**, slowest frame 36.4 ms |

RayTracing is about 4 ms above the DoD's 6.5. That is most likely the guides' extra rays, since the pane covers the whole box; OIDN's asynchronous work overlapping it may account for part of it.

**The user's live test** decided the default: both passes, nearest, 4 frames before the denoiser and 32 after. It is the best OIDN gives here, right at the DoD's 30 FPS, and the baseline DLSS Ray Reconstruction (5.8) is measured against.

**Upscaling.** SSAA (*Render scale* 200%) improves the image further, at 4× the pixels for every pass. FSR 1, spatial only, makes it worse. Quality at a lower cost needs a temporal upscaler (DLSS, FSR 2.2: 5.8, 5.9).
