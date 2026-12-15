# Interlude 5.5 — Why NEE isn't enough, and what ReSTIR DI and GI bring (Task 5.11, 2026-12-15)

This is the whole argument in one place, with every number measured for it. The step-by-step log of how the code got there is `docs/interlude-5.5-restir.md`; this note is the story told end to end. Everything was measured on Windows 11, an RTX 5060 Ti, Release, 1920x1080, Bistro's exterior at its default camera unless said otherwise.

## The goal: a realistic image in real time

"Realism" here means one thing: an image at 30 FPS that looks like the path tracer's converged image, the one it would reach after hundreds of samples per pixel. In real time each pixel gets **one sample per frame** (1 spp). A denoiser (OIDN, or DLSS Ray Reconstruction) turns that sample into a clean image. A denoiser can only clean what the sample got roughly right, though. If the 1-spp image is mostly black dots, the denoiser has to guess, and it guesses blotches, a wrong brightness or smeared detail.

So the question is: **how good is one sample?**

## What NEE does, and why it fails on Bistro

A path tracer follows a ray from the camera to a surface, then bounces it on. At each surface it hit, next event estimation (NEE) asks "how much light reaches this point directly?":

1. pick **one light** at random;
2. pick a point on it;
3. trace **one shadow ray** to that point; if nothing blocks it, add the light's contribution, divided by the probability of having picked it.

That is unbiased: averaged over many samples it gives the exact answer. With one sun, or a Cornell box with one ceiling light, it works well: the one light is almost always the right one.

Bistro's exterior has **35 point lights, 17 spotlights, the sun and about 4000 emissive triangles** (shop signs, windows, bulbs). NEE picks one group uniformly. Most of them are behind a wall or across the street. Even the lights RIS keeps (below), chosen for being bright and near, turn out hidden about 62% of the time when their shadow ray is traced (`docs/interlude-5.5-restir.md`, step 7); a uniform pick does worse. A hidden light brings nothing, and the pixel goes black. The few lucky samples bring a lamp's full light divided by a small probability: a very bright dot. One sample per pixel looks like this (`build/episode-5.5/comparisons/restir-raw-1spp.png`, top left):

| 1 spp, raw | Mean | RMSE against the truth |
|---|---|---|
| The truth: NEE at 256 spp, no clamp | 58.61 | 0 |
| NEE, 1 spp | 26.92 | **58.53** |

*How to read these tables:* the images are compared after tone mapping, as 8-bit PNGs. The **mean** is the average pixel value (0–255). It tells whether an image is too dark or too bright. The **RMSE** is the typical per-pixel error against the reference: lower is closer. A noisy raw image has a low mean even when it is unbiased, because its bright dots are clipped at 255 and the tone curve flattens them. Compare means only between converged (256-spp) or denoised images.

NEE's 1-spp RMSE is about as large as the image's own mean. The denoisers do remarkably well with it anyway (an RMSE of 15–19, below), but they have to invent most of the light's shape.

## ReSTIR DI: a better choice for the same one shadow ray

ReSTIR DI (Bitterli et al. 2020) keeps NEE's budget, one shadow ray per pixel at the first hit, and spends cheap arithmetic on choosing *which* light to trace to. Three ideas, each a step of Task 5.11 (the shaders are the user's):

1. **RIS, resampled importance sampling.** Look at 32 candidate lights without tracing anything. For each, compute how much light it *would* bring here, ignoring shadows: its power, its distance, its angle, the material. Keep one, with a probability proportional to that. Then trace one shadow ray to it. A lamp across the street is rarely chosen; the one over the terrace often is.
2. **Temporal reuse.** A pixel keeps its chosen light (its *reservoir*: the light, a weight W and a count M of the candidates it stands for). The next frame it finds where its point moved (the motion vectors), and combines last frame's choice with its 32 new candidates. After a few frames each pixel has effectively seen hundreds of candidates.
3. **Spatial reuse.** A pixel also borrows the reservoirs of a few neighbours on the same surface.

Two additions made it work on Bistro:

