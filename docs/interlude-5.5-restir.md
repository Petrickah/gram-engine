# Interlude 5.5 — ReSTIR DI (Task 5.11, plan, 2026-12-12)

**Where it is:**

| Step | State |
|---|---|
| 0. Plumbing: reservoirs, history, uniform, panel | Done 2026-12-12 (Claude) |
| 1. The indirect clamp (the wine glasses' fireflies) | The user's, next |
| 2. `SampleLight` split: pick a sample, evaluate it | The user's |
| 3. RIS at the first hit: M candidates, one shadow ray | The user's |
| 4. Temporal reuse | The user's |
| 5. Spatial reuse | The user's shader, a second dispatch (Claude's plumbing) |
| 6. Measurements on Bistro's exterior | Both |

Bistro's exterior has 35 point lights, 17 spots and the sun. On top of those come ~4000 emissive triangles as area lights. At every opaque hit, `SampleLight` picks one group uniformly (one explicit light, or the area lights as a whole). It then casts one shadow ray to it. Most picks are a lamp far behind a wall or across the street, which contributes nothing, so the image stays noisy wherever many lights compete.

ReSTIR DI (Bitterli et al. 2020, *Spatiotemporal reservoir resampling for real-time ray tracing with dynamic direct lighting*) makes a better pick for the same one shadow ray. It applies only to the first hit; the deeper bounces keep NEE.

- **RIS:** look at many candidates cheaply, without shadow rays, and keep one in proportion to how much light it would bring.
- **Temporal reuse:** keep that choice from frame to frame through the motion vectors, so a good light found once keeps being used.
- **Spatial reuse:** borrow the choices of neighbouring pixels.

Who writes what: the shaders are the user's (`PathTracing.hlsli`, `RayTracing.hlsl`). The reservoirs, their history, the uniform and the panel are Claude's plumbing.

## The plumbing (done)

- **`RayTracing.pass.ron`, the uniform:**
  - `light_sampling`: 0 NEE, 1 RIS, 2 RIS + temporal;
  - `restir_candidates` (M, 32 by default);
  - `restir_max_history`: last frame's M capped at this many times this frame's, 20 by default;
  - `restir_reset`: 1 when the history holds nothing usable;
  - `indirect_clamp`: 0 means off.
