use crate::prelude::*;

const SPEED: f32 = 60.0;

pub(crate) fn rotate(time: Time, meshes: Query<Mesh>, transforms: Query<Transform>) {
    let t = *time as f32;

    for (entity, mut transform) in transforms.iter_mut() {
        let Some(mesh) = meshes.get(entity) else { continue };
        if mesh.name.as_str() == "Suzanne" {
            transform.rotation.y = (SPEED * t) % 360.0;
        }
    }
}

/// What the camera looks at: the first of these objects the scene has (the dragon's scene, Suzanne's, Bistro's
/// scooter in the street, the beer tap on the bistro's bar).
const TARGETS: [&str; 4] = ["dragon_vrip_res2", "Suzanne", "_lod0_Vespa", "Paris_BeerTap_01_mesh"];
/// The swing: around the target, from where the scene put the camera, back and forth by this many degrees each
/// way, once every PERIOD seconds.
const SWING_DEGREES: f32 = 30.0;
const PERIOD: f32 = 8.0;

/// The swing's angle at a time: 0 at the start, where the scene placed the camera.
fn swing(t: f32) -> f32 {
    (SWING_DEGREES * (std::f32::consts::TAU * t / PERIOD).sin()).to_radians()
}

/// Every camera swings around the target, looking at it and focused on it. Each frame it turns by how much the
/// swing's angle changed since the last one, from where it is: its distance, height and starting side are the
/// scene's own, and nothing is remembered between frames (Rust holds no state: a reload or the editor's Stop would
/// lose it). With a fixed time step (benchmarks, captures) the same frame gives the same view.
pub(crate) fn orbit(time: Time, delta_time: DeltaTime, meshes: Query<Mesh>, cameras: Query<Camera>, transforms: Query<Transform>) {
    // 1. The target's position: read, its guard dropped before any camera is written.
    let mut target = None;
    for name in TARGETS {
        for (entity, transform) in transforms.iter() {
            let Some(mesh) = meshes.get(entity) else { continue };
            if mesh.name.as_str() == name { target = Some(transform.position); break; }
        }
        if target.is_some() { break; }
    }
    let Some(target) = target else { return };

    let t = *time as f32;
    let turn = swing(t) - swing(t - *delta_time);
    let (sin, cos) = turn.sin_cos();

    // 2. Each camera: turned around the target by this frame's part of the swing, then toward the target.
    for (entity, mut transform) in transforms.iter_mut() {
        let Some(mut camera) = cameras.get_mut(entity) else { continue };

        let (dx, dz) = (transform.position.x - target.x, transform.position.z - target.z);
        transform.position.x = target.x + dx * cos - dz * sin;
        transform.position.z = target.z + dx * sin + dz * cos;

        // Toward the target, in RayTracePass's convention: forward = (cos p sin y, sin p, -cos p cos y).
        let d = Vec3::new(target.x - transform.position.x, target.y - transform.position.y, target.z - transform.position.z);
        let horizontal = (d.x * d.x + d.z * d.z).sqrt();
        transform.rotation.y = d.x.atan2(-d.z).to_degrees();
        transform.rotation.x = d.y.atan2(horizontal).to_degrees();
        camera.focus_distance = (horizontal * horizontal + d.y * d.y).sqrt();
    }
}
