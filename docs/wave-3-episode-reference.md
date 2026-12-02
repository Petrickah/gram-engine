# Episodes 3 and 4 — reference for the articles (2026-12-02)

What happened in Wave 3, in the order it happened, with the numbers, the bugs and the pictures, so the article can be written without digging through the code. The details behind every line are in `.gram.kanban.md` (the *Done* entries of Tasks 3.1–3.4j, each with who wrote what, the bugs and the numbers), in `docs/wave-3-triangles.md` (the plan), `docs/wave-3-kernel-performance.md` (the performance investigation) and `docs/wave-3-ggx-mis.md` (the materials). This file points at them; it doesn't replace them.

Kanban: Task 3.5 — Episodes 3 and 4. Split decided 2026-12-02: chapters 1–5 are Episode 3 (geometry, Wave 3), chapters 6–11 Episode 4 (light and materials, Wave 4).

## The arc in one paragraph

Wave 2 ended with a GPU path tracer drawing *Ray Tracing in One Weekend*'s spheres. Wave 3 set out to render a scene made in Blender — eight objects, 3359 triangles, four materials — and to compare it with Blender's own render, pixel for pixel. Triangles came first (one, then the file, then a BVH: 61 ms → 3.7 ms), then one material model shaped like Blender's Principled BSDF, then everything the comparison kept exposing: flat normals, the tone curve, a sky whose sun had been cut to 1 by an 8-bit loader, lights the `.blend` turned out to have disabled, a glass pane at 25% alpha, fireflies that were really caustics. Midway the kernel had become three times slower per pixel without anyone noticing why; the cause was code that never ran. The wave ends with GGX metal and glass and multiple importance sampling, written mostly by hand from the papers, and a render within a few percent of Cycles on the big surfaces.

## Chapters, with what to tell

### 1. One triangle (3.1, 2026-11-26)

- Möller–Trumbore in the compute shader, first on the two triangles of the old textured quad.
- A triangle was three spheres marked as its corners, so moving a sphere in the Inspector moved the triangle. A temporary trick, gone by 3.2.
- Review fixes worth a sentence: the closest of triangle and sphere (the first version returned the sky when either missed), no back-face culling (a ray leaving glass hits a back face), epsilons in their own units.

### 2. The Blender scene, loaded (3.2, 2026-11-29)

