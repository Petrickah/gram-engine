# Interlude 5.5 — Bringing the scenes to life: Sponza and Bistro (Task 5.12, done 2026-12-12)

Until Task 5.12 the ray tracer rendered test scenes: spheres, a Cornell box, the dragon, `random-objects`. Each had a few dozen materials and plain colours, under one sky. Task 5.12 took it to the scenes games are measured on. Crytek's Sponza is 262 k triangles with 37 textures. Amazon Lumberyard's Bistro is 1 M triangles inside and 2.8 M outside, with 59 and 160 textures. This note covers what each scene needed before it looked like its reference pictures, in the order it was done, with the numbers measured along the way. The renderer is the hardware ray tracing pipeline (Task 5.5), denoised by DLSS Ray Reconstruction (Task 5.8, `docs/interlude-5.5-dlss.md`), on an RTX 5060 Ti at 1080p.

Who wrote what: the user wrote the new concepts: bindless textures, the alpha test, bump and normal maps, spec/gloss, emission, Russian roulette, the CDF's binary search, BLAS compaction and the spotlight's cone. Claude wrote the plumbing: the downloads, the `.mtl` reading, components, packing, panels and the lamps' placement.

## Getting the files

Neither scene's files are kept in this repository: both come from Morgan McGuire's Computer Graphics Archive, under CC BY (3.0 for Sponza, 4.0 for Bistro; `Content/scenes/<name>/NOTICE.md`).

