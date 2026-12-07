# SPDX-License-Identifier: GPL-3.0-or-later
"""Renders the scene written by ballas-hlr-export through the game's camera,
to compare with the frame the PS2 renderer drew. Flat textured shading, no
lighting: it checks geometry, textures and the camera, not the look.

  blender -b --python tools/frame-trace/render_blender.py -- <export-dir> <out.png> [width]

The image is derived from the game: keep it under build/.
"""
import math
import sys

import bpy
import mathutils

args = sys.argv[sys.argv.index("--") + 1:]
src, out = args[0], args[1]
width = int(args[2]) if len(args) > 2 else 640
cam = {}
with open(src + "/camera.txt") as f:
    for line in f:
        k, *v = line.split()
        cam[k] = [float(x) for x in v]

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.wm.obj_import(filepath=src + "/scene.obj", forward_axis="Y", up_axis="Z")
scene = bpy.context.scene
obj = bpy.data.objects.new("camera", bpy.data.cameras.new("camera"))
scene.collection.objects.link(obj)
scene.camera = obj
up, at = mathutils.Vector(cam["up"]), mathutils.Vector(cam["at"])
# Blender cameras look down -Z with +Y up; screen right is at x up.
m = mathutils.Matrix((at.cross(up), up, -at)).transposed().to_4x4()
m.translation = mathutils.Vector(cam["pos"])
obj.matrix_world = m
obj.data.sensor_fit = "HORIZONTAL"
obj.data.angle = 2 * math.atan(cam["view_window"][0])
obj.data.clip_start, obj.data.clip_end = cam["near"][0], cam["far"][0]
scene.render.engine = "BLENDER_WORKBENCH"
scene.display.shading.light = "FLAT"
scene.display.shading.color_type = "TEXTURE"
scene.render.resolution_x = width
scene.render.resolution_y = round(width * cam["view_window"][1] / cam["view_window"][0])
scene.render.filepath = out
bpy.ops.render.render(write_still=True)
