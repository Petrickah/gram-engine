# Task 5.4: the two-level BVH, a guide

**Status (2026-12-06):** steps A–D done (A–B by the user, C–D by Claude). What's left is under *Done when*.

What is already in place (the plumbing, 2026-12-06), then the four steps left, each with what to write, where, and how to check it. The goal: moving an object rebuilds only a small tree over the objects (the TLAS), never the triangles. Today, moving anything in the dragon's scene rebuilds the whole 201 127-triangle tree: about 80 ms.

## What is there now

### On the CPU

- **`Gram::BVHTree` is a forest** (`GramEngine/…/Scripting/Math/BVHTree.*`): one array of nodes holding several trees, each one a contiguous block with its root first.
  - `uint32_t Add(span<Primitive>, Strategy, name)` builds a tree after the ones already there, times it, validates it against the shader's stack size (given to the forest's constructor, 32) and returns its root. It returns `BVHTree::NoRoot` (0xFFFFFFFF), adding nothing, when there are no primitives.
  - `Truncate(nodeCount)` drops every tree from that node on, with its stats.
  - `Size()` gives the node count.
  - `GetTrees()` lists the trees: `{ Name, Root, Stats }`. `GetStats()` gives the whole forest's: tree count, primitives, nodes, leaves, the deepest tree, the fullest leaf, the total build time, and the first error, prefixed with its tree's name. It also checks that the trees' node counts add up to the array.
  - The *Debug/Ray Tracer* panel's BVH header shows the forest's stats, with a *Trees* table under them (name, root, primitives, nodes, depth, ms, valid). The benchmark settings carry them as `bvh_forest`.
  - An interior node's `First` is absolute, an index into the forest. A leaf's `First` and `Count` are positions in the array that `Add` reordered: the caller's array, starting at 0 for that tree.
- **The forest's layout** (`RayTracePass`, `m_Forest`): the trees that change most often go last.
  ```
  [ BLASes: built once ][ triangles' tree (world space, to remove) ][ spheres' tree ][ TLAS: to add ]
  0 ............ m_StaticNodeCount ............. m_SphereTreeStart ..................... Size()
  ```
- **`RayTracePass.cpp`'s `BuildTree(what, forest, span<T> items, strategy, boxOf, centroidOf) -> root`** does the whole sequence: primitives from the two lambdas, `Add` (named `what`), reordering of `items`, logging. Use it for the BLASes and the TLAS too.
- **`PackGeometries(device)`** is called once, from the constructor. It turns each `MeshStore` object into:
  - its vertices (`VertexData`, object space), appended to one array;
  - its triangles (`PrimitiveData {Vertex0, Vertex1, Vertex2}`), absolute indices into that array;
  - a `GeometryData {Kind, Root, FirstPrimitive, PrimitiveCount, BoundsMin, BoundsMax}` in `m_Geometries`. `Root` is `NoRoot` for now.

  Then it sets `m_StaticNodeCount` and uploads the three arrays as **static device-local buffers** (`CreateStaticBuffer`): written once, never again.
- **`PackScene`** additionally fills `m_Instances` every frame, one per `Mesh` entity: `InstanceData {ObjectToWorld = M, WorldToObject = inverse(M), Geometry = m.Object, Material}`. `M` is the same matrix the triangles are baked with today.
- **Uploads only when something changed.** `Upload(ctx, binding, data, version)` copies only when this frame-in-flight's copy is older. `m_NodesVersion` and `m_TrianglesVersion` are bumped whenever their data changes. **Bump `m_NodesVersion` whenever you change the forest**, or the GPU keeps the old nodes.

### On the GPU (`RayTracer.pass.ron`, generated into `RayTracer.generated.hlsli`)

| Binding | Buffer | Element | Written |
|---|---|---|---|
| 5 | `Nodes` | `BVHNode` | when the forest changes |
| 6 | `Vertices` | `VertexData` (48 B: position, radius, normal, uv) | once |
| 7 | `Primitives` | `PrimitiveData` (16 B: 3 vertex indices) | once |
| 8 | `Geometries` | `GeometryData` (48 B) | once |
| 9 | `Instances` | `InstanceData` (144 B: 2 matrices, geometry, material) | every frame |

`Params` has `SphereRoot`, `TriangleRoot`, `TlasRoot` (all `g_NoRoot` = 0xFFFFFFFF when absent), `InstanceCount` and `GeometryCount`. The shader still walks only the old trees: `HitBVH(Params.SphereRoot, false, …)` and `HitBVH(Params.TriangleRoot, true, …)`.

Baseline, M4 Pro, Release, 16 samples per pixel at 1920x1080 with the denoiser off, `capture_frame_ms`: random-objects 60.8, cornell-box-dragon 65.9, book 58.3. Captures in `/private/tmp/claude-501/s/343441781431/scratchpad/step3/` (ask Claude to make them again if that folder is gone).

