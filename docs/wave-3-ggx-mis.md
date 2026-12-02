# GGX and multiple importance sampling (plan, Task 3.4i, 2026-12-01)

A plan and a guide, not a record of what exists. The user writes the math (`Content/shaders/RayTracer.hlsl`); Claude does the plumbing, the furnace scene and the comparisons with Blender. Three steps, each finished, captured and compared before the next: **3.4i-a** metal, **3.4i-b** lights on glossy surfaces with MIS, **3.4i-c** glass.

What it fixes, next to Blender's render of `random-objects`:

- the sun's highlight on the glass cone, the red sphere and the gold, which only appear as scattered white dots;
- the fireflies on the gold and the glass;
- rough metal losing light (darker patches, see the furnace test below);
- the Cornell box pane's glow, weaker than Blender's.

## The words

All vectors normalized, all on the side of the surface the ray came from:

| | In the shader | What it is |
|---|---|---|
| **N** | `hit.Normal` | the surface's normal (the smooth, interpolated one) |
| **V** | `-ray.Direction` | towards where the ray came from (the camera, or the previous hit) |
| **L** | the new direction | where the ray leaves to (or, for a shadow ray, towards the light) |
| **H** | `normalize(V + L)` | the *half vector*: the normal a tiny mirror needs to reflect V into L |
| **alpha** | `roughness * roughness` | GGX's width, Blender's convention (3.4e) |

`NdotV` means `dot(N, V)`, and so on. A rough surface is modelled as many microscopic flat mirrors (microfacets) tilted around N; roughness says how tilted.

A BSDF `f(V, L)` says how much of the light arriving from L leaves towards V. The light a surface sends to the camera from one direction is `f(V, L) × incoming light × NdotL`.

A path tracer that picks L at random with a probability density `pdf(L)` weights what it finds by `f(V, L) × NdotL / pdf(L)`: rarer directions count more, so the average is right whatever the choice. That ratio is the `attenuation` `Scatter` returns. Today's diffuse is exactly this: `f = albedo / π`, `pdf = NdotL / π`, ratio = albedo.

## Step a — metal (3.4i-a)

### The three functions

**D — how many microfacets face H** (the GGX / Trowbridge-Reitz distribution):

```
D(H) = alpha² / (π · (NdotH² · (alpha² − 1) + 1)²)
```

A narrow peak at H = N for small alpha (a near mirror), wide for large alpha.

