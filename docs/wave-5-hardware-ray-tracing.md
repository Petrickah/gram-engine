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
| 6 | The pipeline: shader groups, the shader binding table, `traceRaysKHR`; the shaders (raygen with `RayColor`'s loop, iterative, recursion depth 1; a small payload: distance, instance, primitive, barycentrics, side; closest hit filling it; a miss for the sky and one for shadow rays, traced with `ACCEPT_FIRST_HIT_AND_END_SEARCH \| SKIP_CLOSEST_HIT_SHADER`) | user |
| 7 | The game: the scene's buffers out of `RayTracePass` into one object both passes bind; the same outputs, so Accumulate and Denoise don't change; a combo picks the path; `ray_tracing_path` = `hardware (pipeline)` | Claude |
| 8 | Checks: the same 4096-sample capture on every path (only noise apart), the validation layers quiet, `GRAM_BENCHMARK` on `cornell-box-dragon` on every path | both |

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
