#!/usr/bin/env python3
"""
YAWN 3D Model Batch-Optimizer (Blender 5.2+ headless)

Turns raw downloaded CC0 / CC-BY 3D models (Sketchfab .glb/.gltf/.zip,
Smithsonian scans, NASA 3D Resources, Poly Haven, .obj, .fbx, .stl, .ply)
into fast, centered, normalized, texture-packed .glb files ready for YAWN.

Usage (runs Blender headless automatically):
    python3 scripts/optimize_3d_models.py
    python3 scripts/optimize_3d_models.py ~/Downloads/sketchfab_skull.glb
    python3 scripts/optimize_3d_models.py ~/.yawn/models3d_raw --prefix "Anatomy - "
    python3 scripts/optimize_3d_models.py /path/to/scans --target-tris 25000 --max-tex 1024

Default input:  ~/.yawn/models3d_raw/
Default output: ~/.yawn/models3d/
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

DEFAULT_BLENDER = "/home/tkleisas/blender/blender-5.2.2-linux-x64/blender"
DEFAULT_IN_DIR  = os.path.expanduser("~/.yawn/models3d_raw")
DEFAULT_OUT_DIR = os.path.expanduser("~/.yawn/models3d")
THUMB_CACHE_DIR = os.path.expanduser("~/.yawn/cache/model_thumbs")

SUPPORTED_EXTS = (".glb", ".gltf", ".obj", ".fbx", ".stl", ".ply", ".zip")


def running_inside_blender() -> bool:
    try:
        import bpy  # noqa: F401
        return True
    except ImportError:
        return False


def find_blender(explicit: str | None = None) -> str:
    if explicit and os.path.isfile(explicit):
        return explicit
    env_b = os.environ.get("BLENDER_BIN")
    if env_b and os.path.isfile(env_b):
        return env_b
    if os.path.isfile(DEFAULT_BLENDER):
        return DEFAULT_BLENDER
    found = shutil.which("blender")
    if found:
        return found
    raise SystemExit(
        f"Blender executable not found. Pass --blender /path/to/blender or set BLENDER_BIN."
    )


def parse_args(argv):
    p = argparse.ArgumentParser(description="Optimize 3D models for YAWN via headless Blender.")
    p.add_argument(
        "inputs", nargs="*", default=[DEFAULT_IN_DIR],
        help="Input file(s) or folder(s) containing .glb/.gltf/.obj/.fbx/.stl/.ply/.zip "
             f"(default: {DEFAULT_IN_DIR})"
    )
    p.add_argument("-o", "--out-dir", default=DEFAULT_OUT_DIR,
                   help=f"Output directory for optimized .glb files (default: {DEFAULT_OUT_DIR})")
    p.add_argument("--prefix", default="",
                   help='Optional filename prefix, e.g. "Anatomy - " or "Spacecraft - "')
    p.add_argument("--target-tris", type=int, default=30000,
                   help="Max triangle budget for static meshes (default: 30000; 0 disables decimation)")
    p.add_argument("--max-tex", type=int, default=1024,
                   help="Max texture dimension in pixels (default: 1024; 0 disables downscaling)")
    p.add_argument("--extent", type=float, default=2.0,
                   help="Normalized bounding-box max extent in world units (default: 2.0)")
    p.add_argument("--rotate-x", type=float, default=0.0,
                   help="Optional extra X rotation in degrees before export")
    p.add_argument("--rotate-z", type=float, default=0.0,
                   help="Optional extra Z rotation in degrees before export (e.g. 180 to face front)")
    p.add_argument("--blender", default=None, help="Path to Blender executable")
    p.add_argument("--keep-thumbs", action="store_true",
                   help="Do not clear ~/.yawn/cache/model_thumbs/ after export")
    return p.parse_args(argv)


# ─────────────────────────────────────────────────────────────────────────────
# Blender-side processing
# ─────────────────────────────────────────────────────────────────────────────
def run_in_blender(args):
    import bpy
    import math
    from mathutils import Vector, Euler

    def clear_scene():
        bpy.ops.wm.read_factory_settings(use_empty=True)

    def import_model(path: str):
        ext = os.path.splitext(path)[1].lower()
        if ext in (".glb", ".gltf"):
            bpy.ops.import_scene.gltf(filepath=path)
        elif ext == ".obj":
            bpy.ops.wm.obj_import(filepath=path)
        elif ext == ".fbx":
            bpy.ops.import_scene.fbx(filepath=path)
        elif ext == ".stl":
            bpy.ops.wm.stl_import(filepath=path)
        elif ext == ".ply":
            bpy.ops.wm.ply_import(filepath=path)
        else:
            raise ValueError(f"Unsupported extension: {ext}")

    def extract_zip_model(zip_path: str, tmp_dir: str) -> str | None:
        with zipfile.ZipFile(zip_path, "r") as zf:
            zf.extractall(tmp_dir)
        # Sketchfab source archives often nest a second .zip under source/*.zip;
        # recursively unpack any nested zips up to 2 levels deep.
        for _ in range(2):
            nested = []
            for root, _, files in os.walk(tmp_dir):
                for f in files:
                    if f.lower().endswith(".zip"):
                        nested.append(os.path.join(root, f))
            if not nested:
                break
            for nz in nested:
                try:
                    with zipfile.ZipFile(nz, "r") as nzf:
                        nzf.extractall(os.path.dirname(nz))
                except Exception:
                    pass
                try:
                    os.remove(nz)
                except Exception:
                    pass
        # Prefer .glb > .gltf > .fbx > .obj > .ply > .stl
        priority = (".glb", ".gltf", ".fbx", ".obj", ".ply", ".stl")
        found = {}
        for root, _, files in os.walk(tmp_dir):
            for f in files:
                ext = os.path.splitext(f)[1].lower()
                if ext in priority and ext not in found:
                    found[ext] = os.path.join(root, f)
        for ext in priority:
            if ext in found:
                return found[ext]
        return None

    def count_tris(mesh_objs) -> int:
        deps = bpy.context.evaluated_depsgraph_get()
        total = 0
        for o in mesh_objs:
            ev = o.evaluated_get(deps)
            me = ev.to_mesh()
            me.calc_loop_triangles()
            total += len(me.loop_triangles)
            ev.to_mesh_clear()
        return total

    def scene_world_bbox(mesh_objs):
        min_v = Vector((1e18, 1e18, 1e18))
        max_v = Vector((-1e18, -1e18, -1e18))
        deps = bpy.context.evaluated_depsgraph_get()
        has_pts = False
        for o in mesh_objs:
            ev = o.evaluated_get(deps)
            M = ev.matrix_world
            for corner in ev.bound_box:
                p = M @ Vector(corner)
                min_v.x = min(min_v.x, p.x); min_v.y = min(min_v.y, p.y); min_v.z = min(min_v.z, p.z)
                max_v.x = max(max_v.x, p.x); max_v.y = max(max_v.y, p.y); max_v.z = max(max_v.z, p.z)
                has_pts = True
        return (min_v, max_v) if has_pts else (Vector((0, 0, 0)), Vector((1, 1, 1)))

    def optimize_one(src_path: str, out_path: str):
        clear_scene()
        src_size = os.path.getsize(src_path)

        tmp_dir = None
        actual_src = src_path
        if src_path.lower().endswith(".zip"):
            tmp_dir = tempfile.mkdtemp(prefix="yawn_opt_")
            actual_src = extract_zip_model(src_path, tmp_dir)
            if not actual_src:
                shutil.rmtree(tmp_dir, ignore_errors=True)
                print(f"[SKIP] {os.path.basename(src_path)}: no supported 3D file inside zip")
                return False

        try:
            import_model(actual_src)

            # Remove cameras & lights
            for o in list(bpy.data.objects):
                if o.type in ("CAMERA", "LIGHT", "LIGHT_PROBE", "SPEAKER"):
                    bpy.data.objects.remove(o, do_unlink=True)

            mesh_objs = [o for o in bpy.data.objects if o.type == "MESH"]
            armatures = [o for o in bpy.data.objects if o.type == "ARMATURE"]
            if not mesh_objs:
                print(f"[SKIP] {os.path.basename(src_path)}: 0 meshes found")
                return False

            tris_before = count_tris(mesh_objs)
            is_skinned = len(armatures) > 0 or any(
                m.type == "ARMATURE" for o in mesh_objs for m in o.modifiers
            )

            if not is_skinned:
                # 1. Bake world transforms directly into each static mesh & unparent
                import bmesh
                from mathutils import Matrix
                for o in mesh_objs:
                    mw = o.matrix_world.copy()
                    o.parent = None
                    o.matrix_world = Matrix.Identity(4)
                    o.data.transform(mw)
                    o.data.update()

                # Remove leftover empty hierarchy nodes
                for o in list(bpy.data.objects):
                    if o.type != "MESH":
                        bpy.data.objects.remove(o, do_unlink=True)

                # 2. Join all static chunks into ONE mesh (Sketchfab splits large scans
                #    into 65,532-vert uint16 WebGL chunks; joining preserves all material
                #    slots & UVs and lets welding stitch every chunk seam watertight!)
                bpy.ops.object.select_all(action='DESELECT')
                for o in mesh_objs:
                    o.select_set(True)
                bpy.context.view_layer.objects.active = mesh_objs[0]
                if len(mesh_objs) > 1:
                    bpy.ops.object.join()
                merged = bpy.context.active_object
                merged.name = "Model"
                mesh_objs = [merged]

                # 3. Center & normalize vertex coordinates directly (exact 2.0 extent at origin)
                min_v, max_v = scene_world_bbox(mesh_objs)
                center = (min_v + max_v) * 0.5
                size = max_v - min_v
                max_dim = max(size.x, size.y, size.z, 1e-6)
                scale = args.extent / max_dim

                T = Matrix.Scale(scale, 4) @ Matrix.Translation(-center)
                if args.rotate_x != 0.0 or args.rotate_z != 0.0:
                    R = Euler((math.radians(args.rotate_x), 0.0, math.radians(args.rotate_z)), 'XYZ').to_matrix().to_4x4()
                    T = R @ T
                merged.data.transform(T)
                merged.data.update()

                # 4. Weld all 65k-chunk seam vertices in normalized space (extent=2.0)
                bm = bmesh.new()
                bm.from_mesh(merged.data)
                if len(bm.verts) > 0:
                    bmesh.ops.remove_doubles(bm, verts=bm.verts, dist=5e-4)
                    bmesh.ops.recalc_face_normals(bm, faces=bm.faces)
                bm.to_mesh(merged.data)
                bm.free()
                merged.data.update()
                for p in merged.data.polygons:
                    p.use_smooth = True

                # 5. Smart decimation on the single watertight welded mesh
                if args.target_tris > 0 and tris_before > args.target_tris:
                    ratio = max(0.005, float(args.target_tris) / float(tris_before))
                    bpy.ops.object.select_all(action='DESELECT')
                    merged.select_set(True)
                    bpy.context.view_layer.objects.active = merged
                    dec = merged.modifiers.new("YawnDecimate", 'DECIMATE')
                    dec.decimate_type = 'COLLAPSE'
                    dec.ratio = ratio
                    dec.use_collapse_triangulate = True
                    bpy.ops.object.modifier_apply(modifier=dec.name)
            else:
                # Skinned / animated: normalize via temporary root pivot to keep rig intact
                min_v, max_v = scene_world_bbox(mesh_objs)
                center = (min_v + max_v) * 0.5
                size = max_v - min_v
                max_dim = max(size.x, size.y, size.z, 1e-6)
                scale = args.extent / max_dim

                roots = [o for o in bpy.data.objects if o.parent is None]
                pivot = bpy.data.objects.new("YawnNormPivot", None)
                bpy.context.scene.collection.objects.link(pivot)
                pivot.location = center
                for r in roots:
                    r.parent = pivot
                    r.matrix_parent_inverse = pivot.matrix_world.inverted()

                pivot.location = (0.0, 0.0, 0.0)
                pivot.scale = (scale, scale, scale)
                if args.rotate_x != 0.0 or args.rotate_z != 0.0:
                    pivot.rotation_euler = Euler((
                        math.radians(args.rotate_x), 0.0, math.radians(args.rotate_z)
                    ), 'XYZ')
                bpy.context.view_layer.update()

                for r in roots:
                    mw = r.matrix_world.copy()
                    r.parent = None
                    r.matrix_world = mw
                bpy.data.objects.remove(pivot, do_unlink=True)

            # Downscale oversized textures & pack all images
            if args.max_tex > 0:
                for img in list(bpy.data.images):
                    if img.size[0] <= 0 or img.size[1] <= 0:
                        continue
                    w, h = img.size[0], img.size[1]
                    if max(w, h) > args.max_tex:
                        s = args.max_tex / float(max(w, h))
                        nw = max(16, int(round(w * s)))
                        nh = max(16, int(round(h * s)))
                        try:
                            img.scale(nw, nh)
                        except Exception:
                            pass
            try:
                bpy.ops.file.pack_all()
            except Exception:
                pass

            tris_after = count_tris(mesh_objs)

            os.makedirs(os.path.dirname(out_path), exist_ok=True)
            bpy.ops.export_scene.gltf(
                filepath=out_path,
                export_format='GLB',
                export_texcoords=True,
                export_normals=True,
                export_materials='EXPORT',
                export_image_format='AUTO',
                export_yup=True,
                export_apply=not is_skinned,
                export_animations=is_skinned,
                export_skins=is_skinned,
            )

            out_size = os.path.getsize(out_path)
            tag = " [skinned]" if is_skinned else ""
            print(
                f"[OK]{tag} {os.path.basename(src_path)} -> {os.path.basename(out_path)} | "
                f"tris: {tris_before:,} -> {tris_after:,} | "
                f"size: {src_size/1024:.0f} KB -> {out_size/1024:.0f} KB"
            )
            return True
        finally:
            if tmp_dir:
                shutil.rmtree(tmp_dir, ignore_errors=True)

    # Collect input files
    files = []
    for inp in args.inputs:
        inp = os.path.expanduser(inp)
        if os.path.isfile(inp):
            files.append(inp)
        elif os.path.isdir(inp):
            for name in sorted(os.listdir(inp)):
                full = os.path.join(inp, name)
                if os.path.isfile(full) and os.path.splitext(name)[1].lower() in SUPPORTED_EXTS:
                    files.append(full)
        else:
            print(f"[WARN] Path not found: {inp}")

    if not files:
        print(f"No supported 3D files found in {args.inputs}.")
        print(f"Drop downloaded .glb/.gltf/.zip/.obj/.fbx files into {DEFAULT_IN_DIR} and re-run.")
        return

    ok_count = 0
    for f in files:
        stem = os.path.splitext(os.path.basename(f))[0]
        # Clean common Sketchfab archive suffixes
        clean_name = stem.replace("_", " ").strip()
        out_name = f"{args.prefix}{clean_name}.glb"
        out_path = os.path.join(os.path.expanduser(args.out_dir), out_name)
        try:
            if optimize_one(f, out_path):
                ok_count += 1
        except Exception as e:
            print(f"[ERROR] {os.path.basename(f)}: {e}")

    if ok_count > 0 and not args.keep_thumbs and os.path.isdir(THUMB_CACHE_DIR):
        shutil.rmtree(THUMB_CACHE_DIR, ignore_errors=True)
        os.makedirs(THUMB_CACHE_DIR, exist_ok=True)

    print(f"\nDone: {ok_count}/{len(files)} model(s) optimized into {os.path.expanduser(args.out_dir)}")


def main():
    if running_inside_blender():
        # Blender passes script args after "--"
        argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
        args = parse_args(argv)
        run_in_blender(args)
    else:
        args = parse_args(sys.argv[1:])
        blender = find_blender(args.blender)
        cmd = [blender, "--background", "--python", os.path.abspath(__file__), "--"] + sys.argv[1:]
        raise SystemExit(subprocess.call(cmd))


if __name__ == "__main__":
    main()
