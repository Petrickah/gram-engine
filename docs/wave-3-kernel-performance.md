# The ray tracer's kernel: why it got slow, and what fixed it (2026-12-01)

A record of Task 3.4j's measurements, so nobody repeats the experiments that failed. In one day (Tasks 3.4f–3.4h: lights, an HDR sky in float, area lights, frosted glass) the compute shader `Content/shaders/RayTracer.hlsl` went from 3.5 ms to 11.4 ms at the same settings (640x360 rays, 6 bounces, M4 Pro, MoltenVK). Turning the lights off saved only ~0.6 ms of it, which is what started this.

## How it was measured

- **Release**, `random-objects` (3359 triangles, an SAH tree, the HDR sky with its sun as a light), 1920x1080 at 100%, 1 sample per frame, the bounce limits 12 / diffuse 4 / glossy 4 / transmission 12.
- `GRAM_CAPTURE=200:<png>` (a fixed 1920x1080, saved after 200 samples, then quit); the ms per frame are the log's time from the start of the capture to the screenshot, over 200. Startup is outside it, the first frames' tree build inside: a few ms of bias, the same in every run.
- **Nothing else on the GPU.** A run made while the editor was open gave 192 ms instead of 119.5 (both share the GPU). Runs repeated an hour apart matched within 1 ms (119.5, 119.5, 120.0), so there was no thermal throttling.
- Each experiment was a temporary change to the shader (or an environment variable read by temporary C++), rebuilt, measured, reverted.

## What the time was *not*

| Change (the code stays, only what runs changes) | ms / frame |
|---|---|
| **The kernel as it was** | **119.5** |
| The sky downsampled to 1024x512 (less texture bandwidth) | 115.5 |
| The sky as one 1x1 pixel | 110.6 |
| No sun light (its shadow rays never traced) | 114.1 |
| Max bounces 6 | 104.9 |
| Max bounces 2 / 1 | 61.1 / 33.5 |

The sky texture (128 MB of RGBA32F), the shadow rays' actual work and the bounce limits were each a few ms. One bounce alone, the camera's ray, cost 33.5 ms: as much as six whole bounces had cost per pixel on 2026-11-30.

## What it was: code that never ran

| Removed at compile time | ms / frame |
|---|---|
| The area-light block (no emissive mesh in this scene: it **never ran**) | **75.8** |
| Both shadow-ray traversals | **40.8** |
| ... with one bounce | 10.7 (was 33.5) |

**Why.** A GPU has no real function calls: every call is inlined, so each `HitScene` call site is a complete copy of the BVH walks (its stack array, the box, sphere and triangle tests). The registers a thread needs are those of the hungriest part of the whole kernel, reserved for every thread whether that part runs or not. More registers per thread means fewer threads resident on a core (lower occupancy), and a ray tracer, always waiting on memory (nodes, triangles), then has fewer other threads to switch to while it waits. So everything slows down, the camera's ray included, from code a scene never executes.

