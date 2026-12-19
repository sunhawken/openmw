#!/usr/bin/env python3
"""Retarget Dark Messiah's first-person swimming clips to the player arms.

Imports `anm_swim_idle` and `anm_swim` from `first_animations_basic.mdl` using
the anatomical bare-hand solver (both hands follow Dark Messiah's open swimming
fingers and loop seamlessly). Emits `idleswim` and directional `swimwalk*` /
`swimrun*` groups into `Animations/brutal_fp` with Dark Messiah's sequence fade.
"""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np

from import_object_grab import ObjectGrabImporter
from import_viewmodel import FPS, Viewmodel


MODEL = 'first_animations_basic'
IDLE_CLIP = 'anm_swim_idle'
MOVE_CLIP = 'anm_swim'
# DM's active stroke reaches slightly above eye level (+1.9 MW at peak reach)
# for submerged swimming. Lowering the stroke arms keeps the hands sweeping
# beneath the water surface when swimming at the surface while staying clearly
# visible in both surface and underwater views.
MOVE_Z_OFFSET = -5.5
MOVE_GROUPS = (
    'swimwalkforward',
    'swimwalkback',
    'swimwalkleft',
    'swimwalkright',
    'swimrunforward',
    'swimrunback',
    'swimrunleft',
    'swimrunright',
)


def sample_loop(vm, clip, z_offset=0.):
    """Sample one complete looping Dark Messiah clip onto bare player arms."""
    natural = vm.duration(MODEL, clip)
    frames = max(2, round(natural * FPS) + 1)
    times = np.linspace(0., natural, frames)
    roll_state = {}
    base_to_mw = vm.to_mw
    if z_offset:
        shift = np.array([0., 0., float(z_offset)])
        vm.to_mw = lambda point: base_to_mw(point) + shift
    try:
        poses = [vm.pose_from_dm(vm.dm_world(MODEL, clip, float(t)), roll_state) for t in times]
    finally:
        vm.to_mw = base_to_mw
    fade = vm.sequence_fade(MODEL, clip)
    if fade <= 0.:
        fade = 0.2
    return times, poses, natural, fade


def emit_loop(vm, folder, group, clip, times, poses, natural, fade):
    """Write one looping KF clip and its gait blend YAML."""
    vm.pending = [dict(
        model=MODEL,
        clip=clip,
        natural=float(natural),
        loop=True,
        fade_in=0.,
        runtime_fade_in=0.,
        loop_period=float(natural),
        loop_lead_in=0.,
        body_camera=None,
        head_camera=None,
        return_fade=0.,
    )]
    marks = [
        (0., 'start'),
        (0., 'loop start'),
        (float(natural), 'loop stop'),
        (float(natural), 'stop'),
    ]
    Viewmodel.write(vm, folder, group, [(0., times, poses)], marks)
    Viewmodel.write_gait_blend_rules(folder, group, fade)
    return dict(
        model=MODEL,
        clip=clip,
        duration=float(natural),
        frames=len(times),
        fade_in=float(fade),
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('vpk-root', 'work-dir', 'skeleton', 'grip-animation', 'camera-contract', 'arms'):
        parser.add_argument('--' + name, required=True, type=Path)
    args = parser.parse_args()

    vm = ObjectGrabImporter(
        args.vpk_root, args.work_dir, args.skeleton, args.grip_animation,
        camera_contract=args.camera_contract, native_eye_height=True,
    )

    folder = args.arms / 'Animations/brutal_fp'
    manifest_path = args.arms / 'weapon-families-import.json'
    manifest = json.loads(manifest_path.read_text())

    idle_times, idle_poses, idle_dur, idle_fade = sample_loop(vm, IDLE_CLIP)
    move_times, move_poses, move_dur, move_fade = sample_loop(vm, MOVE_CLIP, z_offset=MOVE_Z_OFFSET)

    groups = {}
    groups['idleswim'] = emit_loop(vm, folder, 'idleswim', IDLE_CLIP, idle_times, idle_poses, idle_dur, idle_fade)
    for group in MOVE_GROUPS:
        groups[group] = emit_loop(vm, folder, group, MOVE_CLIP, move_times, move_poses, move_dur, move_fade)

    outputs = {}
    for group in ('idleswim', *MOVE_GROUPS):
        for suffix in ('.kf', '.yaml'):
            path = folder / (group + suffix)
            rel = path.relative_to(args.arms).as_posix()
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            manifest['outputs'][rel] = digest
            outputs[rel] = digest

    manifest_path.write_text(json.dumps(manifest, indent=1) + '\n')
    (args.arms / 'swim-import.json').write_text(json.dumps({
        'converter': 'import_swim.py',
        'derived_from_game_files': True,
        'groups': groups,
        'outputs': outputs,
    }, indent=2) + '\n')


if __name__ == '__main__':
    main()
