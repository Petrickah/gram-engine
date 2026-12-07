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
| 2 | BLAS per `MeshStore` geometry (triangles first; spheres later as AABBs), TLAS over the `Mesh` instances (3x4 transform, `instanceCustomIndex` for the instance's data), rebuilt or updated only when an instance moves | user |
| 3 | `RayQuery` in `HitScene` (the compute kernel, `ray_tracing_path` = `compute, ray query`); captures against the software walk | user |
| 4 | The shading code shared: everything but `HitScene` and the entry point moved to `PathTracing.hlsli`, the compute kernel measured unchanged (inlining is sensitive: `wave-3-kernel-performance.md`) | Claude |
| 5 | The pass description and build: `stage: RayTracing` in `.pass.ron` with its entry points, an `AccelerationStructure(name)` resource in the generator, `gram_add_hlsl_raytracing_shader` (dxc `-T lib_6_x`, `-fspv-target-env=vulkan1.2`), a `VulkanRayTracingPass<Params>` next to `VulkanShaderPass` | Claude |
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
- The descriptor: an `eAccelerationStructureKHR` binding written with `vk::WriteDescriptorSetAccelerationStructureKHR` in its `pNext`. `.pass.ron` has no such resource yet (step 5); for step 3 it can be bound by hand next to the generated ones.