## Step A: a BLAS per geometry (C++)

**Where:** `RayTracePass::PackGeometries`, at the comment `Task 5.4: the BLASes go here`, before the three `CreateStaticBuffer` calls. Building a tree reorders its primitives, so the upload must come after.

**What:** for every geometry `g` with `PrimitiveCount > 0`:
1. Take its primitives as a subspan: `std::span(primitives).subspan(g.FirstPrimitive, g.PrimitiveCount)`.
2. Call `BuildTree` on that subspan, with lambdas that capture `vertices`:
   - **box:** the min and max of the three vertices' `Position`, ± 1e-4, exactly as the current triangle tree does it;
   - **centroid:** the average of the three positions.
3. Store the returned root in `m_Geometries[i].Root`.

Only the primitives inside the geometry's range are reordered. The vertices never move, because the indices point at them.

**Rules:**
- A leaf's `First` is relative to the geometry: the shader reads `Primitives[g.FirstPrimitive + leaf.First + k]`.
- `m_StaticNodeCount = m_Forest.Size()` must come **after** the loop. It's already written below your spot: keep it there. `m_SphereTreeStart` follows from it.
- Name each one after its object (`"BLAS " + object.Name`): the panel's *Trees* table and a validation error then say which.

**Check:** the log shows one `BLAS …: N nodes … built in … ms` per geometry, with no `invalid tree` warning, and the panel's forest says *valid*, with 9 more trees for the dragon's scene. The dragon's BLAS should have about the same node count and depth as today's triangle tree (216 009 nodes, depth 27), since it holds almost the same triangles. Nothing on screen changes yet.

## Step B: the TLAS, every frame (C++)

**Where:** `PackScene`, after the spheres' tree, before `m_NodesVersion++`.

**What:**
1. Compare this frame's instances with the last frame's (`differs`, as for the spheres). When they didn't change and nothing before them in the forest was rebuilt, keep the old TLAS.
2. Otherwise:
   - `m_Forest.Truncate(<where the TLAS starts>)`: remember `m_Forest.Size()` right after the spheres' tree, the same way `m_SphereTreeStart` is kept;
   - `m_TlasRoot = BuildTree("TLAS", m_Forest, std::span(instances), …)`;
   - bump `m_NodesVersion`.
