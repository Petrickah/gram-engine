# The compute ray tracer (archived 2026-12-13)

The scene's first ray tracer, from Wave 2 to Task 5.5:
- **`RayTracer.hlsl`:** a compute kernel walking the software BVH (spheres, then the two-level BVH over the meshes), with a `GRAM_RAY_QUERY` variant through `RayQuery`.
- **`RayTracePass.*`:** its C++ pass and its *Debug/Compute Ray Tracer* panel (Use BVH, the heat map).

It has been off since Task 5.5 step 8, when the ray tracing pipeline proved as fast as ray queries and 8–15 times the software walk (`docs/wave-5-hardware-ray-tracing.md`). It was taken out of the build during Task 5.11, when the path tracer was split into passes. The files are kept here as they were, but nothing builds them: gram generates passes only from `Game/Content`, and CMake lists no source from this folder. They no longer compile against today's shaders and scene.
