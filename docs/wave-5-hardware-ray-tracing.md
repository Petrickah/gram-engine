# Wave 5 — Hardware ray tracing (Task 5.5, plan, 2026-12-07)

The compute path tracer walks its own two-level BVH (Task 5.4, `wave-5-two-level-bvh.md`). This task lets the RTX walk it instead: first with `RayQuery` inside the same compute kernel, then with a ray tracing pipeline of its own. The compute path stays, selectable, and devices without ray queries (the Mac, through MoltenVK) stay on it.

## Why two steps

The acceleration structures (a BLAS per geometry, a TLAS over the instances) are the same for both, and most of the work. Between the steps only one thing changes at a time, and each step is checked against the one before with a capture:

1. **Compute, software BVH** (today): `HitScene` walks `m_Forest`.
2. **Compute, `RayQuery`**: the same kernel; `HitScene` asks the GPU through the TLAS. Everything else (materials, lights, `Scatter`, `RayColor`) is unchanged, so a different image means a wrong BLAS or TLAS. It's also the comparison the DoD asks for: the same kernel, a software walk against a hardware one, on the same GPU.
3. **Ray tracing pipeline**: the same acceleration structures and the same shading code, in a shader library of its own (raygen, miss, closest hit; later intersection for spheres) and a pipeline separate from the graphics and compute ones. What changes is who launches the rays (raygen and `TraceRay` instead of a compute thread) and who receives the hit (closest hit and miss instead of `HitScene`'s return). It opens Shader Execution Reordering later (5.5b).

## Steps

| # | What | Who |
|---|------|-----|
| 1 | The capability and plumbing: `VK_KHR_ray_tracing_pipeline` and its feature (`HasRayTracingPipeline`), the properties the SBT and the builds respect (`GetRayTracingProperties`), the extension functions (`GetDispatch`), buffers reached by address (`AccelerationStructureInput<T>`, the storage, scratch and SBT usages, `GetDeviceAddress`), `VulkanAccelerationStructure` | Claude — **done 2026-12-07** |
| 2 | BLAS per `MeshStore` geometry (triangles first; spheres later as AABBs), TLAS over the `Mesh` instances (3x4 transform, `instanceCustomIndex` for the instance's data), rebuilt or updated only when an instance moves | user — **done 2026-12-07** (2.1–2.3; 2.4, the TLAS rebuilt in the frame's command buffer, later) |
| 3 | `RayQuery` in `HitScene` (the compute kernel, `ray_tracing_path` = `compute, ray query`); captures against the software walk | user (plumbing: Claude) — **done 2026-12-07** |
| 4 | The shading code shared: everything but `HitScene` and the entry point moved to `PathTracing.hlsli`, the compute kernel measured unchanged (inlining is sensitive: `wave-3-kernel-performance.md`) | Claude — **done 2026-12-07** |
| 5 | The pass description and build: `stage: RayTracing` in `.pass.ron` with its entry points, an `AccelerationStructure(name)` resource in the generator, `gram_add_hlsl_raytracing_shader` (dxc `-T lib_6_x`, `-fspv-target-env=vulkan1.2`), a `VulkanRayTracingPass<Params>` next to `VulkanShaderPass` | Claude — **done 2026-12-07** (the generic pass extended rather than a new class, below) |
| 6 | The pipeline: shader groups, the shader binding table, `traceRaysKHR`; the shaders (raygen with `RayColor`'s loop, iterative, recursion depth 1; a small payload: distance, instance, primitive, barycentrics, side; closest hit filling it; a miss for the sky and one for shadow rays, traced with `ACCEPT_FIRST_HIT_AND_END_SEARCH \| SKIP_CLOSEST_HIT_SHADER`) | user — **done 2026-12-08** (6.1–6.3 on 2026-12-07; below) |
| 7 | The game: the scene's buffers out of `RayTracePass` into one object both passes bind; the same outputs, so Accumulate and Denoise don't change; a combo picks the path; `ray_tracing_path` = `ray tracing pipeline` | Claude — **done 2026-12-07**, before step 6 (below) |
| 8 | Checks: the same 4096-sample capture on every path (only noise apart), the validation layers quiet, `GRAM_BENCHMARK` on `cornell-box-dragon` on every path | Claude — **done 2026-12-08** (below) |

## Step 1 (done)

On the RTX 5060 Ti (driver 610.88) the log reads: ray queries enabled, ray tracing pipeline enabled; a group handle of 32 bytes (alignment 32), regions aligned to 64, recursion up to 31, scratch aligned to 128, up to 536 870 911 primitives per geometry and 16 777 215 instances. The validation layers are quiet.

- `VulkanDevice`: `SupportsRayTracingPipeline`, enabled only with ray queries; `GetRayTracingProperties()` (all 0 without them); `GetDispatch()`, a `vk::detail::DispatchLoaderDynamic` made with the device. The Vulkan loader exports only the core functions and vulkan.hpp dispatches statically, so every `KHR` call of this task takes it as its last argument: `device.createAccelerationStructureKHR(info, nullptr, dispatch)`, `cmd.buildAccelerationStructuresKHR(…, dispatch)`, `cmd.traceRaysKHR(…, dispatch)`. `GetBufferAddress(buffer)`.
- `VulkanBuffer`: memory for a buffer with `eShaderDeviceAddress` is allocated with `eDeviceAddress` (refused without ray queries); `GetDeviceAddress()`. `AccelerationStructureInput<T>` (staged once, device-local; also a storage buffer, so a shader can read the same vertices) and, sized at run time, `vkAccelerationStructureStorageUsage`, `vkScratchBufferUsage`, `vkShaderBindingTableUsage`.
- `VulkanAccelerationStructure` (`Renderer/VulkanAccelerationStructure.hpp`): `Create(device, type, size)` makes the buffer and the handle and reads its address; move-only, destroyed with it. What goes into it and its build are step 2's.

## For step 2

- The geometries are already in the shape a BLAS wants: `Gram::Geometry` (`Scripting/Assets/Geometry.hpp`), object-space vertices and 3 indices per triangle. `RayTracePass::PackGeometries` uploads them once as `StaticStorageBuffer`s (`Vertices`, `Primitives`); a build reads its input by address, so with ray queries those become `AccelerationStructureInput<…>` (the same bytes, more usages). `VertexData`'s stride and the position's offset are what the triangles' geometry description takes (`vertexFormat` `eR32G32B32Sfloat`), the indices `eUint32`.
- A BLAS: `getAccelerationStructureBuildSizesKHR` → `VulkanAccelerationStructure::Create` with `accelerationStructureSize` → a scratch buffer of `buildScratchSize` → `buildAccelerationStructuresKHR` in a command buffer (`VulkanDevice::Submit` for the ones built once). `eOpaque` on the triangles (no any-hit), `ePreferFastTrace`.
- The TLAS: one `vk::AccelerationStructureInstanceKHR` per `Mesh` (its 3x4 world matrix, row-major; `instanceCustomIndex` = the instance's index into `Instances`, so the shader finds its geometry and material; `accelerationStructureReference` = the BLAS's `GetDeviceAddress()`), in a buffer by address, rebuilt when `PackScene` finds the instances changed (or `eAllowUpdate` + `eUpdate` for a move), with a barrier from the build (`eAccelerationStructureWriteKHR`) to the compute shader's read before the dispatch.
- The descriptor: an `eAccelerationStructureKHR` binding written with `vk::WriteDescriptorSetAccelerationStructureKHR` in its `pNext`; done in step 3 as a `.pass.ron` resource (below).

## Steps 2 and 3 (done, 2026-12-07)

- **BLAS** (`RayTracePass::BuildBlases`, user): one per `MeshStore` geometry, built once in `PackGeometries` from the `Primitives` buffer as non-indexed triangles (`PrimitiveData`'s 48 bytes: 3 × a position and a vertex index, so `vertexStride` 16, `indexType` `eNoneKHR`, `vertexData` = its address + `FirstPrimitive * 48`). `Primitives` is already in the software BVH's order inside each geometry's range, so the hardware's primitive index `k` is `Primitives[FirstPrimitive + k]`; `Vertices` never moves. The scratch's address aligned up to `ScratchOffsetAlignment` (128 on the RTX). The dragon: 201 031 triangles, an 11.9 MB BLAS, 2.8 MB of scratch.
- **TLAS** (`BuildTlas`, user): one instance per `Mesh` (the 3x4 row-major transform, `matrix[r][c] = M[c][r]`; `instanceCustomIndex` = its index into `Instances`; `eTriangleFacingCullDisable`), built in `OnPrepare` when `PackScene` marks it dirty. It waits for the queue first (the frame in flight may read the old one, and every frame's descriptor set is rewritten): a stall at every move, removed by step 2.4 (the build in the frame's command buffer, with a barrier).
- **The plumbing** (Claude): `acceleration_structures: ["scene"]` in `.pass.ron` (set 0, after the buffers; `PassResource::AccelerationStructure`; the HLSL declaration only under `#ifdef GRAM_RAY_QUERY`), and a compute pass with one compiles twice: `<name>.compute.spv` and `<name>.rayquery.compute.spv` (`-D GRAM_RAY_QUERY=1`, `cs_6_5`), so the plain variant runs where ray queries don't (the Mac). `VulkanShaderPass`: the binding only in the layout with ray queries, `SetRayQueryShader` (a second pipeline, same layouts), `SetAccelerationStructure`, `UseRayQuery`. `RayTracePass`: the panel's *Ray queries* (BVH header), `GRAM_RAY_QUERY=1` without the editor, the variant used only when a TLAS exists (book and furnace stay on compute), `ray_tracing_path` = `compute, ray query`.
- **The query** (`HitInstancesInline`, user): `RayQuery<RAY_FLAG_FORCE_OPAQUE>`, `RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH` for shadow rays, then `Instances[CommittedInstanceID()]`, `Geometries[instance.Geometry].FirstPrimitive + CommittedPrimitiveIndex()`, `TriangleHit` with the world ray and the barycentrics, the normal into the world by `WorldToObject`. Spheres still walk their own tree. The default facing matched the software path (no `eTriangleFlipFacing` needed).
- **Checked**: `cornell-box-dragon`, 256 samples, Debug (validation on), RTX 5060 Ti: both paths the same image to the eye, validation quiet; 113.2 → 29.9 ms a frame (`capture_frame_ms`). Release numbers in step 8.

### The first ray query benchmarks (user, 2026-12-07)

Recorded from the Profiler panel until 4096 samples per pixel: `random-objects` (3359 triangles, no spheres, the HDR sky and its sun), RTX 5060 Ti (driver 610.88), **Debug**, 1920x1080 fixed, 100% (no FSR), V-Sync off, 1 sample per frame, bounces 6 in all (diffuse 4, glossy 4, transmission 6), caustics off, depth of field as a post-process. Means over the whole recording (`benchmarks/2026-12-07_14-*` next to the Debug build):

| Path | Denoise | RayTracer ms | Frame ms | FPS | 4096 samples in |
|---|---|---|---|---|---|
| compute (software BVH) | off | 32.57 | 35.00 | 29.0 | 141.1 s |
| compute, ray query | off | **2.84** | **5.76** | **173.8** | 23.1 s |
| compute, ray query | OIDN (CUDA, fast, async) | 4.37 | 19.76 | 50.6 | 80.6 s |

- The kernel is **11.5x faster** with ray queries (32.6 → 2.8 ms), the frame 6x (35.0 → 5.8 ms): the ray tracer is no longer most of the frame. What's left is the passes after it: DepthOfField's post-process 1.2 ms (a fifth of the frame), the others 0.15–0.4 ms each. The ~175 FPS ceiling is their sum, not a cap.
- The meshes were most of the cost: on this scene the software walk of the two-level BVH costs ~30 ms that the hardware does in under 3. On the dragon (256 spp captures, Debug) the gain was 3.8x (113 → 30 ms a frame), its frame holding more shading per ray (an area light, glass).
- With OIDN the frame is 19.8 ms. The Vulkan timestamps don't see the denoiser itself (it runs on CUDA, outside the command buffer); its cost shows as the frame time over the passes' sum (~13 ms) and as the passes around it slowed by sharing the GPU (RayTracer 2.8 → 4.4 ms, Sharpen 0.3 → 2.1 ms). The denoiser is now the most expensive part of a frame: the next thing to look at for the DoD's 30 FPS with a moving scene (5.6/5.7), not the ray tracer.
- Debug numbers (validation layers on, unoptimized CPU side); Release in step 8. The software path with OIDN wasn't recorded.

## Step 4 (done, 2026-12-07)

`Game/Content/shaders/PathTracing.hlsli` holds the path tracer: `Ray`, `HitRecord`, the random numbers, GGX and MIS, the primitives' own tests (`HitSurface`, `IntersectTriangle`, `HitBox`, `HitSphere`, `Replaces`), `TriangleHit`, `Scatter`, the lights, `RayColor` and `PrimaryHit`. It declares `HitScene` and calls it; the includer includes its generated header first and defines `HitScene` after. `RayTracer.hlsl` keeps only the compute kernel's own: the software walks (`HitBVH`, `HitSpheres`, `HitBlas`, `HitInstances`), `HitInstancesInline` (RayQuery), `HitScene` and `CSMain`.

Checked the strongest way: both variants' SPIR-V (`RayTracer.compute.spv`, `RayTracer.rayquery.compute.spv`), Debug and Release, identical byte for byte before and after the move. Every call is inlined, so where a function is written doesn't reach the compiled kernel; no benchmark needed.

For steps 5 and 7: the shared code names the compute pass's generated types and resources (`RayTracerParams` in `PrimaryHit`'s signature, `Params`, the buffers). The ray tracing pass must declare the same names, the simplest way being one `.pass.ron` description of the scene's resources both passes share.

## Step 5 (done, 2026-12-07)

Decided with the user: the ray tracing pipeline is a pass of its own (`RayTracingPass`, step 7), not a third variant of `RayTracePass`; the scene object both passes bind (step 7) comes before the user's step 6, so its shaders can be seen as soon as they're written.

- **`.pass.ron`**: `stage: RayTracing` with `entries: [RayGen("RayGen"), Miss("Miss"), ClosestHit("ClosestHit")]` (also `AnyHit`, `Intersection`; exactly one `RayGen`), and `shares: "RayTracer"`: the named pass's uniform, buffers, acceleration structures, inputs and outputs, at the same bindings and names (its own lists must be empty; the element structs are generated once in C++). The C++ side gets `Stage = PassStage::RayTracing` and `Entries` (`Gram::PassEntry { Name, Stage }`, `PassShaderStage`); a ray tracing pass's acceleration structures are declared without the `GRAM_RAY_QUERY` fence. Every generated HLSL header now also says `typedef <Name>Params PassParams;`, the name `PathTracing.hlsli` uses (`CalculateRay`, `PrimaryHit`), so the shared code doesn't name the compute pass.
- **Build**: `gram_add_hlsl_raytracing_shader` compiles the library with `-T lib_6_3` into `<name>.raytracing.spv`.
- **Engine**: `VulkanShader::RayTracing(workspace, name, device, Params::Entries)`: one module, one stage per entry in the `.ron`'s order (stage *i* of `data()` is `Entries[i]`, what a shader group names). `VulkanShaderPass` takes `PassStage::RayTracing` (not a separate class, as planned: everything but the pipeline is the same): the ray tracing stages in the layouts' `stageFlags`, `eRayTracingShaderKHR` in the images' barriers, no pipeline made by the base (the derived pass makes it from `GetSetLayouts()` and its shader groups and assigns `m_Pipeline`; `VulkanPipeline` binds with whatever bind point it was made with), and `Record` refusing a pass without a pipeline.
- **Game**: `Content/shaders/RayTracing.pass.ron` and a placeholder `RayTracing.hlsl` (raygen paints magenta, an empty miss and closest hit) that the build compiles: `OpCapability RayTracingKHR`, the three entry points. Not a pass yet (step 7).
- **Checked**: the generator's tests (sharing, the one-RayGen rule, an unknown pass); the compute kernel's SPIR-V, both variants, identical byte for byte (`PassParams` is a typedef); `VulkanShaderPass<RayTracingParams>` compiled by an explicit instantiation; both existing paths run with validation quiet.

## Step 7 (done, 2026-12-07, before step 6)

Decided with the user: the compute ray tracer has done its teaching, so it becomes optional instead of entangled with the rest; interactive ray tracing is for devices with a ray tracing pipeline (the RTX), and the others will get Wave 6's rasterizer. The compute code stays, behind a CMake option.

- **`RayTracingScene`** (`Game/Runtime/src/RayTracingScene.*`): everything both ray tracers draw, out of `RayTracePass`. It packs the World every frame (spheres, materials, lights, instances), uploads the meshes once, keeps the software forest and the BLASes and TLAS, the sky, the camera, the accumulation's count, the four outputs, the render settings and the *Debug/Ray Tracer* panel. It is a pass itself, added first, so its `Record` does this frame's work once, whichever ray tracer then draws: `PackScene`, the TLAS when an instance moved, the outputs at the scene's size, the uniform (`UpdateParams`) and this frame's host-visible buffers.
- **Resources**: `RayTracing.pass.ron` now owns the uniform, buffers, acceleration structure and images, and `RayTracer.pass.ron` is `shares: "RayTracing"` (the other way round from step 5: the compute pass is the optional one). A pass calls `scene.Bind(*this, device, m_Bound)` in its `OnPrepare`: the images and buffers once (`VulkanShaderPass::BindBuffers`/`BindBuffer`, descriptors only), the TLAS again whenever `m_TlasGeneration` moved (a rebuild waits for the queue first, and a pass enabled later had no frame in flight using its sets). `scene.CopyParams(params)` in its `Fill` copies the uniform: generated from the same fields, so the same bytes.
- **Paths**: `AddPath(key, label, select, describe)` fills the panel's *Path* combo; `select` enables or bypasses the pass, `describe` is the `ray_tracing_path` benchmark setting. `SelectPath` stops every other path before starting the chosen one, so the compute kernel's two paths, which share one pass, end up enabled. Keys: `compute`, `ray-query` (the compute pass with the TLAS, when the device has ray queries) and `pipeline` (only with `VK_KHR_ray_tracing_pipeline`). The choice without the editor: `GRAM_RAY_TRACING_PATH=<key>`, or `GRAM_RAY_QUERY=0/1` as before; the default is `ray-query`, then `compute`, then `pipeline`, until step 6 renders.
- **`RayTracePass`**, the compute kernel, built only with `GRAM_COMPUTE_RAY_TRACER` (`Game/Runtime/CMakeLists.txt`, ON for now): binds the scene, copies the uniform and writes over it only its own fields (Use BVH, the heat map and its thresholds), chooses the ray query variant when there's a TLAS (book and furnace have none: plain compute), and dispatches. Its own panel is *Debug/Compute Ray Tracer*.
- **`RayTracingPass`**, the pipeline's pass, for step 6: it loads the library (`VulkanShader::RayTracing`), keeps it in `m_Shader`, binds the scene and copies the uniform. It has no pipeline yet, so the renderer logs *no pipeline to record with* once and skips it. Still to write in step 6: the pipeline (`VulkanPipeline` has no ray tracing factory yet), the shader binding table and `traceRaysKHR`.
- **Checked**: random-objects at 64 samples, Debug, Denoise off, captures identical byte for byte to the previous commit, on both compute paths. The validation layers are quiet. The dragon on both paths in Release. Book on the ray query path falls back to compute. With the option OFF the build runs with only the `pipeline` path and skips it without errors.
- **Next**: step 6 (user), then step 8's comparisons; then `GRAM_COMPUTE_RAY_TRACER` defaults to OFF, and the Mac draws no scene until Wave 6.

### The meshes' software trees only when a path needs them (2026-12-07)

The hardware paths never walk the meshes' software trees, and on the dragon they were most of the start-up: 1.6 s in Debug (84 ms in Release) and 216 197 nodes, ~7 MB on the CPU and again per frame in flight on the GPU. A path now says whether it walks them (`AddPath(…, softwareMeshes)`: only `compute`), and `PackGeometries(device, softwareMeshes)` builds them, the forest's TLAS and a `Nodes` buffer that large only then. The spheres' tree stays on every path: the ray query variant tests the spheres through it, and step 6 plans the same.

A software tree reorders its geometry's primitives, and the hardware BLAS is built from that buffer (`PrimitiveIndex()` reads it in the order given). So choosing `compute` later packs everything again: it waits for the queue, rebuilds the buffers, BLASes, forest and TLAS, and bumps `m_ResourceGeneration`, which makes every pass's `Bind` bind the buffers again. The first choice packs at once, in `SelectPath`, before any frame, as the constructor did. A later one is packed by the next `Record`, never while a frame is being recorded with the old buffers. The trees are never dropped, so going back and forth costs one pack.

Checked: the dragon on `ray-query` packs in 35 ms instead of 1.78 s (Debug). Captures at 32 samples, Denoise off, against the previous commit: random-objects identical byte for byte on both paths, and the dragon on `ray-query` too (the primitives in file order rather than tree order change nothing there). The dragon on `compute` already had two outcomes from run to run before this change (`216e…` and `664d…` on four runs of the previous commit, so the accumulation probably restarts on a frame that depends on timing); the new version gives the same two. A switch from `ray-query` to `compute` at frame 20 repacks, rebuilds the TLAS and draws the same image (other noise: the seed is the frame index); validation quiet.

## Step 6 (in progress, user)

### 6.1–6.3: the pipeline, the shader binding table, `traceRaysKHR` (done, 2026-12-07)

On the `pipeline` path the placeholder raygen's magenta fills the screen, and the validation layers stay quiet.

- **6.1, the pipeline**: `VulkanPipeline::RayTracing(device, shader, setLayouts, groups)` takes the library's stages, the pass's two set layouts and `maxPipelineRayRecursionDepth = 1`. It calls `createRayTracingPipelineKHR` through `GetDispatch()` and wraps the result in a `vk::UniquePipeline`; `VulkanPipeline::Get()` gives the handle. `RayTracingPass`'s constructor makes one group per entry of `RayTracingParams::Entries`: `eGeneral` for `RayGen` and `Miss`, `eTrianglesHitGroup` for `ClosestHit`.
- **6.2, the shader binding table**: `getRayTracingShaderGroupHandlesKHR` returns the group handles packed, `ShaderGroupHandleSize` bytes each. They are copied into one host-visible buffer (`vkShaderBindingTableUsage`) in four regions (`PassShaderRegion`: raygen, miss, hit, callable).
  - While making the groups, the constructor counts each region's groups, and for every group it keeps its region and its position in it.
  - A record's stride is the handle size aligned to `ShaderGroupHandleAlignment`.
  - A region's size is its count times that stride, aligned to `ShaderGroupBaseAlignment`, and each region starts where the previous one ends.
  - Raygen has one record, and its stride must equal its size.
  - Group `g`'s handle sits at `g * handleSize` in what the driver returned, and goes to `offset[region] + position * stride`.
  - Each `vk::StridedDeviceAddressRegionKHR` is `{ buffer address + offset, stride, size }`; the callable region is empty.
- **6.3**: `OnRecord` calls `traceRaysKHR(raygen, miss, hit, callable, width, height, 1)` over `m_Scene.GetExtent()`.

Why a table: a compute dispatch runs one function, but for a traced ray the hardware picks the shader during traversal, from these addresses.
- A miss record is found at `miss.address + MissShaderIndex * stride`.
- A hit group's record is found at `hit.address + stride * (the instance's SBT offset + RayContributionToHitGroupIndex + geometry index * MultiplierForGeometryContributionToHitGroupIndex)`.
- `TraceRay` is given these indices. With one shader per region every index is 0. They matter with a second ray type (a shadow miss) or a second hit group (6b, the spheres as procedural AABBs).

A group is not an entry. A hit group may hold a closest hit together with an any hit or an intersection shader, so one group per entry only works while the library has no `AnyHit` or `Intersection`.

### 6.4–6.5: the shaders (done, 2026-12-08)

- **The payload** carries what the closest hit saw and nothing more: distance (-1 when the miss shader ran), `InstanceID()` (the TLAS instance's `instanceCustomIndex`, its index in `Instances`), `PrimitiveIndex()`, the barycentrics and the side (`HitKind()`). These are the ray query's `Committed*()` values; the raygen does the rest.
- **6.4**: the raygen traced the primary ray and showed the normals: the walls, the dragon's smooth normals and Suzanne's flat ones were right.
- **6.5**: `HitInstancesPipeline(ray, tmin, tmax, anyHit, hit)` has `HitInstancesInline`'s signature. It calls `TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE [| ACCEPT_FIRST_HIT_AND_END_SEARCH], 0xFF, 0, 0, 0, …)` and then `TriangleHit` from the payload. `RayTracing.hlsl` defines `HitScene` with it, followed by `HitSpheres`, so `PathTracing.hlsli`'s `RayColor`, its shadow rays and `PrimaryHit` run unchanged. The raygen is `CSMain` without the heat map.
- The first image was black but kept the box's shape: `HitRecord hitRecord = TriangleHit(…)` declared a local that hid the `out` parameter, which stayed zeroed. Every triangle hit had no normal and material 0.

The cornell-box-dragon at 64 samples (Debug, RTX 5060 Ti, 1920x1080, Denoise off) looks the same on `pipeline` and `ray-query`, apart from noise. The first timings, one short recording each and so only a first look: the ray tracer's pass took **4.21 ms on the pipeline**, **3.34 ms with ray queries** and 67 ms on the compute kernel's software BVH. The pipeline costs a little more than ray queries without SER: every `TraceRay` goes through the SBT, calls the closest hit as a shader of its own and carries the payload. It should pay off with divergent work (5.5b). The software walk's 20× is what the RT cores, the driver's wide compressed BVH and a traversal outside the shader's registers are worth; it isn't a defect of `BVHTree`.

## Step 8: the three paths compared (done, 2026-12-08)

All runs used Windows, the RTX 5060 Ti (driver 610.88), Release, 1920x1080, 1 sample per frame and Denoise off. Each recording ran 20 s through `GRAM_BENCHMARK` and is kept in `benchmarks/5.5-paths/` next to the Release build. *Still* means `GRAM_PAUSE=1`; *moving* means the game's systems ran (the camera orbits, Suzanne spins, and on random-objects the spheres bob). The mean over the 20 one-second rows:

| scene | path | ray tracer ms, still | frame ms, still | ray tracer ms, moving | frame ms, moving |
|---|---|---|---|---|---|
| cornell-box-dragon | pipeline | 5.13 | 7.13 | 4.49 | 8.51 |
| | ray query | 5.14 | 7.04 | 4.36 | 8.01 |
| | compute, software BVH | 68.50 | 69.93 | 63.04 | 70.93 |
| random-objects | pipeline | 3.79 | 6.65 | 3.99 | 8.27 |
| | ray query | 4.00 | 6.84 | 4.26 | 8.44 |
| | compute, software BVH | 45.13 | 47.57 | 30.93 | 38.05 |

- **Pipeline and ray queries cost the same**, within a few percent either way. Step 6's first look (4.21 against 3.34 ms) came from one short Debug recording. Without SER, a `TraceRay` through the SBT and a closest hit costs about as much as the inline walk; the pipeline's lead, if any, will come with 5.5b.
- **The hardware paths are 13–15× faster than the software BVH on the dragon, and 8–11× on random-objects.** Moving adds 1–1.5 ms a frame on the hardware paths, mostly the TLAS rebuild after a `waitIdle` (step 2.4 will move it into the frame's command buffer). One moving pipeline recording had a single 774 ms frame, not seen again.
- **The captures:** the dragon at 4096 samples on each path (`captures/5.5-paths/`). Pipeline against ray query: a mean difference of 0.015 per 8-bit channel, and 120 channels of 6.2 million more than 16 apart. Either one against compute: 0.083, and about 7 600 channels. The mean brightness is the same to 0.02. The hardware paths trace the same TLAS with the same random numbers, so their images are nearly identical. The software walk finds the same surfaces with other rounding, so its paths diverge sooner. Time to 4096 samples: 25 s pipeline, 28 s ray query, 245 s compute.
- **Validation:** the Debug build on each path is quiet. The pipeline on a scene without meshes was not: `book` and `furnace` had no TLAS, and the pipeline's shaders trace against `Scene` whatever the scene holds (VUID-vkCmdTraceRaysKHR-None-08114: a descriptor never written). The compute kernel had avoided it by falling back to its software variant. `BuildTlas` now builds an empty TLAS (0 instances, 0.6 KB). Both scenes render on the pipeline and the layers are quiet.

Then, as decided at step 7, **`GRAM_COMPUTE_RAY_TRACER` is OFF** (`Game/Runtime/CMakeLists.txt`; `.vscode/c_cpp_properties.json` no longer defines it). The scene draws through the pipeline, which is also first in `main.cpp`'s default order (`pipeline`, `ray-query`, `compute`). To compare the paths again, turn the option ON. A device without `VK_KHR_ray_tracing_pipeline`, such as the Mac, draws no scene until Wave 6's rasterizer.