- An `.obj`/`.mtl` reader for what Blender 5.3 writes; one entity per object, a `Mesh` component holding an index into a store (a mesh doesn't fit a fixed-size component: the first step towards an asset manager).
- Reader bugs: values read from the file stream instead of the line (the loop stopped at the first `Kd`), `mtllib` misspelled, `stoi` throwing on `5//1`.
- **Baseline without a triangle BVH**: RayTracer 54.6 ms, 18 FPS (Release, 640x360, 1 sample, 6 bounces, M4 Pro, MoltenVK).

### 3. A BVH over the triangles (3.3, 2026-11-30)

- The sphere BVH from Wave 2 generalized to `Primitive { Box, Centroid, Index }`: it no longer knows what it holds. One tree per kind, both in one buffer.
- **RayTracer 61.2 ms → 3.68 ms (~16.6x), 16 → 248 FPS**; 3643 nodes, depth 15.
- Bug: the spheres uploaded in the World's order while the tree pointed at its own order — half of them vanished.

### 4. The dark spot (3.3b, 2026-11-30) — a story on its own

- Two triangles of the red sphere black, with SAH only, on the Mac only (fine on the Legion Go S).
- Cause: shaders compile as HLSL 2018 (for AMD's FSR 1 headers), where `?:`, `&&` and `||` evaluate **both** sides. `hit = triangles ? HitTriangle(…, temp) : HitSphere(…, temp)` ran both; the missing sphere copied an unwritten `out` record over the triangle's hit. What an unwritten value holds is up to the driver: hence Mac only.
- Found by elimination: a CPU replica of the tree and its walk (6 million rays, exact), then a GPU view of where the hit got lost. Wrong leads: thin boxes, coplanar faces, Metal's fast math.
- The rule since: never a call with `out` parameters or a buffer read behind `?:`, `&&`, `||`.

### 5. One material for everything (3.4, 3.4e, 3.4b, 2026-11-30)

- `albedo, metallic, roughness, transmission, ior, emission`, like the `.mtl` subset Blender exports; each hit picks one behaviour with those values as probabilities, so 0.5 metallic blends in the average, as Cycles does.
- Blender squares its roughness (`Pr 0.2` is nearly a mirror): **3.4e**.
- Smooth shading from the file's `vn` normals (**3.4b**) — after discovering the `.obj` had been exported *Shade Flat*.
- The startup camera converted from the `.blend` (Z-up to Y-up, the focal length to a field of view), so the two renders can be laid side by side.

### 6. Tone mapping (3.4c, 2026-12-01)

- Values above 1 were clipped: Blender's emissive cube was peach, ours burnt white. A post-process pass: exposure, contrast, a curve (None, Reinhard, ACES, **AgX** — Benjamin Wrensch's minimal fit of Troy Sobotka's, Blender's default), saturation.
- Bugs: exposure applied twice and an alpha of 1.74 with blending on, which subtracted the previous frame (black speckles); GLSL matrices are column-major, HLSL row-major.
- Saturation at 2 turned the gold lime (the bright channel clips, the hue shifts). Good picture.

### 7. Light (3.4f, 2026-12-01) — the longest detour

- Lights as entities (sun, point), next event estimation: at each diffuse hit, a shadow ray to the light.
- The comparison with Blender kept saying "something's missing". Two real causes, found by rendering Blender headless with each light source alone:
  1. **The HDR sky was read on 8 bits.** Its sun reaches 153 000; 8 bits cut it to 1, like a cloud. Loaded as 32-bit float, the sun came back — as fireflies, because a 0.6-degree disc is found by chance.
  2. **The `.blend`'s three point lights are disabled for rendering.** Blender lit the scene with the HDR alone; we had been adding lights it didn't have.
- The fix: take the sun out of the HDR at load (1036 pixels, 29° high, 0.6° wide, ~8.5 W/m²), make it a light, paint its pixels over. Lit by the sky alone, Gram and Blender then matched within a few percent.
- Side finds: the sky's orientation mirrored against Cycles'; an ImGui panel dragged out of the window rendered darker (its swapchain fell back to UNORM through a dangling pointer to a constructor's local).

### 8. Tools for comparing (3.4g, 3.4d)

- `GRAM_CAPTURE` (a capture after N samples, then quit), Take Picture after N samples, benchmarks that run until a sample count and end with their own capture: what made all the comparisons repeatable.
- Fireflies that never settled were **caustics** (a diffuse hit, then gold or glass, then the sun's disc, ~46 000 times the sky): off by default, as Cycles' switch.
- Bounce limits per kind, as Cycles' Light Paths: changed nothing measurable here — a hypothesis disproved, worth one line.

### 9. The Cornell box (3.4h, 2026-12-01)

- The user's own scene: an emissive rectangle in the ceiling, a metal monkey, a frosted glass pane in front.
- Area lights: one emissive triangle picked by power at each diffuse hit. Checked against the light found only by chance: within 1%.
- The pane rendered as fog. Three steps: tilt the microfacet normal instead of the ray (better), sample it with GGX's distribution (better), then the real answer — **the pane has Alpha 0.25** (`d` in the `.mtl`, ignored until then): three rays in four go straight through. A good "read the data before fixing the code" moment.

### 10. Twice as fast by deleting nothing (3.4j, 2026-12-01)

- The kernel had become ~3.3x slower per pixel in a day. The sky texture, the lights, the bounces: each a few ms. **A block of code that never ran in this scene cost 44 ms.**
- Why: no function calls on a GPU, every `HitScene` call site is a copy of the whole BVH walk, and the registers of the hungriest code are reserved for every thread, so fewer threads fit and memory waits can't be hidden. The kernel had seven copies.
- Fix: `RayColor` called once, one shadow ray per hit. **1920x1080: 120 → 63 ms** (random-objects), 147 → 82 ms (Cornell box), the same image.
- The ideas that made it *slower* (one traversal for everything as a state machine, one walk for both trees, a shared stack) are the interesting part: the compiler chain (HLSL → SPIR-V → Metal through MoltenVK) can't be predicted from the source. Measure.
- Echo from Wave 2: the Sharpen pass already cost 0.7 ms at 100% "where it only copies", suspected then to be registers held by unused code.
- Full account: `docs/wave-3-kernel-performance.md`.

### 11. GGX, MIS and glass (3.4i, 2026-12-01/02) — the user's math

- **Metal (a):** GGX's D, Smith's G, Schlick's F, the BSDF and its density, sampling a microfacet with weight `F·G·VdotH / (NdotV·NdotH)`. The **furnace test** (white spheres in a white sky must vanish) passed — and caught a bug from 3.4b: a sphere's normal computed from its hit point *before* the hit point was set. The mirror came out dark grey; isolated by putting F, G and the ratio into the weight one at a time.
- **MIS (b):** shadow rays from glossy surfaces too, weighted against the material's own rays by Veach's power heuristic. Checked: MIS and material rays only average to the same image (Cornell box within 1%; the sun widened to 10° to make the comparison possible at all). The sun's glow under the gold icosphere went from sparkles to smooth; outliers 1073 → 321.
- **Glass (c):** Walter et al.'s weights on reflection and refraction, glass's reflection asked by the shadow rays: **the sun's highlight on the cone appeared** (0.905 against Blender's 0.956; 0.246 before). NaN pixels from smooth normals turned away at grazing angles.
- Cost per frame: ~2–3 ms of 65. The gain is convergence, not FPS: the same clean image with far fewer samples.

## Numbers, with their settings

All on an M4 Pro, macOS, MoltenVK, Release, V-Sync off unless said.

| What | Before | After | Settings |
|---|---|---|---|
| Triangle BVH (3.3) | 61.2 ms, 16 FPS | 3.68 ms, 248 FPS | 640x360, 1 spp, 6 bounces |
| Kernel traversals (3.4j) | 120 ms | 63 ms | 1920x1080, `random-objects`, 12 bounces, `GRAM_CAPTURE` timing |
| Kernel traversals (3.4j) | 147 ms | 82 ms | 1920x1080, `cornell-box` |
| Benchmark, Full HD to 4096 samples | 115.7 ms, 9 FPS, **479 s** (2026-12-01 17:19, V-Sync on) | 65.1 ms, 15 FPS, **270 s** (2026-12-02 11:44) | 1920x1080, 100%, 12 bounces; before 3.4j vs after all of 3.4i |
| Benchmark, 720p 50% + FSR to 4096 | 11.4 ms, 85 FPS, 48 s (17:31) | 6.4 ms, 148 FPS, 28 s (18:28) | 6 bounces; before vs after 3.4j |
| Caustics on vs off (Cornell box, 1024) | 82.1 ms | 81.9 ms | caustics change weights, not ray counts |
| Outlier pixels (fireflies) | 1073 (GGX metal, 1024 spp) | 321 (MIS, 2048) → 282 (glass) | random-objects, 1920x1080 |
| Sun's highlight on the cone (linear) | 0.246 | 0.905 (Blender 0.956) | AgX, 2048 spp |

## Pictures

Not in git (`build/` is ignored); copy what the article uses next to the draft.

- `build/gram-engine/macos/debug/screenshots/3.4-tone-mapping-and-lighting/` — tone mapping and the first lighting: `compare-a-tone-mapping-cubes`, `compare-b-saturation` (the lime gold), `compare-c-before-after` (the start of 3.4 against the HDR sun), `compare-d-blender-vs-gram`, `compare-e-lighting-only`, the bugs `04-bug-alpha-blending-speckles` and `08-bug-sun-sampled-in-a-hemisphere`.
- `build/gram-engine/macos/release/screenshots/wave-3-lighting-and-materials/` — the rest, numbered in story order: `blender-references/`, `1-hdr-sun/` (point lights Blender had off, sky only side by side, the missing highlight), `2-caustics/`, `3-cornell-box/` (the pane from fog to Alpha 0.25, NEE vs chance, final), `4-ggx-metal/` (the furnace before, with the normal bug, passing; the gold), `5-mis/`.
- `build/gram-engine/macos/release/benchmarks/` — today's four recordings with their `_capture.png`; `comparisons-2026-12-02/` (`full-hd-before-3.4j-vs-after-3.4i`, `minimal-before-vs-after-3.4j`, `cornell-caustics-on-vs-off`); yesterday's in `benchmarks-after-lighting-before-ggx/`, Wave 2's in `benchmarks-before-lighting/`.
- Missing: a capture of the HDR sun as fireflies (deleted), the furnace with the glass row before and after c1 is only in a scratch folder.

## Who wrote what

The project's rule: the user writes what's being learned for the first time, Claude the plumbing. In Wave 3 the user wrote Möller–Trumbore, the `.obj` reader, the generalized BVH, the material model, smooth shading, the tone mapping shader, the lights and their next event estimation, and the GGX/MIS/glass math (D, G, F, the densities, the power heuristic, the light densities, the glass weights). Claude wrote the plumbing (buffers, uniforms, panels, scenes, the capture and benchmark tools), reviewed every step, found the 8-bit sky, the disabled lights, the 25% pane and the sphere normal, did the performance investigation and finished MIS's wiring when the user handed it over. Each task's *Done* entry in the kanban says it precisely.

## Things the article can teach

- Compare against a reference, and read the reference's data: two of the biggest "bugs" (disabled lights, a 25% alpha) were in the `.blend`, not the code.
- An 8-bit loader silently clipping an HDR: the energy was in 0.04% of the pixels.
- HLSL 2018's non-short-circuiting operators; unwritten `out` parameters differ per driver.
- On a GPU, dead code costs: register pressure and occupancy, with numbers.
- The furnace test: the cheapest test of a BSDF, and it found a bug outside the BSDF.
- MIS explained by its failure modes: a small sun on a rough surface, a big light on a mirror.

## Left for later (not in the article's promises)

- The sparkles at the cone's base: sunlight *through* glass, which only material rays find.
- Blender's AgX is more saturated than Wrensch's minimal fit (blue drifts towards purple).
- Single-scattering GGX loses energy at high roughness (rough metal darker in the furnace); the pane's glow weaker than Blender's.
- A denoiser (2.w), hardware ray tracing (2.z), a wavefront ray tracer, a two-level BVH (3.y).

## References

- Möller, Trumbore, *Fast, Minimum Storage Ray-Triangle Intersection* (1997).
- Walter, Marschner, Li, Torrance, *Microfacet Models for Refraction through Rough Surfaces* (EGSR 2007).
- Veach, *Robust Monte Carlo Methods for Light Transport Simulation* (1997), chapter 9.
- Pharr, Jakob, Humphreys, *Physically Based Rendering*, 4th edition (pbr-book.org).
- Laine, Karras, Aila, *Megakernels Considered Harmful: Wavefront Path Tracing on GPUs* (HPG 2013).
- Kulla, Conty, *Revisiting Physically Based Shading at Imageworks* (SIGGRAPH 2017 course) — the energy loss the furnace shows.
- Benjamin Wrensch, minimal AgX (MIT); Troy Sobotka, AgX.
- Poly Haven, *Autumn Field (Pure Sky)*, CC0.