- **Four storage images, `Rgba32f`, at the outputs' size:**
  - `Reservoir` and `ReservoirSurface` (this frame's, written by the shader);
  - `PrevReservoir` and `PrevReservoirSurface` (last frame's, read only).

  The layout of their 8 floats is the shader's. Suggested: `Reservoir` = (light index, the sample's xyz), `ReservoirSurface` = (W, M, depth, spare).
  - **The light index** is written as a float value (`float(index)`), never its bits through `asfloat`. A small integer's bits are a denormal, which the image write flushes to 0.
- **The history:** after the dispatch, `RayTracingScene::CopyReservoirs` copies this frame's images into `Prev*`. It is called from `RayTracingPass::OnRecord`, and from the compute path's too. NEE copies nothing.
- **`restir_reset` is 1 when:**
  - last frame didn't copy (the first frame, or NEE);
  - the images were recreated (a resize, a render scale, RR's mode);
  - the light count changed (a reservoir keeps an index);
  - the mode changed.

  A camera move doesn't reset: following the point is the shader's job.
- **The panel:**
  - a *Light sampling* header (Mode, Candidates, History) after *Lights*;
  - *Indirect clamp* under *Quality*.
- **`GRAM_LIGHT_SAMPLING=nee|ris|temporal`**, and the benchmark settings `light_sampling` and `indirect_clamp`.
- **Checked:** the dragon in NEE and in temporal mode captures identical bit for bit. The shader reads none of it yet, and the copies don't disturb the image.

## Step 1: the indirect clamp

The wine glasses sparkle: a diffuse path through smooth glass now and then finds the sun or a lamp. That sample is thousands of times brighter than its neighbours, and the denoiser keeps it. The common fix is to cap what a sample brings after the first bounce:

- keep the light gathered at bounce 0 (`direct`) apart from what comes later (`indirect`);
- at the end, when `Params.IndirectClamp > 0` and `Luminance(indirect)` is over it, scale `indirect` down to it, keeping its colour;
- return `direct + indirect`.

It is biased: it darkens what it cuts. Every real-time path tracer makes that trade.

## Step 2: a light sample you can evaluate again

RIS needs a candidate's light without its shadow ray. Temporal and spatial reuse need to evaluate the same sample again from another surface point. So `SampleLight` becomes two parts:

- **`LightSample PickLight(inout uint seed)`:** a light index and the sample: a point on the light (on a point or spot light's sphere, on a triangle), or a direction for a sun. Plus its source pdf `p`.
- **`float3 LightIntensity(in HitRecord hit, in LightSample s, out float3 L, out float distance)`:** the unshadowed light arriving from it. Zero behind the surface or outside a spot's cone.

`LightIntensity` is what `E` is today without the probabilities folded in:

| Kind | `LightIntensity` | Source pdf `p` |
|---|---|---|
| 0, sun (a direction in its cone) | `Radiance / Ω`, its radiance (Ω = `2π (1 - CosAngle)`, the disc's solid angle; not `SunPdf`, which already divides by `groups`) | `1 / (groups * Ω)` |
| 1, point (a point on its sphere) | `Radiance / d2` | `1 / groups` |
| 3, spot | `Radiance / d2`, times the cone's smoothstep | `1 / groups` |
| 2, area (a point on a triangle) | `Radiance * cosLight / d2` | `1 / (groups * Weight)` |

`LightIntensity / p` is exactly today's `lightOverPdf`, so NEE written on top of the two functions gives the same image. Check that first: a capture with `GRAM_LIGHT_SAMPLING=nee` identical to one made before.

## Step 3: RIS at the first hit

At bounce 0, with `Params.LightSampling >= 1`, the NEE block takes its light from a reservoir instead of `SampleLight`.

**The target:** `p̂(x) = Luminance(MaterialEval(mat, N, V, L) * cos * LightIntensity(x))`. This is how much light the sample would bring here, without the shadow ray.

**The reservoir:** `y` (the kept sample), `wSum`, `M`.

```
for i in 0 .. RestirCandidates:
    x  = PickLight(seed)
    w  = p̂(x) / p(x)                       // 0 when x brings nothing
    wSum += w;  M += 1
    if (RandomFloat(seed) * wSum < w) y = x  // keep x with probability w / wSum
W = p̂(y) > 0 ? wSum / (M * p̂(y)) : 0       // the unbiased contribution weight
```

**The contribution:** `MaterialEval(…, L_y) * cos * LightIntensity(y) * W`, times the visibility of one shadow ray to `y`.

**The reservoir is then written:** `Reservoir[pixel] = (light index, sample xyz)`, `ReservoirSurface[pixel] = (W, M, depth, 0)`. Write it on every path, also on a miss (`M = 0`), so last frame's never stays behind.

**MIS:** today a material ray that later hits a sun's disc or an emissive triangle is weighted against NEE (`lastPdf`). RIS's pdf isn't a simple one, so at the first hit use `wL = 1`. The ray leaving bounce 0 then adds no sun disc and no sampled triangle (`Material::sampled`), since RIS already counted them. The deeper bounces keep MIS as it is.

**Several samples per frame:** keep one reservoir per pixel. Only the first sample writes it; the others may use NEE.

**Check:** RIS with 1 candidate is NEE. With 32, Bistro's exterior should be visibly less noisy at 1 spp, at the cost of 32 `LightIntensity` evaluations per pixel (no rays).

### Done (2026-12-12)

**What was written:**
- `PathTracing.hlsli` has `LightReservoir` (`Y`, `PHat`, `WSum`, `M`, `W`), `TargetPdf`, `UpdateReservoir` and `SampleLightRis`.
- `RayColor` takes RIS at bounce 0 and NEE after it, with one shadow-ray block for both. It skips sun discs and sampled triangles on the ray that leaves an RIS hit through its opaque part (`skipLights`), and gives the reservoir out as `firstReservoir`.
- RayGen writes the first sample's reservoir, only under RIS.
- `GRAM_RESTIR_CANDIDATES=<M>` sets the candidates without the panel.
- Two new views in *Show*: *Reservoir light* (5, a colour per light, the sky black) and *Reservoir M* (6, `HeatRamp` of M over candidates × history; constant until step 4).

**Measured:** captures at 16 spp, NEE references from step 1, means of the tone-mapped 8-bit images.

| Scene | NEE | RIS, 1 candidate | RIS, 32 candidates |
|---|---|---|---|
| Cornell box, dragon | 66.353 | 66.373 | 66.357 |
| Bistro interior | 105.422 | 105.410 | 107.431 |
| Bistro exterior | 47.356 | 46.929 | 53.157 |

- **One candidate is NEE**, within the noise.
- **32 candidates look brighter in Bistro, but this isn't bias.** The tone curve is concave and the PNG clips at 255, so a noisier image averages darker. NEE at 16 spp is very noisy among Bistro's 52 lamps.
- **At 256 spp the exterior converges:** NEE 57.167, RIS 57.436 (0.5%, NEE's remaining noise).
- **The noise on the façades and the cobbles nearly disappears** at the same sample count.
- **The cost:** 15.7 s against 14.7 s for 256 spp, about 7% for 32 candidates.

## Step 4: temporal reuse

With `Params.LightSampling == 2` and `Params.RestirReset == 0`:

1. **Last frame's pixel:** `prev = pixel - motion.xy`, the same vector the raygen writes into `Motion`. Use it only inside the image.
2. **Is it the same surface?** `abs(prevDepth - depth) < 0.1 * depth`, the depth from `PrevReservoirSurface.z`. Otherwise this frame's reservoir alone.
3. **Combine** this frame's reservoir `r` with last frame's `q` into a new one:
   ```
   q.M = min(q.M, RestirMaxHistory * r.M)            // the history weighs at most 20 x this frame
   s: empty reservoir
   update(s, r.y, p̂(r.y) * r.W * r.M)
   update(s, q.y, p̂(q.y) * q.W * q.M)                // p̂ at THIS frame's surface: LightIntensity again
   s.M = r.M + q.M
   s.W = p̂(s.y) > 0 ? s.wSum / (s.M * p̂(s.y)) : 0
   ```
4. **Shade with `s`** (one shadow ray) and write `s` as this frame's reservoir.

This is Bitterli's biased variant: it doesn't check whether last frame's sample is still visible from here. The visibility of the final shadow ray hides most of it, and the M cap bounds how long a wrong sample lives.

### Done (2026-12-13)

**What was written:**
- **RayGen reads the history once, before the samples.** It finds last frame's pixel (`prevPixel = pixel + offset - motion`, inside the image) and checks the depth against `expectedDepth`: the point's depth along last frame's camera axis, `dot(prevPos - PrevPosition, PrevForward)`. Comparing with this frame's depth would reject the history whenever the camera turns.
- **Last frame's reservoir comes from `PrevReservoir` / `PrevReservoirSurface`.** Its M is capped at `RestirMaxHistory × RestirCandidates`, and `InvPdf = 1` marks it as real, so that `TargetPdf` evaluates it.
- **`RayColor` passes it to `SampleLightRis`.** After the 32 candidates, `SampleLightRis` combines the two winners: `r` with weight `r.WSum`, and the history with `p̂_here · W · M`.
- **Visibility reuse:** when the RIS sample's shadow ray is blocked, the reservoir is written with `W = 0`, so an occluded sample isn't carried on.
  - Without it, a shadowed pixel kept its blocked sample for tens of frames: the history outweighs 32 new candidates about 20 to 1. The image was covered in black dots, and the 16 spp capture was darker than RIS (46.8 against 53.2).
- **`orbit` (`rotate.rs`) now turns each camera from where the scene put it,** by how much the swing's angle changed since the last frame. It used to put the camera on an arc from +X, which only suited the Cornell boxes. It also finds Bistro's targets: the scooter (`_lod0_Vespa`) and the beer tap on the bar (`Paris_BeerTap_01_mesh`; the bar itself is part of the building's mesh).

**Observed:**
- **Accumulated captures don't show what temporal reuse is for.** With a still camera, successive frames repeat the same samples, so 256 frames are worth far fewer independent ones. On Bistro's exterior at 256 spp the mean is 53.35 against NEE's 57.17. It is consistent with noise darkened by the tone curve (RIS at 16 spp gave 53.16), but HDR means would be needed to rule out bias.
- **The view that matters is one frame, in motion, denoised:**
  - **OIDN + temporal:** clean, without the blotches NEE leaves (small ones on the right-hand building). In motion the background blurs while the foreground stays sharp, on NEE too: the temporal passes' history, not depth of field (the sliders don't change it).
  - **DLSS RR + temporal:** visible grain on the cobbles and the façades, still present with the history at 5. ReSTIR's samples are correlated from frame to frame, and RR takes that correlation for stable detail. RTXDI's permutation sampling, and the decorrelation work since, address this; to be checked in their sources.
- ***Reservoir M*:** saturated almost everywhere (the history full). The contours and the foliage are blue: the history rejected where the previous pixel falls on another object.

## The frame in stages (done 2026-12-13)

Before step 5 the path tracer was split by responsibility. Stage 1 (committed separately) moved each part to its own file in `Content/shaders/raytracing/` and archived the compute ray tracer. Stage 2 splits the frame itself.

**Four raygen shaders in one pipeline,** traced one after the other by `RayTracingPass::OnRecord`, with a memory barrier between each two:

| Stage | File | What it does |
|---|---|---|
| 1 | `PrimaryRays.hlsli` | The camera ray's hit into a visibility buffer (`HitObject`, `HitInfo`: instance or sphere, primitive, barycentrics, distance), plus depth and motion |
| 2 | `RestirInitial.hlsli` | RIS at that hit and temporal reuse, into `Reservoir` / `ReservoirSurface`. Traces no ray. Only from `light_sampling` 1 up |
| 3 | `RestirSpatial.hlsli` | Spatial reuse, into `SpatialReservoir*`. Only with `light_sampling` 3. A stub copying the reservoirs for now: step 5, the user's |
| 4 | `Shade.hlsli` | The paths, the guides, the visibility reuse (W = 0 when the reservoir's light is hidden) |

- **The camera ray isn't stored.** `InitRandom` + `CalculateRay` make the same ray in every stage.
- **Each raygen record is its own SBT region,** spaced at `shaderGroupBaseAlignment`. `gram`'s pass check now allows several `RayGen` entries.
- **`Shade` traces its primary ray again rather than reading the visibility buffer.** Rebuilding the hit in the raygen (`LoadPrimaryHit`) cost 5 ms on Bistro; a coherent camera ray costs much less. The visibility buffer stays for the ReSTIR stages, where rebuilding the hit is cheap.

**`RayColor` in smaller functions** (`PathTracing.hlsli`): `PathState`, `AddSky`, `AddEmission`, `DirectLight`, `ContinuePath`; the guides' part is `SurfaceGuides` in `Guides.hlsli`.

**Two things found on the way:**
- **The payload wasn't initialised.** A shadow ray with `tmax ≤ tmin` (a light nearer than 1 cm, or `LightIntensity` returning 0 with `D = 0`) is undefined in Vulkan: neither miss nor closest hit runs, and `payload.Distance` kept whatever its registers held. Whether such rays came back blocked depended on how dxc laid the code out, so splitting `RayColor` changed the image. `HitInstancesPipeline` now starts the payload as a miss and returns "not hit" for an empty interval.
- **The guides now come after the lights.** Before `AddEmission`, `TransparentGuides`' rays lost the emission seen through Bistro's windows, even with the payload fixed. The cause wasn't found; in this order NEE matches the captures from before the split.

**Measured** (Bistro exterior, DLSS RR Quality, V-Sync off, 10 s; `benchmarks/stage2-before`, `stage2c`):

| Mode | RayTracing before | after | FPS before | after |
|---|---|---|---|---|
| NEE | 21.75 ms | 20.9 ms | 40.5 | 41.2 |
| RIS + temporal | 26.6 ms | 21.9 ms | 33.7 | 39.7 |

NEE's captures (8 spp, dragon and Bistro exterior) match the ones before stage 2 up to 16 pixels of floating-point ordering.

### What's left (the user's)

1. **The visibility reuse darkens the image.** On Bistro's exterior about 63% of the reservoirs come out blocked: probably emissive lights behind the windows, which shadow rays don't cross. A blocked reservoir gets W = 0 but keeps its M, and combined with the next frame's candidates that M pulls their W towards 0. As written, temporal converges to 31 at 256 spp, against about 57 for NEE. The 47.3 (8 spp) and 53.35 (256 spp) measured before were made with the undefined shadow rays, which rarely flagged a reservoir. Tried and removed: M = 0 as well when blocked gives 54.8 at 8 spp and 60.1 at 256. How to drop a blocked history is the user's choice.
2. **`ReservoirLight` returns `found` when the light gives nothing.** When `LightIntensity` returns 0 (the light behind the surface, a spot's cone missed), it still traces a shadow ray, with `D = 0`, and the reservoir can be flagged blocked for nothing. It should return false when `lightOverPdf` is zero.
3. **Temporal captures aren't repeatable.** The reservoirs' history isn't reset when a capture starts, so the image depends on how many frames ran before. A reset at the capture's start would make comparisons exact (Claude's plumbing, when wanted).
4. **Guide 6** divides M by `RestirCandidates × RestirMaxHistory`; the cap is that plus the frame's own candidates, so M can go past 1 (white).

## Step 5: spatial reuse

`RestirSpatialRayGen` (stage 3) combines each pixel's reservoir with `restir_spatial_count` neighbours (5) within `restir_spatial_radius` pixels (30), on the same surface. Its output feeds the shading, and it is also the history the next frame reads.

### Done (2026-12-14)

**What was written:**
- **What's left from stage 2, fixed:**
  - a blocked reservoir is written with W = 0 and M = 0.01, so its history no longer outweighs the next frame's candidates;
  - `ReservoirLight` returns false when the light gives nothing, so no empty shadow ray is traced.
- **`CombineReservoir(s, other, hit, mat, V)`:** one reservoir combined into another, with the other's sample judged from here (`p̂_here · W · M`). `ResampleLights` uses it for the history; the spatial stage for the pixel's own reservoir and for each neighbour. Combined into an empty reservoir, it copies it.
- **The neighbours:**
  - picked uniformly in a disc: the angle `2π·u`, the distance `R·sqrt(v)`, rounded to a pixel;
  - kept when inside the image, not the pixel itself, within ±10% of its depth and with normals within ~25° (`dot > 0.9`);
  - the biased variant: a neighbour's visibility isn't checked from here.

**Measured** (Bistro exterior; captures with OIDN off, Accumulate; benchmark with RR Quality, V-Sync off, 10 s):

| Mode | 8 spp | 256 spp | RayTracing |
|---|---|---|---|
| NEE | 42.6 | 57.17 | |
| RIS | | 57.44 | |
| RIS + temporal | 52.5 | 57.58 | 21.57 ms |
| + spatial | 64.3 | 57.60 | 22.18 ms (39.2 FPS) |

- **The three converge together.** Temporal used to converge to 31 before the M fix.
- **Spatial costs 0.6 ms.** At 8 spp it leaves small white specks on the cobbles and the façades, which raise the mean; they're gone by 256 spp, and invisible after OIDN or RR.
- **The spatial output as the next frame's history** (as in Bitterli et al.) is the right choice here. Tried and reverted: the history from the temporal reservoir instead was noisier and converged darker (54.8 at 256 spp).
- **DLSS RR's grain is gone** in all three ReSTIR modes, temporal alone included. It was probably the stage-2 bugs (shadow rays blocked at random, blocked histories keeping their M) rather than ReSTIR's own correlation.

## Step 6: measurements

Bistro's exterior at the user's camera, RR Quality and DLAA. For each of NEE, RIS 32, RIS + temporal and RIS + temporal + spatial:

- RayTracing's ms;
- a 1-spp still against a 4096-spp reference (RMSE);
- a recording in motion.

Then the interior, and Sponza with many point lights (the classic test).

### Measured (2026-12-14, Bistro exterior)

**Speed** (DLSS RR, V-Sync off, 10 s of the orbit; `benchmarks/step6-quality`, `step6-dlaa`):

| Mode | RayTracing, Quality | FPS | RayTracing, DLAA | FPS |
|---|---|---|---|---|
| NEE | 20.41 ms | 42.1 | 44.87 ms | 19.6 |
| RIS 32 | 21.31 ms | 40.5 | 47.47 ms | 18.6 |
| RIS + temporal | 21.48 ms | 40.2 | 47.78 ms | 18.6 |
| + spatial | 22.53 ms | 38.6 | 48.63 ms | 18.3 |

ReSTIR in full costs 2.1 ms at Quality (720p) and 3.8 ms at DLAA (1080p): RIS's 32 candidates most of it, temporal 0.2–0.3 ms, spatial about 1 ms.

**Quality:** one frame at 1 spp, after 60 frames of warm-up (`GRAM_CAPTURE_WARMUP`, new: the accumulation restarts, the reservoirs don't), against NEE at 4096 spp (`step6/` next to the executable). RMSE on the tone-mapped 8-bit image:

| Mode | Raw: mean | RMSE | OIDN: mean | RMSE |
|---|---|---|---|---|
| reference (4096 spp) | 58.55 | 0 | | |
| NEE | 26.30 | 57.99 | 56.99 | 13.61 |
| RIS 32 | 36.89 | 49.52 | 55.79 | 10.97 |
| RIS + temporal | 36.91 | 49.51 | 56.10 | 10.93 |
| + spatial | 37.24 | 49.14 | 56.36 | 11.14 |

- **RIS is the gain:** RMSE −15% raw, −19% after OIDN.
- **Temporal adds almost nothing here.** The RIS and temporal stills differ in 1% of their pixels, and guide 6 shows M low everywhere, even after 30 accumulated frames. About 63% of the reservoirs come out blocked each frame, and a blocked one now restarts with M = 0.01, so most pixels never build a history. Suspected: many of Bistro's lights are emissive windows and interiors behind glass, which shadow rays don't cross, while RIS's target (unshadowed) keeps picking them.
- **Spatial** gains a little raw, nothing after OIDN.

**Open** (the user's to decide): what makes 63% of the samples blocked (the glass, or lights inside the buildings), and whether a blocked reservoir should keep some history: Bitterli et al. keep its M (with W = 0), which darkened the image here (step 5's fix); RTXDI's options are to be read. Then the interior, and Sponza with many point lights.

**Step 7 corrected this:** the blocked share was a wrong flag (below). Measured apart, about 62% of RIS's kept samples are hidden: lamps behind walls, not glass.

## Step 7: initial visibility, and the blocked flag (2026-12-14)

### The lamps' housings

A street light's PointLight sits in its bulb's socket. That is a metal cone 3 cm around it, under the bulb itself, an emissive mesh 2 cm above. Both blocked shadow rays aimed at the light.

`RayTracingScene::BuildTlas` now gives `g_LampMask` to any part smaller than 0.5 m whose box comes within 3 light radii of a lamp (`g_HousingSize`, `g_HousingReach`). That is 50 parts on Bistro's exterior. The lantern's base and its post are larger and still cast shadows.

Measured, it changes little: hidden point and spot samples went from 57.5% to 56.5%. Step 6's "obstacle within half a metre of the light" was mostly the facades the lanterns hang on, which is real occlusion.

### Initial visibility

This is RTXDI's: `ResampleLights` traces the kept candidate's shadow ray before the history sees it (`restir_visibility`, the panel's *Initial visibility*, `GRAM_RESTIR_VISIBILITY=0|1`, on by default).

A hidden winner weighs nothing (`WSum = 0`, `PHat = 0`) but keeps its M: its candidates were drawn and brought no light. The history's visible sample then wins the combination. The shading's shadow ray stays, because the history's sample isn't tested in `RestirInitial`.

It costs 1.2 ms at RR Quality (`benchmarks/step7-*`):

| Mode | RayTracing | FPS |
|---|---|---|
| NEE | 21.01 ms | 41.0 |
| RIS + temporal | 22.01 ms | 39.4 |
| + initial visibility | 23.17 ms | 37.7 |
| + spatial, initial visibility | 23.62 ms | 37.1 |

### The blocked flag

`RayColor` reported the reservoir's light as blocked in 88–98% of Bistro's pixels, including pixels whose reservoir had W = 0 and traced no shadow ray at all.

The same test, made apart in `Shade` from the visibility buffer's hit, gave 62% without initial visibility and 0% with it. The flag was set by `if (blocked) reservoirBlocked = true;`. Written `reservoirBlocked = blocked;`, it agrees with the separate test (62.1% and 0.0%).

The source gives no reason for the difference: the conditional form sits among the `TraceRay`s that follow, like the guides' order in stage 2b, and the readings changed with each rebuild of unrelated debug code. Every earlier "blocked" figure (step 4's darkening, step 6's 63–65%) came from the wrong flag. `Shade` had been emptying nearly every reservoir, which is why temporal reuse measured the same as RIS.

### Measured (Bistro exterior, the user's camera)

**One frame at 1 spp** after 60 warm-up frames, against NEE at 4096 spp (`step7q/` next to the executable):

| Mode | Raw: mean | RMSE | OIDN: mean | RMSE |
|---|---|---|---|---|
| reference | 58.55 | 0 | | |
| NEE | 26.95 | 57.91 | 58.55 | 13.79 |
| RIS 32, initial visibility | 38.23 | 49.11 | 57.44 | 11.33 |
| RIS + temporal | 60.28 | 42.16 | 75.83 | 23.19 |
| RIS + temporal, initial visibility | 47.08 | **29.00** | 54.43 | 12.01 |
| + spatial | 92.14 | 65.48 | 102.20 | 63.40 |
| + spatial, initial visibility | 46.12 | 32.74 | 53.50 | 20.65 |

**Bias:** 256 frames accumulated from the start, the mean against the reference's 58.55. This compares two rules for a reservoir the shading finds blocked:

| Mode | M = 0.01 (the user's, step 5) | M kept, W = 0 (RTXDI's visibility reuse) |
|---|---|---|
| NEE | 58.63 | |
| RIS, initial visibility | 58.95 | |
| temporal | 76.24 (+30%) | 54.65 (−7%) |
| temporal, initial visibility | **56.56 (−3%)** | 55.48 (−5%) |
| spatial | 122.57 (+109%) | 45.88 (−22%) |
| spatial, initial visibility | 59.72 (+2%, RMSE 32: blotches) | 45.50 (−22%) |

- **With a correct flag, temporal reuse works.** Raw RMSE at 1 spp drops from 49 to 29 with initial visibility. Without initial visibility it is brighter by 30%: M = 0.01 drops the evidence that a light was hidden, so only visible samples survive, normalised as if every candidate were visible.
- **Keeping M darkens instead.** A blocked reservoir's hundreds of candidates count as zeros, which dilutes the next frame's fresh sample about 20 times.
- **Neither rule is unbiased.** This is ReSTIR's "1/M" combination with a target that knows no shadows. M = 0.01 with initial visibility is the closest for temporal (−3%), so it stays.
- **Spatial reuse is biased either way.** A neighbour's sample may be hidden from here, and nothing tests it before the shading does. The fix is the user's to choose: a shadow ray per neighbour (Bitterli et al.'s unbiased version), or one for the spatial winner before it is stored (as `RestirInitial` now does), plus MIS weights instead of 1/M.

## Step 8: spatial visibility, a nondeterminism, the boiling filter (2026-12-14/15)

### A shadow ray for the spatial winner (the user's)

After the neighbour loop, `RestirSpatialRayGen` traced the combined reservoir's light. A hidden one was zeroed (`WSum`, `PHat`, `W`). It is commented out for now, and to be removed.

- **M kept:** the mean at 256 spp falls to 45.33 (−23%). The zeroed reservoir becomes next frame's history with the M of every neighbour, and it dilutes the fresh sample, as step 7's "M kept" did.
- **M = 0.01:** this is exactly what `Shade` already does for a blocked reservoir (W = 0, M = 0.01; the pixel gets 0 from that light). The 1-spp captures are identical to two decimals with and without it. Only the ray moves from one stage to another, and it costs 0.7 ms (23.62 → 24.29 ms of RayTracing, RR Quality).
- **The lesson:** a visibility ray helps before a combination (`RestirInitial`), not after the last one.

### The 256-spp captures aren't repeatable

The same configuration, run twice (`GRAM_CAPTURE_WARMUP=60`, then 256 frames accumulated):

| Mode | Pixels that differ between two identical runs | Means |
|---|---|---|
| NEE | 0% | 58.621 / 58.621 |
| RIS 32, initial visibility | 0.45% (at most 10 of 255) | 58.965 / 58.965 |
| RIS + temporal + spatial, initial visibility | 54% | 60.59 / 59.61 |

Without the warm-up, spatial gave 59.72, 59.36 and 57.32 for the same code. The 1-spp captures after 60 frames did repeat (to two decimals).

- **What it means:** the path tracer, the accumulation and the capture are deterministic (NEE). Something on ReSTIR's side varies from run to run, even in RIS, which keeps nothing between frames. Temporal and spatial reuse feed their results back, frame after frame, and grow it to half the image.
- **What it doesn't come from:** the random numbers. They are seeded from the pixel and `FrameIndex` (PCG), so they repeat. The cause is something not seeded: a value read uninitialised, a race between writes, or a register lost around a `TraceRay`, like step 7's blocked flag.
- **Consequence:** step 7's bias figures under about 2% (temporal −3% against −5%, spatial +2%) are within this noise. The large ones stand: +30%, +109%, −22%, −23%, and raw RMSE 49 → 29 at 1 spp.

### The search (2026-12-15)

Each stage was traced twice in the same frame and its outputs compared bit by bit (instrumentation since removed):

- **`Shade` twice:** 0 differences when its inputs are the same. The only difference came from the detector itself: a reservoir blocked in the first pass was read with W = 0 in the second, and after that path's `TraceRay` the attenuation came out a few ULP different from the other path (the compiler emits the code after a shadow ray in another copy, with another rounding). That doesn't happen between two runs.
- **`RestirInitial` twice:** 0 differences in 120 frames (a forced difference, in a 64-pixel strip, showed exactly 64 columns: the detector sees).
- **`PrimaryRays`:** NEE uses it and repeats exactly.
- **The SPIR-V:** 18 `OpUndef`s. All of them are loop phis, except one `OpSelect` in `HitSurface` (spheres: Bistro has none).
- **Barriers:** `Result` passes correctly from the RT stage to `Accumulate`'s fragment shader. The capture writes the same number of frames (64) in every run, and the CPU sends the same bytes (hashes of the lights, materials, instances and `Params` per frame).
- **What remains:** between two RIS runs at 64 spp, 0.02–0.2% of pixels differ, 90% of them by ±1 in 8 bits, the rest by up to about 20: a few float roundings that occasionally flip a branch. Each stage of a frame is deterministic, and the single frames that were checked repeat. The cause wasn't found. It's taken as the measurement's noise floor: compare with several runs, and a difference under about 2% is not a result.

### A seed fix

The user changed `InitRandom` to hash in sequence (`PcgHash(PcgHash(PcgHash(pixel) ^ frame) ^ pass)`, instead of `PcgHash(pixel) ^ PcgHash(frame)`), with a different `pass` per stage. That broke one assumption: `RestirInitial`, `RestirSpatial` and `Shade` rebuild PrimaryRays' camera ray (jitter, lens) from the same first random numbers. With a different seed, the reservoirs were computed for another ray than the visibility buffer's, and Shade traced a third one.

- **The fix:** every stage calls `InitRandom(…, 0)` for the camera ray. After it, `RestirInitial` and `RestirSpatial` move to their own stream (`PcgHash(g_Seed ^ salt)`), as before.
- **Check:** the mean at 64 spp (RIS, tone mapping off) is 56.10, the same as with the old seed; only the noise differs.

### The boiling filter (the user's)

RTXDI's filter, at the end of `RestirInitialRayGen` (after the temporal combination, before spatial reuse sees the reservoirs). Each reservoir's weight `p̂ · W` is compared with the mean of the non-zero ones in its wave (`WaveActiveSum`, `WaveActiveCountBits`: 32 pixels on NVIDIA). One above `mean · (10 / strength − 9)` is cleared. Setting `restir_boiling` (0 = off), the panel's *Boiling filter*, `GRAM_RESTIR_BOILING`.

Bistro, RIS + temporal + spatial, initial visibility, with the fixed seeds; the reference is NEE at 256 spp (mean 58.61):

| Strength (threshold) | Mean 1 spp raw | RMSE 1 spp, OIDN | Mean 256 spp (two runs) | RMSE 256 spp |
|---|---|---|---|---|
| off | 44.81 | 19.54 | 55.70 / 55.94 | 20.89 / 21.71 |
| 0.2 (41× the mean, RTXDI's default) | 44.81 | 19.54 | 56.04 / 55.94 | 21.78 / 21.71 |
| 0.5 (11×) | 43.92 | 19.22 | 53.91 / 53.94 | 19.71 / 19.76 |

- **At 0.2 it never fires:** the 1-spp capture after 60 frames is bit-identical with and without it. No reservoir reaches 41 times its wave's mean.
- **At 0.5 it fires.** The 256-spp RMSE falls by about 1.5–2 points, and the two runs agree (53.91 / 53.94, against 55.70 / 55.94 without it). The price is 3.5% less light, cut from the outliers.
- **Cost:** none, 23.35 → 23.40 ms of RayTracing (DLSS RR Quality).

**The defaults chosen (the user's, by eye with DLSS RR):** blotches still form at 0.3 and die out; at 0.7 none form. So the boiling filter is 0.7 by default (a threshold of 5.3× the wave's mean). `SceneSetup::IndirectClamp` = 1.0 on Sponza and both Bistros, for a more even noise; the test scenes (Cornell, the furnace) keep it off. What they cost in light (256 spp, two runs each):

| Image | Mean | RMSE |
|---|---|---|
| NEE, no clamp (the truth) | 58.61 | |
| NEE, clamp 1.0 | 55.71 (−5%) | 9.20 against the truth |
| Spatial, boiling 0.7, clamp 1.0 | 49.01 / 49.01 (−12% against clamped NEE, −16% against the truth) | 14.86 / 14.88 against clamped NEE |
| Same, 1 spp + OIDN | 48.13 | 16.56 against clamped NEE |

The image is steadier (the two runs agree to two decimals) and darker. The unbiased combination would win the light back.

**Next (2026-12-15):** find the 0.45% in RIS first, the simplest case (one stage more than NEE, no history). Then measure the bias again, and decide between accepting about 2% and going on to GI, or the unbiased combination (MIS weights, visibility per neighbour).

## Step 9: ReSTIR GI (2026-12-15)

Two stages more after `Shade`: `GiTemporal` and `GiSpatial` (`GiTemporal.hlsli`, `GiSpatial.hlsli`; `GRAM_GI`). The sample, the correctness tests that found two bugs, and the final measurements of every configuration are in `docs/interlude-5.5-why-restir.md`.

## Step 10: the dots, and the surfaces GI doesn't reuse (2026-12-15)

With DI temporal + GI spatial made the defaults (`SceneSetup::LightSampling`/`GiSampling`: Sponza and both Bistros), the user saw dots through RR: on the doorstep, the kerb with the menu and the scooter, still and in motion. Three causes, one after the other:

1. **Fireflies held in the history.** The GI candidate's L_o was unclamped. The path's indirect clamp (`ClampIndirect`) clamps it only at shading. The reservoirs chose exactly the fireflies the clamp is there for (p̂ grows with them) and kept them for tens of frames. Now the candidate is clamped like the path, before it's divided by the bounce's throughput (`PathTracing.hlsli`). The dots are gone.
2. **GI's target with the BSDF.** p̂ = luminance(BSDF × cos × L_o) at the pixel's surface (`GiTargetPdf`, `Restir.hlsli`). It was noted as open in step 9. It didn't change the means. The material check in GiSpatial stays: a neighbour's W is still 1 / its own BSDF's pdf.
3. **Surfaces GI can't reuse.**
   - The doorstep's riser darkened under reuse: 60.1 → 49.2 with temporal reuse, 43.5 with spatial (128 spp, clamp 1.0).
   - The panes of the far building brightened by 4–8%.
   - Two effects:
     - *Smooth surfaces*: a sample from a pixel away, under another sub-pixel jitter, falls outside a narrow lobe.
     - *Surfaces without a candidate* (smooth, glass, partly transparent) still stored M = 1 a frame. A neighbour reusing their history counted up to 30 empty frames, so its own sample was diluted. GiSpatial also added a neighbour's bounce to a pixel whose path had already brought its own, so that light was counted twice.
   - Fix: `GiEligible` (roughness ≥ `g_GiMinRoughness` = 0.3, no transparency, no transmission). Elsewhere `Shade` stores M = 0, `GiTemporal` loads no history, `GiSpatial` adds nothing, and the path keeps its own bounce.

Checked as in step 9, 256 spp without clamp (Bistro 128 spp, DI temporal):

| | GI off | GI temporal | GI spatial |
|---|---|---|---|
| Furnace | 199.89 | 199.89 | 199.67 |
| Cornell box | 68.24 | 68.23 | 68.23 |
| Bistro, the riser | 70.69 | 70.73 | 70.69 |
| Bistro, a far pane | 98.05 | 98.03 | 97.95 |
| Bistro, whole image | 55.08 | 54.99 | 54.74 |

With clamp 1.0, Bistro's riser: 60.12 / 60.12 / 59.99. Through RR, the doorstep's black blotch is gone.

A lesson for the captures: raw accumulation needs `GRAM_DENOISER=oidn`. DLSS RR is the default where supported, and a batch ran through it by mistake (`disabled_passes: none`, 1280x720 in the `.json`). Check `"denoiser": "off"` in every capture's `.json`.