- **Initial visibility** (RTXDI's): the winner's shadow ray is traced *before* it becomes the next frame's history. Otherwise a hidden light, chosen because the target ignores shadows, would be carried on for tens of frames.
- **The boiling filter** (RTXDI's): a reservoir far brighter than the others in its GPU wave is dropped, so one lucky light can't spread over a wall as a blotch.

What it does to one sample:

| 1 spp, raw | Mean | RMSE |
|---|---|---|
| NEE | 26.92 | 58.53 |
| ReSTIR DI, temporal | 47.07 | **30.80** |

**The raw error is cut almost in half.** The façades, the cobbles and the arcade that NEE leaves as scattered dots are already readable in one frame (`comparisons/restir-raw-1spp-detail.png`).

## Why DI isn't the whole picture: the indirect light

ReSTIR DI improves only the light arriving *directly* from a lamp at the first surface the camera sees. Most of what makes Bistro look real is the light after that: the lit wall that brightens the cobbles in front of it, the warm glow under the arcade, the façade lit by the façade across the street. That is the **indirect light**, and it still comes from the path's next bounces, sampled by NEE at each one: as noisy as before.

## ReSTIR GI: the same trick for the bounce

ReSTIR GI (Ouyang et al. 2021) reuses the same machinery for the first bounce. The camera's ray hits a point; the path bounces once, in a direction drawn from the material, and lands somewhere: **x_s**, a point on another surface. Everything the path gathers from there on is **L_o**, the light leaving x_s towards the first point. A GI sample is that pair: *"from x_s, this much light comes to me"*.

- **The target** is the luminance of L_o: a sample that brings more light is kept more often.
- **Temporal reuse:** the pixel combines this frame's x_s with last frame's.
- **Spatial reuse:** with its neighbours' too. A neighbour saw its x_s from its own point. Seen from here, x_s is at another distance and angle, so its weight is corrected by a **Jacobian**: the ratio of the two cosines at x_s times the ratio of the two squared distances. A **shadow ray** from here to x_s checks that no wall stands between.
- **The image:** the path's direct light, plus the reservoir's bounce: the material at the first point × the cosine × L_o × W.

Claude wrote the candidate's capture and the final composition, the user the temporal and the spatial reuse.

### Proving it adds no light: the furnace and the Cornell box

ReSTIR's combinations are easy to get subtly wrong, and Bistro hides it: its indirect clamp and its noise both move the mean. So GI was first checked where the answer is known: 256 spp accumulated, **no clamp, no boiling filter**, every GI mode against the plain path tracer (GI off).

- **The furnace:** white spheres under a white sky. Any light lost or created shows as a shift.
- **The Cornell box** with the dragon: one area light, coloured walls, a lot of indirect light.

The first run found two bugs.

**1. Counted twice (the Cornell box +13%).**

| 256 spp, no clamp | Furnace | Cornell box |
|---|---|---|
| GI off | 199.89 | 68.24 |
| GI, candidates only (no reuse) | 199.84 | 68.24 |
| GI temporal, **before the fix** | 201.53 (+0.8%) | **77.16 (+13%)** |
| GI spatial, **before the fix** | 201.65 (+0.9%) | **79.21 (+16%)** |

Found by elimination, on the Cornell box:

| Experiment | Mean |
|---|---|
| A constant target p̂ = 1 | 77.27: not the target |
| History capped at 1 frame | 77.28: not a long chain |
| An independent seed for the choice | 77.16: not correlated random numbers |
| History never loaded | 68.24: the history is the cause |
| Last frame's *raw* candidate as history | 68.43: reuse itself is fine |

The bias appeared only when the history was itself a combined reservoir.

*The cause:* when a path's first bounce wasn't a usable candidate (it went through glass, or it stopped), `Shade` added the path's whole light to the image, as without GI. It was meant to mark that candidate as "drawn, brought nothing" (M = 1, W = 0), so that the history is diluted in those frames. But the candidate was only copied out when it was usable, so it kept M = 0. The history then came through undiluted, and that indirect light was counted twice: once in the path's light, once in the reservoir. The fix was one line (`Shade.hlsli`). After it:

| 256 spp, no clamp | Furnace | Cornell box | Bistro exterior |
|---|---|---|---|
| GI off | 199.89 | 68.24 | 58.61 |
| GI temporal | 199.17 (−0.4%) | 68.22 (−0.03%) | 58.57 (−0.07%) |
| GI spatial | 199.06 (−0.4%) | 68.22 (−0.03%) | 58.76 (+0.3%) |

All within the ~2% the measurement itself varies by (`docs/interlude-5.5-restir.md`, step 8: *The 256-spp captures aren't repeatable*). Picture: `comparisons/gi-cornell-bug.png`.

**2. The glowing window frames (Bistro, spatial).** With spatial reuse, every window frame of the brick building and the balcony door glowed (`comparisons/gi-windows-glow.png`). A wall pixel next to a window borrowed the window pane's reservoir: same depth, same normal, so it passed the neighbour test. The pane is mostly glass, so the opaque part that GI samples has a tiny probability, and its W (one over that probability) is huge. On the pane that's balanced by the pane's equally tiny BSDF; on the wall, a full diffuse BSDF times the pane's huge W lit the frame. The target (the luminance of L_o) can't see that, since it doesn't include the material. Neighbours with another material are now rejected: 60.97 → 58.47 at 256 spp, the same as temporal. GI's target now includes the BSDF (step 10), but the check stays: a neighbour's W is still one over its own material's density.

**3. Dots, a dark doorstep, bright panes (Bistro, after GI became the default).** Through RR the user saw coloured dots on the doorstep, the kerb and the scooter. The doorstep's riser lost light under reuse (60.1 → 49.2 temporal, 43.5 spatial, at 128 spp), and the far building's panes gained 4–8%.

- *The dots:* the GI candidate's light wasn't clamped like the path's, so the reservoirs picked the fireflies and kept them for many frames. It's clamped now.
- *The riser:* on a smooth surface the material reflects in a narrow lobe. A sample borrowed from one pixel away, under another sub-pixel jitter, falls outside it, and its light is lost.
- *The panes, and the root of both:* surfaces with no GI candidate (smooth, glass, transparent) still counted M = 1 a frame.
  - A neighbour borrowing their history counted up to 30 empty frames, which diluted its own sample.
  - GiSpatial added a neighbour's bounce to such a pixel, whose path had already brought its own, so that light was counted twice.
- *The fix:* GI reuses only rough, opaque surfaces (`GiEligible`: roughness ≥ 0.3). Elsewhere the reservoir is empty (M = 0) and the path keeps its own bounce.

| 256 spp, no clamp (Bistro 128 spp) | GI off | GI temporal | GI spatial |
|---|---|---|---|
| Furnace | 199.89 | 199.89 | 199.67 |
| Cornell box | 68.24 | 68.23 | 68.23 |
| Bistro, the riser | 70.69 | 70.73 | 70.69 |
| Bistro, a far pane | 98.05 | 98.03 | 97.95 |
| Bistro, whole image | 55.08 | 54.99 | 54.74 |

Details: `docs/interlude-5.5-restir.md`, step 10.

## What it gives, and what it costs

One frame at 1 spp, after 60 warm-up frames (the reservoirs' history built, the camera still), each scene at its own settings (indirect clamp 1.0), against the truth (NEE at 256 spp without the clamp, 58.61). The GI rows use ReSTIR DI temporal for the direct light. Images: `build/episode-5.5/captures/5.11-restir/`, side by side in `comparisons/restir-raw-1spp.png`, `restir-oidn.png` and `restir-rr.png`.

| Configuration | Raw: mean / RMSE | OIDN + temporal: mean / RMSE | DLSS RR Quality: mean / RMSE |
|---|---|---|---|
| NEE | 26.92 / 58.53 | 56.90 / 14.82 | 55.85 / 19.36 |
| ReSTIR DI temporal | 47.07 / 30.80 | 54.37 / 15.10 | 53.00 / 17.74 |
| **ReSTIR DI temporal + GI spatial** | 50.33 / **28.80** | 55.76 / 15.10 | 54.40 / **17.73** |
| DI spatial, boiling 0.7 | 42.63 / 32.69 | 50.05 / 17.89 | 47.21 / 21.74 |
| DI spatial, boiling 0.7, + GI temporal | 46.33 / 30.23 | 52.04 / 17.23 | 49.74 / 20.53 |
| DI spatial, boiling 0.7, + GI spatial | 46.16 / 30.15 | 51.53 / 17.52 | 48.87 / 21.05 |
| DI spatial, no boiling | 44.76 / 32.61 | 51.74 / 17.39 | 49.61 / 20.93 |
| DI spatial, no boiling, + GI spatial | 48.15 / 30.36 | 53.18 / 17.15 | 51.12 / 20.50 |

These were measured before the fix of bug 3. Measured again after it, DI temporal + GI spatial gives 48.92 / **27.85** raw and 52.02 / **18.25** through RR: better raw, slightly worse through RR than before the fix, but still better than NEE's 19.36. The old 17.73 was partly helped by the light counted twice.

The same configurations converged (256 spp accumulated, clamp 1.0; NEE with the clamp is 55.71, the truth without it 58.61):

| Configuration | Mean at 256 spp | Against NEE with the clamp |
|---|---|---|
| NEE | 55.71 | — |
| DI temporal | 53.53 | −3.9% |
| DI temporal + GI spatial | 55.09 | −1.1% |
| DI spatial, no boiling | 53.82 | −3.4% |
| DI spatial, no boiling, + GI spatial | 55.20 | −0.9% |
| DI spatial, boiling 0.7 (step 8) | 49.01 | −12% |

Speed (DLSS RR Quality, V-Sync off, 10 s; `benchmarks/final-*` next to the executable):

| Configuration | RayTracing ms | Frame ms | FPS | With OIDN + temporal |
|---|---|---|---|---|
| NEE | 25.24 | 28.61 | **35.0** | 12.3 FPS |
| DI temporal | 27.55 | 30.90 | 32.4 | |
| DI temporal + GI spatial | 30.77 | 34.15 | **29.3** | |
| DI spatial, boiling 0.7 | 28.10 | 31.45 | 31.8 | 11.5 FPS |
| DI spatial + GI temporal | 31.39 | 34.75 | 28.8 | 10.8 FPS |
| DI spatial + GI spatial | 31.47 | 34.81 | 28.7 | 10.6 FPS |

### What the numbers say

- **One raw sample: the clearest win.** NEE → DI → DI + GI takes the raw RMSE 58.5 → 30.8 → 28.8. ReSTIR's whole purpose is a better sample, and it gets one.
- **After DLSS RR**, the configuration a game would ship: **DI temporal + GI is the best** of everything measured, RMSE 17.7 against NEE's 19.4 (−8%), and the closest to the truth in brightness after NEE.
- **After OIDN + temporal** they are even (15.1 against 14.8). OIDN with two temporal passes already hides most of NEE's noise on a still camera. But it runs at 11–12 FPS on Bistro: not real time.
- **GI brings the light back.** Every ReSTIR DI configuration is darker than NEE (−3 to −4% converged, from the "1/M" combination; see below). Adding GI raises it by about 3% and puts it within 1% of NEE.
- **Spatial DI reuse costs more than it gives here.** It is darker and worse after both denoisers. The boiling filter at 0.7, chosen by eye against blotches, takes another 8% of the light.
- **The price:** DI 2.3 ms, GI 3.2 ms more of ray tracing. DI temporal + GI spatial runs at **29.3 FPS** with RR, against NEE's 35.

### Why ReSTIR is still a bit dark: the "1/M" combination

When two reservoirs are combined, each counts in proportion to its M (how many candidates it stands for). That is Bitterli's "biased" variant. It is exact only if every pixel could have produced every sample. A neighbour's light that is hidden from here, or last frame's light that this frame's surface can't see, breaks that, and the combination comes out a few per cent darker. The unbiased alternatives (MIS weights between the reservoirs, a shadow ray per neighbour) cost more rays. They are the next step if those 3–4% matter more than the frame time.

### What a still image can't show

Every number above is one frame of a **still camera**, after 60 warm-up frames. That flatters NEE: both denoisers keep a history, and on a still image their history is a long average, which is exactly what NEE needs. What ReSTIR changes most is **motion**: when the camera moves, the history is thrown away at every edge and every newly seen surface, and the denoiser has only this frame's sample to work with. That is where a 1-spp RMSE of 29 instead of 58 shows up: fewer blotches crawling on the walls, less boiling light. The defaults (the boiling filter at 0.7, the clamp at 1.0) were chosen that way, by the user watching Bistro in motion with RR, and the final choice between the configurations is made the same way, not by the table.

## Where it stands

- **For realism in real time, the candidate configuration is ReSTIR DI temporal + ReSTIR GI spatial, through DLSS RR:** the best still image measured through RR (18.25 against NEE's 19.36 after step 10), 29.3 FPS on Bistro's exterior. To be confirmed by eye in motion against DI spatial with the boiling filter.
- **Correctness:** GI is verified against the path tracer on three scenes (furnace, Cornell box, Bistro without clamp: all within 0.6%, after step 10's fix). DI's remaining −3 to −4% is the known bias of the 1/M combination.
- **Open:**
  - the unbiased combination (MIS weights) for DI and GI;
  - a boiling filter for GI, if blotches show in motion;
  - the frame rate (Task 5.17): RayTracing is 25–31 of 29–35 ms; the GPU's ray tracing is the limit, not ReSTIR.

## How to reproduce

From `build/gram-engine/windows/release`, with the environment variables of `main.cpp`:

- **A raw 1-spp frame:** `GRAM_SCENE=bistro-exterior GRAM_LIGHT_SAMPLING=nee|ris|temporal|spatial GRAM_GI=off|initial|temporal|spatial GRAM_ACCUMULATION=accumulate GRAM_DISABLE_PASSES=TemporalBefore,Denoise,Temporal GRAM_CAPTURE_WARMUP=60 GRAM_ROULETTE=0 GRAM_CAPTURE="1:<file>.png" ./Game.exe`.
- **Converged:** the same with `GRAM_CAPTURE="256:<file>.png"`.
- **Denoised:** `GRAM_DENOISER=oidn` (the default chain) or `dlss-rr`, without the accumulation variables.
- **The correctness test:** add `GRAM_INDIRECT_CLAMP=0 GRAM_RESTIR_BOILING=0` and use `GRAM_SCENE=furnace` or `cornell-box-dragon`.
- **Other settings:** `GRAM_GI_HISTORY=<frames>` caps GI's history (30 by default). `GRAM_BENCHMARK="10:<folder>:<note>" GRAM_VSYNC=0` records the speed.