3. **The box of an instance** is its geometry's object-space bounds (`m_Geometries[inst.Geometry].BoundsMin/Max`), moved into the world: transform all **8 corners** by `ObjectToWorld`, then take their min and max. Transforming only `Min` and `Max` is wrong as soon as the object is rotated.
4. **The centroid** is the centre of that world box.
5. `BuildTree` reorders the instances. Keep that order in `m_Instances` (as `m_Spheres` keeps the spheres' order): a TLAS leaf's `First` and `Count` point into it.

**Rules:**
- The TLAS goes last in the forest: it is the tree that changes most often.
- A geometry without primitives has `Root == NoRoot`. Skip its instances: no box, not in the TLAS.
- The forest's stack size (32, in `RayTracePass.hpp`) and the shader's `g_StackSize` cover each tree separately. The TLAS and a BLAS each get their own stack in step C.

**Check:** `TLAS: N nodes` in the log once at startup, then again every frame only while something moves (play `rotate` in random-objects). `Validate` must stay quiet.

## Step C: the two-level walk (HLSL)

**Where:** `RayTracer.hlsl`, next to `HitTriangles`. Then `HitScene` calls it instead of `HitTriangles`, which is step D.

**What:** `bool HitInstances(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)`:
1. Walk the TLAS from `Params.TlasRoot`, like `HitBVH`: a stack, the boxes in **world** space, the nearer child first, the same `reach` and tie rule.
2. At a TLAS leaf, for each `Instances[node.First + k]`:
   1. `GeometryData g = Geometries[inst.Geometry]`.
   2. Move the ray into object space:
      - `origin' = mul(inst.WorldToObject, float4(ray.Origin, 1)).xyz`;
      - `direction' = mul(inst.WorldToObject, float4(ray.Direction, 0)).xyz`.

      **Don't normalize `direction'`.** Then `t` means the same distance along the ray in both spaces: `tmin`, `tmax`, `reach` and the hit's `Distance` need no conversion.
   3. Walk the BLAS from `g.Root` with a **second stack**, the boxes in object space. Use `SafeInverse` of `direction'`, not of the world direction.
   4. At a BLAS leaf, for each primitive: `PrimitiveData p = Primitives[g.FirstPrimitive + leaf.First + j]`. Build a `TriangleData` from `Vertices[p.Vertex0/1/2]`:
      - positions as they are;
      - a normal that is (0, 0, 0) becomes the face's flat normal, `normalize(cross(v1 - v0, v2 - v0))`;
      - `Material = inst.Material`.

      Then call the existing `HitTriangle` with the object-space ray.
   5. On a hit, bring the record back to the world:
      - `Position = RayAt(ray, Distance)` with the **world** ray;
      - `Normal = normalize(mul(rec.Normal, (float3x3)inst.WorldToObject))`. A row vector times the matrix is the transpose of the inverse, which is what normals need. `FrontFace` is unchanged: the sign of `dot(d, n)` survives the transform.
3. `anyHit` (shadow rays): return at the first hit, as `HitBVH` does.

**Rules (the traps already met in this shader):**
- **HLSL 2018** (`-HV 2018`): `?:`, `&&` and `||` evaluate both sides. Never put a buffer read or a call with an `out` parameter behind them: use `if`. This was the dark spot of 3.3b.
- `mul(M, v)` with `M` from these buffers is `M * v` as in glm: the generator writes column after column on both sides.
- `g_SphereTests++` happens inside `HitTriangle`, so the heat map keeps counting.
- **Register pressure.** Two stacks of 32 `uint`s, inlined at every `HitScene` call site. Measure before you believe it (`docs/wave-3-kernel-performance.md`). If it is slower, try a smaller BLAS stack first: the dragon's depth is 27.

**Check:** turn the old path off for a moment (comment out `HitTriangles` in `HitScene`). The image must look the same: same objects, same shading, same shadows. Claude compares the captures with a tolerance; they won't be bit-identical any more, because object-space floats round differently.

## Step D: remove the old triangle path

Once step C draws the same image:
- `HitScene`: `HitInstances` instead of `HitTriangles`. Without the BVH (`UseBvh == 0`), either loop over every instance's primitives or drop the triangles from that debug mode. Your call.
- `PackScene`: stop building `TriangleData` and its tree. **Keep the area lights.** The loop that makes the emissive triangles' `LightData` uses the world positions `M * v`. Keep that part, without pushing into `triangles`.
- Remove `m_TriangleRoot`, `m_PackedTriangles`, `m_Triangles`, `m_TrianglesVersion`, the `Triangles` buffer and `TriangleData` from `.pass.ron`, `triangle_root` and `triangle_count`, and `TriangleRoot` from `Fill`. The panel and the benchmark already show the whole forest.
- The 262 144-triangle cap goes away with them: the static buffers are sized to the scene.

## Done when

- Release, `GRAM_SCENE=cornell-box-dragon`: moving an object costs a TLAS rebuild (well under a millisecond), not 80 ms. Add a rotation to something other than the dragon: its terms forbid animating it (`Content/scenes/cornell-box-dragon/NOTICE.md`).
- Every scene's capture matches today's within noise: random-objects, cubes, cornell-box-suzanne, cornell-box-dragon, book, furnace.
- A benchmark recording before and after (`gram benchmark`): the frame time with nothing moving is no worse than the baseline above, or the cost is written down with its reason.

## Results (2026-12-06)

M4 Pro, Release, 1920x1080, 1 sample per frame. The kernel was measured with `GRAM_DISABLE_PASSES=Denoise` (OIDN costs about 80 ms on the Mac and would hide it), on the dragon's scene with nothing moving, RayTracer pass:

| Kernel | ms |
|---|---|
| Step D as written | 88.2 |
| The hit's normals read once, after the closest triangle is known (`IntersectTriangle` keeps distance, barycentrics and side; `TriangleHit` builds the record at the end of `HitBlas`) | 79.9 |
| The corners' positions in `PrimitiveData` (48 bytes): one read per triangle instead of three through `Vertices` | 74.2 |
| A TLAS stack of 16 instead of 32 | 74.0 (noise, not kept) |

The random-objects, cubes and cornell-box-suzanne captures are bit-identical before and after both changes.

The benchmarks: 20 s each, recorded with `GRAM_BENCHMARK="20:5.4-two-level-bvh:<note>"` (30 warm-up frames, 1 s intervals, then the window closes; `GRAM_PAUSE=1` for the still runs), graphed by `gram benchmark`. RayTracer / frame ms, before (3117b65, one world-space triangle tree) and after:

| Scene | Before | After |
|---|---|---|
| cornell-box-dragon, Suzanne spinning | 66.1 / 93.3 | 68.4 / 69.2 |
| cornell-box-dragon, still | 71.1 / 71.9 | 74.3 / 75.0 |
| random-objects, moving | 49.7 / 52.6 | 41.0 / 43.9 |
| random-objects, still | 59.2 / 62.4 | 51.6 / 54.8 |
| book, moving | 55.0 / 58.4 | 41.5 / 45.0 |
| book, still | 57.7 / 61.0 | 42.2 / 45.6 |

Moving Suzanne no longer rebuilds the dragon's 200 000 triangles (the frame 93 → 69 ms). The one case still slower is the dragon's scene with nothing moving, by 3 ms (4%): the price of moving the ray into each instance's space and keeping two stacks. Every other case is faster, the spheres-only book most of all (its walk no longer carries the triangle loop).
