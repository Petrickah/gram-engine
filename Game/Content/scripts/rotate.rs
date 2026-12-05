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

/// What the camera looks at: the first of these objects the scene has (the dragon's scene, then Suzanne's).
const TARGETS: [&str; 2] = ["dragon_vrip_res2", "Suzanne"];
/// The swing: around the target, from +X (the Cornell boxes' open side, where their cameras stand), back and forth
/// by this many degrees each way, once every PERIOD seconds. A function of time: the same frame, the same view.
const SWING_DEGREES: f32 = 30.0;
const PERIOD: f32 = 8.0;

/// Every camera swings around the target, looking at it and focused on it. Its distance and height stay the
/// scene's own: read from where it is (a swing around the target keeps both), so nothing is remembered between
/// frames (Rust holds no state: a reload or the editor's Stop would lose it).
pub(crate) fn orbit(time: Time, meshes: Query<Mesh>, cameras: Query<Camera>, transforms: Query<Transform>) {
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
    let angle = (SWING_DEGREES * (std::f32::consts::TAU * t / PERIOD).sin()).to_radians();

    // 2. Each camera: placed on the swing, turned toward the target.
    for (entity, mut transform) in transforms.iter_mut() {
        let Some(mut camera) = cameras.get_mut(entity) else { continue };

        let (dx, dz) = (transform.position.x - target.x, transform.position.z - target.z);
        let radius = (dx * dx + dz * dz).sqrt();
        transform.position.x = target.x + radius * angle.cos();
        transform.position.z = target.z + radius * angle.sin();

        // Toward the target, in RayTracePass's convention: forward = (cos p sin y, sin p, -cos p cos y).
        let d = Vec3::new(target.x - transform.position.x, target.y - transform.position.y, target.z - transform.position.z);
        let horizontal = (d.x * d.x + d.z * d.z).sqrt();
        transform.rotation.y = d.x.atan2(-d.z).to_degrees();
        transform.rotation.x = d.y.atan2(horizontal).to_degrees();
        camera.focus_distance = (horizontal * horizontal + d.y * d.y).sqrt();
    }
}