The kernel had **seven** traversal copies: `CSMain` called `RayColor` twice (the image, and the heat map's *Whole path*), each with a shadow ray for the suns and points and one for the area lights, plus `PrimaryHit`'s depth ray; and every `HitScene` holds two walks (the triangle tree, the sphere tree).

## What fixed it

| Version | random-objects | cornell-box |
|---|---|---|
| Before | 120 ms | 147 ms |
| **After** | **63 ms** | **82 ms** |

1. **`RayColor` called once** in `CSMain`: the heat map's *Whole path* runs the same loop as the image (the camera-only heat map runs none, `PrimaryHit` gives it its counts).
2. **One shadow ray per diffuse hit**: `SampleLight` picks one light among all (each sun and point, and the emissive triangles as one group, by power within it) and multiplies what it brings by the number of groups, so the mean is unchanged. One call site instead of two.
3. **`anyHit` for shadow rays**: the walk returns at the first hit; a shadow only asks whether something is in the way. (Its own gain was within the noise here; it's the right thing for scenes where shadow rays cross more geometry.)

The image is the same: over both scenes, the frame's mean differs by at most 0.0003 (linear) from the version before.

## What made it worse (don't repeat these without a profiler)

| Idea | ms / frame | Why it seemed right |
|---|---|---|
| **One traversal in the whole kernel**: `CSMain` as a state machine alternating the depth ray, the path's rays and pending shadow rays through a single `HitScene` | 132 (250 with the specialized walks) | Fewest copies possible |
| **One walk for both trees** (both roots on one stack, a leaf's type from its node index) | +26 over two walks | Half the walks per `HitScene` |
| **The depth ray dropped**: depth and the heat map from the first sample's first hit, handed out of `RayColor` | 114 (vs 63 with `PrimaryHit` kept) | One copy fewer |
| **One stack for every walk** (a `static` array at module scope) | 218 | One stack array instead of one per copy |

What these say about this compiler (HLSL → SPIR-V by dxc → Metal by MoltenVK → Apple's GPU compiler):

- **State kept alive across a traversal costs more than a traversal.** The state machine kept the path ray, the shadow ray and the camera's first hit alive through every walk; handing the first hit out of `RayColor` kept a whole `HitRecord` alive through the path. Both lost to an extra copy of the walk.
- **Specialized code beats shared code.** `HitBVH(root, true, ...)` and `HitBVH(root, false, ...)`, inlined with constants, each contain only the triangle or only the sphere test; one walk deciding per leaf carries both, every time.
- **A module-scope array isn't a register array.** It most likely went to memory.
- **The source doesn't predict the result.** Two copies fewer can be slower; every change has to be measured.

## A later fix: the walk pushed boxes it missed (2026-12-02)

`4ba5cde` (the dark spot, Task 3.3b) had turned the interior node's push guards into `dist != g_Miss || top < g_StackSize`. Under the `top + 2 <= g_StackSize` check above them the second half is always true, so both children were pushed whether the ray hit their boxes or not; a missed one was popped, its node read and its box tested again, then dropped. The image was right, every walk did extra work. `0116a81` keeps only `dist != g_Miss`.

Measured as above (Release, `GRAM_CAPTURE=200`, 1920x1080, the scene picked with `GRAM_SCENE`), the shader before and after the fix on the same day's kernel (3.4i-c's GGX glass and `g_Epsilon` included, so heavier than the 63 / 82 ms of "What fixed it"), two runs each:

| Scene | Before (ms/frame) | After (ms/frame) | Change |
|---|---|---|---|
| `random-objects` | 68.3 / 68.4 | 58.4 / 58.3 | −14.6% |
| `cornell-box` | 84.9 / 84.9 | 71.6 / 71.6 | −15.7% |

Runs varied by 0.1 ms at most; the captures are identical bit for bit, before and after. The 3.3 measurement (3.68 ms at 640x360, 1 bounce) was taken before `4ba5cde`, and the 3.50 ms after it showed nothing: at one bounce the extra box tests hid behind the triangle tests. With 12 bounces and a shadow ray per diffuse hit, every walk paid for them.

## Next

- **See the registers instead of guessing them.** On the Mac: Xcode's Metal frame capture of the MoltenVK app (`MTL_CAPTURE_ENABLED=1`) shows a pipeline's register use, occupancy and spills. On Windows: Nsight Graphics on the RTX 5060 Ti (`gram deploy` to the Windows device) shows the same for NVIDIA.
- **Optimizing on NVIDIA won't carry over by itself.** NVIDIA's compiler, register file and occupancy rules are not Apple's, and the Mac goes through two translations (SPIR-V, then MSL) NVIDIA doesn't. What transfers is the principle (few traversal copies, little state alive across them); what each GPU makes of a given change has to be measured on each. Nsight's visibility is the reason to go there, not the hope that a fix found there helps the Mac.
- **The same kernel on the RTX 5060 Ti** (2026-12-02): 26.2 ms/frame for `random-objects`, 25.8 for `cornell-box` at 1920x1080, 2.2× and 2.8× the M4 Pro; both scenes cost the same there. Its captures have rare black (NaN) pixels Blender's don't. `wave-3-windows-rtx-benchmarks.md`.
- **Later, if needed:** a wavefront ray tracer (separate kernels for generating, tracing, shading, with rays in buffers between them) removes the problem at its root, each kernel small; hardware ray tracing (2.z) replaces the hand-written walk altogether.