- **`gram_download_scene`** (`GramEngine/GramScenes.cmake`, the same pattern as Streamline's DLLs) downloads them at configure time into `build/downloads/`. Each archive is checked by SHA-256 and unpacked once. Bistro is five archives: exterior, interior and three texture folders (`ARCHIVES <url> <hash> <folder>…`).
- **Asset folders** are copied next to the executable recursively, skipping files that haven't changed.
- **Missing from the archives:** `shop_diff.png`, `shop_spec.png` and the ceiling fan's `_emi`. The scene loads without them (see *Missing textures* below).

## Reading what the exporters wrote

The `.obj` loader (`MeshStore`, `GramEngine/…/Scripting/Assets/Mesh.cpp`) was written for Blender's exports. Each scene broke one of its assumptions.

- **Groups:** 3ds Max writes only `g`, never `o`, so `g` is read as an object.
- **Materials inside an object:** a `usemtl` after faces splits the object into `<object>.<material>` parts. Bistro switches back and forth between materials inside one group; the first loader made a new object at every switch, its name growing each time. Now each group keeps one part per material.
- **Units:** Sponza is in centimetres (`SceneSetup::Scale` 0.01).
- **`Tf` isn't always glass:** every Sponza material says `Tf 1 1 1`, 3ds Max's filter colour, which would have made the whole scene transmissive. `Tf` is read as glass only in Blender's files, or where `illum` is 4, 6, 7 or 9.
- **Glass doesn't keep its `map_Kd`:** Bistro's street-light glass has a flat grey `map_Kd` (51) with alpha 8, made for alpha blending in a rasterizer. A refracting surface multiplied by it turned black. Glass from a non-Blender `.mtl` drops it.
- **Limits raised:** 16 384 instances (4096 cut Bistro), and one material per sphere and mesh (512 cut the scene).

The other scenes' captures stayed identical bit for bit through every one of these changes.

## Untextured first

Step 1 loaded Sponza with its geometry only, each material given a random colour from its name (`RandomColors`). This let the parts be told apart and the lighting checked before any texture: 393 objects, 262 267 triangles, 25 materials, 39 ms a frame.

## Textures

- **Bindless** (the user's): every texture of the scene in one descriptor array (set 2: `SamplerState TexturesSampler`, `Texture2D Textures[]`), with descriptor indexing (`ePartiallyBound | eVariableDescriptorCount`). A hit samples it through `NonUniformResourceIndex` with the interpolated UV at mip 0 (`SampleLevel`: ray tracing has no derivatives). The generator learned `texture_array`; a material holds index + 1, 0 meaning none.
- **The alpha test** (the user's): an `AnyHit` in the closest hit's group calls `IgnoreHit()` where the mask is under 0.5. Only instances whose material has `map_d` are `eForceNoOpaque`, so only leaves, chains and plants pay for it.
- **Formats:** colours are sRGB; masks, bump maps and normal maps are `Unorm`; spec maps are sRGB.
- **Sponza's exposure:** its atrium is lit only through the roof and needs +3 EV (`SceneSetup::Exposure`). Auto exposure is Task 5.15.

### Bump, normal, spec/gloss, emission

| `.mtl` statement | Read as | Where |
|---|---|---|
| `map_bump` (Sponza) | a height map: Blinn's bump, the slope by finite differences one texel apart, `-bm` the strength | `BumpNormal` |
| `map_bump` named `_ddn`, `_ddna`, `_normal`, `_nrm`, `_n` (Bistro) | a tangent-space normal map: the UVs' tangent frame, Gram–Schmidt, `2 tex - 1` | `NormalMap` |
| `map_Ks` (78 Bistro materials) | CryEngine's spec/gloss: RGB the specular colour F0, alpha the glossiness; roughness = 1 - gloss, metallic ramping from F0 0.04 to 0.5 | `MaterialAt` |
| `map_Ke` | an emission texture times `EmissionStrength` (1: Bistro's emissive materials all say `Ke 0 0 0`) | `MaterialAt` |

Spec maps needed measuring before they could be read. The first guess, a gloss-only map in alpha, was wrong. The pixels showed CryEngine's layout instead: most dielectrics have black RGB, and `Bronze_01_spec` is (207, 178, 126). Sponza's spec maps have opaque alphas, so gloss comes from alpha only where it varies (`specular_gloss`, found by reading the pixels at load, `VulkanImage::Read`). The normal maps' green convention isn't settled, but nothing looks inverted.

### Missing textures

A texture that didn't load left its bindless slot unwritten while a material still pointed at it. Reading that slot lost the device: the exterior crashed as soon as its spec maps were read. `ToMaterialData` now gives such a texture index 0.

## Performance

Bistro first cost 7× Sponza per pixel at the same resolution. Turning the textures and the any-hit off didn't change that, and neither did the instance boxes a ray crosses (`GRAM_SCENE_STATS=1`: 5.3 Sponza, 8.3 interior, 6.9 exterior). The user's benchmarks put the cost in the bounces: on the interior, RayTracing took 61.9 ms at 12 bounces and 9.5 ms at 1.

- **Russian roulette** (the user's): past 3 bounces, unbiased (means within 0.04% at 512 spp). A closed room keeps every path to its bounce limit; Sponza's open roof lets paths out. The interior went from 100.6 to 86.8 ms.
- **The real cause:** `SampleLight` walked the area lights' CDF linearly at every opaque hit: 925 lights inside, 4096 outside. A binary search (the user's) gave identical captures.

| RR Quality, 1080p | RayTracing before | after | FPS |
|---|---|---|---|
| Bistro interior | 100.6 ms | 10.0 ms | 70 (DLAA 30) |
| Bistro exterior | 760 ms | 21.9 ms | 38 (DLAA 17) |
| Sponza | — | 7.2 ms | — |

Memory: the user's indexed BLAS builds and BLAS compaction (step 0) took the dragon's BLAS from 11.88 to 4.35 MB. The interior takes 2.1 GB of VRAM and the exterior 4.2 GB, most of it uncompressed textures (2.4 GB at mip 0 outside). Loading takes 3 s for the interior and 9 s for the exterior, plus 2 s for the textures.

## Light

Textured, Bistro still looked like night. Its lamps glowed, but a glowing texture isn't in the light list: only a ray reaching it by chance found it. The fix was to make the lights entities of the `World`, like the spheres and meshes.

### The sun

The HDR sky's sun was extracted at load (Wave 4) and lived only inside `RayTracingScene`. It is now a `DirectionalLight` entity with `from_sky`. The panel's *Sun azimuth* and *Sun height* move it, and the sky rotates with its azimuth (`sky_rotation`, `SkyDirection` in the shader), so the HDR's sun disc follows the light. The angles are the panel's own state: read back from the direction, they jumped near 90°.

### The lamps

Claude's plumbing. Every mesh glowing only through `map_Ke` gets a `PointLight` at its centre, coloured by the texture's mean colour: 15 inside Bistro. The file can't say everything, so each scene adds lists in `SceneSetup`:

- **`LampBulbs`:** the street lights' bulbs (28), which have no emission in the file. They get a warm emission and `Material::lamp` 1.
- **`LampShades`:** their glass, `lamp` 2.
- **`LampSpots`:** the spotlights and the facade's bulbs, `lamp` 3. The facade's bulbs (`MASTER_Light_Bulb`, `Ke 3.5`) had been area lights, but the dirty glass's 20 972 emissive triangles crowded them out of the 4096-light cap.
- **`LampPower`:** the exterior uses 300 W.

Lamp meshes and their glass sit under TLAS mask `0x02`, which shadow rays leave out, so a lamp doesn't shadow its own light.

### Spotlights

A new `SpotLight` component, after Blender's Spot (`spot_size`, the whole cone in degrees, and `blend`), packed as `LightData` kind 3. A spot is a point light masked by its cone: the user's `SampleLight` samples the light's sphere like a point light. It drops samples outside `cos_angle` and fades the edge with Cycles' smoothstep (`spot_smooth`).

Finding where a spot points took three tries:

- **The sum of the lens's normals** was unreliable.
- **"Away from the lamp's body"** was wrong for bulbs set into a wall.
- **What works:** each lens is split into connected parts (`SplitLens`, a union-find over positions), and each part shines toward the nearest glass piece within 0.5 m.

The exterior now has 35 point lights, 17 spots and the sun. The terrace and sidewalk are lit, and the interior is no longer night.

### Colour temperature

The user's idea: one slider changing the lamps' hue, from a warm yellow to a bluish white. The quantity is colour temperature, in kelvin, not lumens (lumens measure how much light, which the lamps' watts already set).

- **The colour:** a black body's at that temperature, as Blender's *Blackbody* node gives it. `BlackbodyColor` follows the Planckian locus (Krystek's 1985 rational fit in CIE 1960 uv), converts it to xy, then XYZ, then linear sRGB (D65), and scales it so its brightest channel is 1. Light power stays the lamps' watts.
- **Some values:** 1800 K is a candle, 2700 K a filament bulb, 4000 K a cool white, 6500 K daylight (about white), 10 000 K a bluish white.
- **The panel:** *Lamp temperature*, 1000–12 000 K, next to *Lamp power*, with a swatch of the colour. Its checkbox switches between the black body and the lamps' own colours (the texture's mean, the scene's bulbs), which `CreateLampLights` keeps (`m_LampColors`, `m_LampGlows`), so turning it off brings them back.
- **What it changes:** every lamp's `PointLight` and `SpotLight` colour, and the emission of the scene's bulbs and lenses (`Material::lamp` 1 and 3) at their own brightness, so the glow matches the light. A lamp glowing through its texture (Bistro's interior) keeps the texture's colour on its mesh; only its light changes.
- **Default:** off (`SceneSetup::LampTemperature` 0), so every scene starts with its own colours.

## What's left

- **The wine glasses sparkle:** fireflies through smooth glass, not stopped by turning off *Caustics* or the sky's sun. A per-sample clamp on indirect light is proposed.
- **Many lights:** `SampleLight` picks uniformly among the explicit lights, and the area lights are sampled by power. The exterior's 52 lamps, the sun and its ~4000 area lights are the test case for ReSTIR (Task 5.11).
- **Geometry and memory:** mipmaps and BC7 compression, a binary geometry cache, and instancing of repeated meshes (the interior builds 22% of its triangles as copies: bottles 84×, glasses 71×; the exterior 55%; Sponza 37%).
- **Sky:** a procedural sky (Hosek–Wilkie or Hillaire), so the sun's height and the full time of day aren't bound to one HDR. Seasons, an HDR per season blended by date, remain an idea.