**G — how many of them are neither hidden nor in shadow** (Smith's masking-shadowing, separable form):

```
G1(X) = 2 · NdotX / (NdotX + sqrt(alpha² + (1 − alpha²) · NdotX²))
G(V, L) = G1(V) · G1(L)
```

At grazing angles the microfacets hide each other; without G a rough metal's rim glows.

**F — how much one microfacet reflects** (Schlick's approximation of Fresnel):

```
F(VdotH) = F0 + (1 − F0) · (1 − VdotH)⁵
```

For a metal `F0` is its color (`mat.Albedo`): gold reflects gold. At grazing angles everything tends to white.

### The BSDF and how to sample it

```
f(V, L) = D(H) · G(V, L) · F(VdotH) / (4 · NdotV · NdotL)
```

Sampling: `SampleGgxNormal(N, alpha, g_Seed)` already exists (3.4h). It picks a microfacet normal H with density `D(H) · NdotH`; the ray then leaves mirrored about it, `L = reflect(ray.Direction, H)`. Turning the density of H into the density of L (the reflection doubles angles) gives:

```
pdf(L) = D(H) · NdotH / (4 · VdotH)
```

And the weight, `f · NdotL / pdf`, where D and the 4s cancel:

```
weight = F(VdotH) · G(V, L) · VdotH / (NdotV · NdotH)
```

Worth checking on paper: it's the reason the sampling is chosen this way, D never has to be computed for the path's own rays.

### What to write

1. `float  GgxD(float NdotH, float alpha)`
2. `float  SmithG1(float NdotX, float alpha)`
3. `float3 SchlickF(float3 F0, float VdotH)`
4. `float3 EvalGgx(float3 N, float3 V, float3 L, float alpha, float3 F0)`: `f(V, L)` above (0 when `NdotL <= 0` or `NdotV <= 0`). Not used yet by step a: step b's shadow rays need it.
5. `float  GgxPdf(float3 N, float3 V, float3 L, float alpha)`: `pdf(L)` above. Also for step b.
6. In `Scatter`, the metal branch, instead of today's `reflect(...) + roughness² · RandomUnitVector(...)`:

   ```
   H = SampleGgxNormal(N, alpha, g_Seed)
   L = reflect(ray.Direction, H)
   if (dot(N, L) <= 0) return false          // below the surface: the microfacet sent it inward
   attenuation = F(VdotH) · G(V, L) · VdotH / (NdotV · NdotH)
   ```

   with `lobe = g_LobeGlossy` as now.

Two habits from this shader: guard every denominator (`max(x, 1e-4f)`) so grazing angles don't make NaNs, and `if`, never `?:`/`&&`/`||`, around a call (HLSL 2018 evaluates both sides).

### Checks

- **Roughness 0** must stay a mirror: alpha = 0 makes H = N, so L is the perfect reflection, and the weight is F (G = 1, the dot products equal). Look at the gold and the furnace's second sphere.
- **The furnace** (`GRAM_SCENE=furnace`): white spheres in a uniform white sky, left to right diffuse, then metal at roughness 0, 0.25, 0.5, 0.75, 1. A surface that reflects all the light it gets, lit the same from everywhere, sends back exactly that light: each sphere should disappear into the sky. Expected: rough metal darker, from roughness 0.5 up and at roughness 1 over the whole sphere, not just its rim (GGX here is single scattering: light that bounces between microfacets is lost, 30–40% at alpha 1 even head-on, as Kulla and Conty's plots show), and small black ellipses where mirror spheres face each other (the glossy bounce limit runs out). Anything else, a sphere brighter than the sky, a dark middle or a dark half, is a mistake in the math. Today's model, for comparison (2026-12-01): the rough spheres have dark patches and dark halves, light lost whenever the random push sent the ray under the surface. Measured with step a done (sRGB, AgX, the sky at 202; centre / half radius / near the rim): diffuse and roughness 0 at 202 everywhere, 0.25 at 202 / 202 / 196, 0.5 at 199 / 197 / 180, 0.75 at 182 / 182 / 178, 1 at 153 / 150 / 160. The test also caught a bug outside the BSDF: `HitSurface` computed a sphere's normal from `rec.Position` before setting it (since 54eedae), so the mirror came out dark grey.
- **Blender**: `random-objects`' gold (roughness 0.25) and Suzanne, against `random-objects-render.png` (Claude renders and compares).

## Step b — lights on glossy surfaces, and MIS (3.4i-b)

### The problem

Next event estimation (3.4f) only runs at diffuse hits. A glossy surface finds a light only when its own sampled ray happens to hit it, which for the sun's 0.6-degree disc is rare: a highlight made of scattered white dots, and caustics too noisy to keep on.

Asking the light from a glossy hit too (`SampleLight` gives L and what the light brings) isn't enough alone: for a near-mirror the light sample almost never falls inside the narrow reflection, so the highlight is noisy the other way round. Each method is good exactly where the other is bad:

| | Small light (the sun) | Big light (the Cornell box's rectangle) |
|---|---|---|
| **Rough surface** | light sampling good | both fine |
| **Near mirror** | BSDF sampling good | BSDF sampling good |

### Multiple importance sampling

Use both, and weight each one's result by how likely it was to be found that way compared with the other. For a direction L that both could have produced, with `pL` the light sampling's density for it and `pB` the BSDF's (both per solid angle), Veach's **power heuristic**:

```
wL = pL² / (pL² + pB²)      for what the shadow ray found
wB = pB² / (pL² + pB²)      for what the BSDF's own ray found
```

`wL + wB = 1`: nothing counted twice, and each result counts mostly where its method is the better one. The current rule (a light found after a diffuse hit isn't added, the shadow ray already counted it) is MIS with weights 1 and 0; it goes away.

### The densities

- **BSDF**, `pB(L)`: diffuse `NdotL / π`; glossy `GgxPdf(N, V, L, alpha)` (step a); a lobe that can't be asked (glass's refraction) has none, its ray's weight `wB = 1`. A material mixes lobes by probability (`Scatter` picks one: transmission, metallic, else diffuse), so the honest `pB` is the mix: `P(diffuse) · pdiffuse + P(glossy) · pglossy`. A first version can use only the chosen lobe's; note it if so.
- **Light**, `pL(L)`, including the probability of picking that light (`1 / groups`, as `SampleLight` divides):
  - a sun: uniform in its cone, `1 / (2π · (1 − cos_angle))`;
  - an emissive triangle: per area it's `1 / Weight` (Weight = area / probability of picking it); per solid angle, `d² / (cosLight · Weight)`;
  - a point light isn't geometry: a BSDF ray can't hit it, so its shadow ray keeps `wL = 1`.

### What changes

1. At every hit whose lobe can be asked (diffuse, glossy): `SampleLight`, then `contribution = f(V, L) · E · NdotL · wL / (light's selection probability, as now)`, with `f` the diffuse or `EvalGgx`, and `pB` from the same L.
2. The path's ray remembers the density it was sampled with (`lastPdf`). When it reaches a sun's disc or an emissive triangle: add the light times `wB`, with `pL` computed for that light at that point (`SunsSeenAlong` and the emission branch).
3. Caustics: MIS makes most of them far less noisy; the *Caustics* switch stays, maybe on by default afterwards. Measure before deciding.

### In this shader, in order (written 2026-12-01, after step a)

Each piece compiles and can be checked before the next.

**b1 — the material as a whole.** `Scatter` picks one lobe at random, with these probabilities: transparency `Tr`, else transmission `T`, else metal `M`, else diffuse. A shadow ray asks the whole material at once, so it needs the mix of the lobes that reflect (the transparent and refracting parts can't send light back towards a light that's on this side):

```
opaque = (1 − Tr) · (1 − T)
MaterialEval(mat, N, V, L) = opaque · ( M · EvalGgx(N, V, L, alpha, albedo) + (1 − M) · albedo / π )     (0 when NdotL ≤ 0)
MaterialPdf (mat, N, V, L) = opaque · ( M · GgxPdf (N, V, L, alpha)         + (1 − M) · NdotL / π )
```

and `PowerHeuristic(float pA, float pB)` = `pA² / (pA² + pB²)` (0 when both are 0).

**b2 — what a light sample says about itself.** `SampleLight` today returns the whole contribution, albedo / π included. Split it: it returns the direction `L`, the shadow distance, what arrives divided by the probability of having picked that point (`lightOverPdf`: a sun `E · groups`, an emissive triangle `Le · cosLight · Weight / d² · groups`, a point `I / d² · groups`), and the density per solid angle it was picked with (`lightPdf`), for MIS:

```
SunPdf(light)              = 1 / (2π · (1 − cos_angle)) / groups
AreaPdf(Le, d², cosLight)  = luminance(Le) / Params.AreaLightPower · d² / cosLight / groups
a point light              = 0   (a BSDF ray can't hit it: wL = 1)
```

The area one: picking triangle i has probability `luminance(Le) · areaᵢ / total power`, a uniform point on it `1 / areaᵢ`, so per area it's `luminance(Le) / total power` whatever the triangle, and per solid angle `d² / cosLight` times that. `Params.AreaLightPower` is the total (Claude added it with this plan).

**b3 — the shadow ray, at every hit.** Not only when `Scatter` chose diffuse: `MaterialEval` already holds every reflecting lobe in its proportion, so the shadow ray runs once per hit, before or after `Scatter`, skipped where `opaque` is 0 (clear glass):

```
contribution = MaterialEval(V, L) · cosSurface · lightOverPdf · wL,   wL = PowerHeuristic(lightPdf, MaterialPdf(V, L)), or 1 when lightPdf = 0
```

`attenuation` is the path's before this hit, as now.

**b4 — the path's own rays.** After `Scatter`, keep `lastPdf = MaterialPdf(mat, N, V, newDirection)` when the lobe was diffuse or glossy, `0` after a transparency pass or a refraction, and `0` for the camera's ray (nothing could have sampled those: weight 1). Then:

- a ray that leaves to the sky inside a sun's disc: the sun's radiance times `wB = PowerHeuristic(lastPdf, SunPdf)`, or 1 when `lastPdf` is 0 (`SunsSeenAlong` takes the weight);
- a ray that hits a `sampled` emissive triangle: its emission times `wB = PowerHeuristic(lastPdf, AreaPdf(Le, hit distance², |dot(hit normal, ray direction)|))`, or 1.

`lastDiffuse` and its rules go away: the weights do their job. `anyDiffuse` stays for the *Caustics* switch.

### Done (2026-12-01)

As b1–b4 above, plus `Scatter`'s `opaquePart` (glass's reflection is `g_LobeGlossy` too, but shadow rays don't ask glass) and *Caustics* off dropping the metal's share of a shadow ray after a diffuse hit, as it drops the BSDF rays'. MIS and BSDF rays only agree: the Cornell box within 1%; random-objects with its sun widened to 10 degrees and the exposure at −3 EV, to the third decimal. With the real 0.6-degree sun, BSDF rays only find it as rare huge values an 8-bit capture clips, so that comparison can't be made on the real sun.

### Checks

- **Unbiased**: a scene rendered with MIS and with BSDF sampling only (no shadow rays) must average to the same image, as for the area lights in 3.4h. The furnace stays invisible (no lights there, nothing changes).
- **The sun's highlight** on the cone, the red sphere and the gold, against Blender.
- **Fireflies**: the count of pixels far above their neighbourhood, at 2048 samples, as in 3.4g.
- **Performance**: every line here is inside the kernel. Measure before and after (`docs/wave-3-kernel-performance.md`); keep one shadow ray per hit and one `HitScene` call site for it.

## Step c — glass (3.4i-c)

Frosted glass already picks a GGX microfacet (3.4h) and reflects or refracts about it with the exact dielectric Fresnel (`reflectance`) as the choice between the two, but its weight is the albedo for every sample. The complete version (Walter, Marschner, Li, Torrance, *Microfacet Models for Refraction through Rough Surfaces*, EGSR 2007):

- the **reflection** weight: as metal's, with the dielectric Fresnel already spent on the choice: `G · VdotH / (NdotV · NdotH)`;
- the **refraction** weight: the same form, `G · VdotH / (NdotV · NdotH)` with G for the refracted direction (the refraction's own density and Jacobian cancel the same way when H comes from `D · NdotH`), times the glass's color;
- `G1` on both sides of the surface, the dot products in absolute value;
- glass's lobes get MIS from step b only for the reflection; the refraction keeps `wB = 1` (no light sampling through glass: shadow rays still stop at it, glass casts a black shadow).

Done 2026-12-02: the weight on both, and glass's reflection added to `MaterialEval`/`MaterialPdf` (`EvalGgx` with F0 = r0 ≈ 0.04, its density times Fresnel), so shadow rays find the sun's highlight on the cone. Two traps on the way: a smooth-shaded normal can face away from the ray at grazing angles (`NdotV` < 0 made `SmithG1` explode into NaN pixels: the weight needs `NdotV > 0`), and `pow` of `1 − cos` when `cos` rounds past 1 (`saturate` it).

Checks: the Cornell box's pane and its glow against Blender, the cone's tip (dark as Blender's since 3.4h; it must stay so), the furnace with a white glass sphere added (it should vanish too, apart from total internal reflection's own darkening at roughness 0).

Later, not in 3.4i: visible-normal sampling (Heitz 2018), less noise at grazing angles; multiple-scattering compensation, the furnace's dark rims gone; Blender's dielectric layer on diffuse (the floor ~8% darker in Blender than here, 3.4f).

## References

- Walter et al., *Microfacet Models for Refraction through Rough Surfaces* (EGSR 2007): GGX, the sampling, the refraction.
- Veach, *Robust Monte Carlo Methods for Light Transport Simulation* (PhD thesis, 1997), chapter 9: multiple importance sampling and the power heuristic.
- Pharr, Jakob, Humphreys, *Physically Based Rendering*, 4th edition (free at pbr-book.org): chapters 9 (reflection models) and 13 (light transport, MIS).
- Heitz, *Sampling the GGX Distribution of Visible Normals* (JCGT 2018).
