# Wave 5 — Temporal accumulation and reprojection (Task 5.6, plan, 2026-12-08)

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
| 4 | Wiring: the temporal pass in `Accumulate`'s place before `Denoise`, `Accumulate` kept selectable for comparisons (as the compute path was); the denoiser's albedo and normal guides averaged the same way, or per frame. The sample count (`m_AccumulatedSamples`) from the temporal pass's history length: with Accumulate off it stays at one frame's, so a capture or a recording waiting for N samples never ends (seen 2026-12-08 with `GRAM_CAPTURE="4:…"`) | Claude |
| 5 | Checks: still, captures as `Accumulate`'s apart from noise (the same average, other arithmetic: blending vs the shader); moving, `GRAM_BENCHMARK` on the dragon's orbit and Suzanne's spin, the denoised image compared with and without, no trails; the pass's cost | both |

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
