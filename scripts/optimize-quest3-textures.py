#!/usr/bin/env python3
"""
Convert Arx Fatalis / Arx Libertatis VR HD texture packs into Quest 3 ASTC .ktx files.

Supports one or more input directories or .zip archives (later inputs override earlier ones),
automatically:
  - Normalizes paths to lowercase for Android's case-sensitive filesystem
  - Resolves duplicate texture stems (.png > .jpg > .jpeg > .bmp > .tga) matching TextureContainer
  - Applies Arx .bmp (0,0,0) color-keying with multi-pass RGB edge bleeding so cutouts have no dark halos
  - Strips unused all-255 alpha channels so opaque textures stay on the Vulkan Early-Z/LRZ fast path
  - Optionally caps max 3D texture resolution (--max-size) while leaving 2D UI textures untouched
  - Generates full mipmap chains and encodes them with astcenc into KTX1 (.ktx) containers:
      * Opaque textures -> GL_RGB  + ASTC 6x6 (3.56 bpp, 9x smaller than RGBA8)
      * Alpha textures  -> GL_RGBA + ASTC 4x4 (8.00 bpp, 4x smaller than RGBA8)
  - Optionally pre-bakes 256x256 ASTC .relief.ktx sidecar maps matching psNormalMap for 3D textures
  - Copies non-texture mod assets (e.g. updated .ftl models) into the output directory, keeping models and
    precomputed scenes in game/ where the engine looks for them
  - Fixes .ftl models with a moved origin vertex (the engine shifts them), with weapon hit points at the handle or with
    the attach points of the hands at the wrong vertices (disable with --no-fix-models)
"""

import argparse
import concurrent.futures
import hashlib
import io
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from pathlib import Path
from PIL import Image, ImageChops

KTX1_MAGIC = bytes([0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A])

GL_RGB = 0x1907
GL_RGBA = 0x1908

# KTX metadata key with the same value in a texture and the relief map baked from it: the engine ignores relief maps
# of another version of the texture, see VulkanTexture::loadCompressedRelief()
KTX_ALBEDO_ID_KEY = "ArxAlbedoId"

ASTC_GL_FORMATS = {
    "4x4":   (0x93B0, 4, 4),
    "5x4":   (0x93B1, 5, 4),
    "5x5":   (0x93B2, 5, 5),
    "6x5":   (0x93B3, 6, 5),
    "6x6":   (0x93B4, 6, 6),
    "8x5":   (0x93B5, 8, 5),
    "8x6":   (0x93B6, 8, 6),
    "8x8":   (0x93B7, 8, 8),
    "10x5":  (0x93B8, 10, 5),
    "10x6":  (0x93B9, 10, 6),
    "10x8":  (0x93BA, 10, 8),
    "10x10": (0x93BB, 10, 10),
    "12x10": (0x93BC, 12, 10),
    "12x12": (0x93BD, 12, 12),
}

# Extension priority matches TextureContainer::LoadFile()
TEXTURE_EXT_PRIORITY = {
    ".ktx": 6,
    ".png": 5,
    ".jpg": 4,
    ".jpeg": 3,
    ".bmp": 2,
    ".tga": 1,
}

# Paths where textures are loaded with NoColorKey / Intensity or depend on UI pixel size
NO_COLOR_KEY_PREFIXES = (
    "graph/particles/",
    "graph/interface/",
    "graph/levels/",
    "misc/",
)


# Only loaded from below game/ (see ARX_FTL_Load() and FastSceneLoad()), all other assets from below graph/ or misc/
GAME_DIR_EXTS = (".ftl", ".fts")

# Structures in src/graphics/data/FTLFormat.h
FTL_SECTIONS = struct.Struct("<6i")  # ARX_FTL_SECONDARY_HEADER
FTL_SECTIONS_OFFSET = 8 + 512  # After ARX_FTL_PRIMARY_HEADER and the checksum
FTL_3D_HEADER = struct.Struct("<7i256x")  # ARX_FTL_3D_DATA_HEADER
FTL_VERTEX_SIZE = 56  # EERIE_OLD_VERTEX
FTL_VERTEX_POS = struct.Struct("<32x3f")
FTL_FACE_SIZE = 116  # EERIE_FACE_FTL
FTL_MAP_SIZE = 256  # Texture_Container_FTL
FTL_GROUP = struct.Struct("<256s3if")  # EERIE_GROUPLIST_FTL
FTL_FACE_VERTICES = struct.Struct("<16x3H94x")
FTL_ACTION = struct.Struct("<256si8x")  # EERIE_ACTIONLIST_FTL
FTL_MAX_VERTICES = 65535  # Faces store vertex indices as u16

# Farthest an origin vertex can be from (0,0,0) to be seen as a mistake, relative to the size of the model (up to 0.16 in
# arx_enhanced)
FTL_MAX_ORIGIN_OFFSET = 0.2
# Farthest left_attach can be from the mirrored position of primary_attach (up to 2.6 for armor of the game)
FTL_MAX_HAND_DISTANCE = 5.0


def is_ui_icon(rel_stem: str) -> bool:
    """True for UI / item icon textures (including graph/obj3d/interactive/.../*[icon])."""
    return rel_stem.endswith("[icon]")


def find_astcenc(explicit_path: str | None) -> str:
    if explicit_path:
        if os.path.isfile(explicit_path) and os.access(explicit_path, os.X_OK):
            return explicit_path
        raise FileNotFoundError(f"astcenc not executable: {explicit_path}")

    repo_root = Path(__file__).resolve().parent.parent
    candidates = [
        repo_root / ".android-deps" / "astcenc" / "bin" / "astcenc-avx2",
        repo_root / ".android-deps" / "astcenc" / "bin" / "astcenc-sse4.1",
        repo_root / ".android-deps" / "astcenc" / "bin" / "astcenc-sse2",
    ]
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return str(c)
    for name in ("astcenc-avx2", "astcenc-sse4.1", "astcenc"):
        found = shutil.which(name)
        if found:
            return found
    raise FileNotFoundError("Could not find astcenc binary (pass --astcenc /path/to/astcenc)")


def normalize_game_relpath(raw_path: str) -> str | None:
    """
    Strip wrapper directories like arx_enhanced/ and normalize to the lowercase POSIX path the engine loads the file from.

    Models and precomputed scenes belong into game/graph/, also if they are in graph/ in the input: that is where
    earlier versions of this script put them, and the engine silently ignores them there.
    """
    p = raw_path.replace("\\", "/").strip("/")
    if not p:
        return None
    parts = p.split("/")
    base = parts[-1].lower()
    if base in (".ds_store", "thumbs.db") or base.startswith("._"):
        return None
    if base.endswith(".glb"):
        return None

    lower_parts = [seg.lower() for seg in parts]
    if any(seg in ("", ".", "..") for seg in lower_parts):
        return None
    # Find root game folder (graph/ or misc/)
    for idx, seg in enumerate(lower_parts):
        if seg in ("graph", "misc"):
            rel = "/".join(lower_parts[idx:])
            if seg == "graph" and rel.endswith(GAME_DIR_EXTS):
                return f"game/{rel}"
            return rel
    return None


def collect_inputs(inputs: list[str]) -> tuple[dict[str, tuple[str, str, str]], dict[str, tuple[str, str]]]:
    """
    Collect textures and non-texture game files across all inputs (later inputs override earlier ones).
    Returns:
      textures: stem_relpath -> (source_kind_and_path, inner_name_or_empty, ext)
      other_files: relpath -> (source_kind_and_path, inner_name_or_empty)
    """
    textures: dict[str, tuple[str, str, str, int]] = {}
    other_files: dict[str, tuple[str, str]] = {}
    relief_inputs: dict[str, int] = {}
    game_dir_inputs: dict[str, tuple[int, bool]] = {}

    def add_other_file(rel: str, raw_path: str, source: tuple[str, str], input_idx: int) -> None:
        if rel.startswith("game/"):
            # The engine ignores models that are not below game/, do not replace one it loads with one of these
            in_place = f"/{raw_path}".replace("\\", "/").lower().endswith(f"/{rel}")
            prev_idx, prev_in_place = game_dir_inputs.get(rel, (-1, False))
            if prev_idx == input_idx and prev_in_place != in_place:
                print(f"  Warning: ignored {rel.removeprefix('game/')}, {inputs[input_idx]} also has {rel}")
                if prev_in_place:
                    return
            game_dir_inputs[rel] = (input_idx, in_place)
        other_files[rel] = source

    for input_idx, inp in enumerate(inputs):
        p = Path(inp)
        if p.is_file() and p.suffix.lower() == ".zip":
            with zipfile.ZipFile(p, "r") as zf:
                for info in zf.infolist():
                    if info.is_dir():
                        continue
                    rel = normalize_game_relpath(info.filename)
                    if not rel:
                        continue
                    if rel.endswith(".relief.ktx"):
                        other_files[rel] = (f"zip:{p}", info.filename)
                        relief_inputs[rel] = input_idx
                        continue
                    ext = os.path.splitext(rel)[1]
                    if ext in TEXTURE_EXT_PRIORITY:
                        stem = os.path.splitext(rel)[0]
                        prio = TEXTURE_EXT_PRIORITY[ext]
                        prev = textures.get(stem)
                        # Later input overrides earlier; within same input, higher extension priority wins
                        if prev is None or input_idx > prev[3] or (input_idx == prev[3] and prio > TEXTURE_EXT_PRIORITY[prev[2]]):
                            textures[stem] = (f"zip:{p}", info.filename, ext, input_idx)
                    else:
                        add_other_file(rel, info.filename, (f"zip:{p}", info.filename), input_idx)
        elif p.is_dir():
            for root, _, files in os.walk(p):
                for fn in files:
                    full = Path(root) / fn
                    rel_raw = str(full.relative_to(p))
                    rel = normalize_game_relpath(rel_raw)
                    if not rel:
                        continue
                    if rel.endswith(".relief.ktx"):
                        other_files[rel] = (f"file:{full}", "")
                        relief_inputs[rel] = input_idx
                        continue
                    ext = os.path.splitext(rel)[1]
                    if ext in TEXTURE_EXT_PRIORITY:
                        stem = os.path.splitext(rel)[0]
                        prio = TEXTURE_EXT_PRIORITY[ext]
                        prev = textures.get(stem)
                        if prev is None or input_idx > prev[3] or (input_idx == prev[3] and prio > TEXTURE_EXT_PRIORITY[prev[2]]):
                            textures[stem] = (f"file:{full}", "", ext, input_idx)
                    else:
                        add_other_file(rel, rel_raw, (f"file:{full}", ""), input_idx)
        else:
            raise FileNotFoundError(f"Input not found (expected directory or .zip): {inp}")

    # A relief map from an earlier input does not match a texture overridden by a later one
    for rel, relief_idx in relief_inputs.items():
        albedo = textures.get(rel[:-len(".relief.ktx")])
        if albedo is not None and albedo[3] > relief_idx:
            del other_files[rel]

    clean_textures = {k: (v[0], v[1], v[2]) for k, v in textures.items()}
    return clean_textures, other_files


class SourceReader:
    """Thread-safe reader that caches open ZipFile handles per worker thread."""

    def __init__(self) -> None:
        self._local = threading.local()
        self._lock = threading.Lock()
        self._all_zips: list[zipfile.ZipFile] = []

    def read_bytes(self, src: str, inner: str) -> bytes:
        if src.startswith("file:"):
            return Path(src[5:]).read_bytes()
        if src.startswith("zip:"):
            zip_path = src[4:]
            cache: dict[str, zipfile.ZipFile] = getattr(self._local, "zips", None)
            if cache is None:
                cache = {}
                self._local.zips = cache
            zf = cache.get(zip_path)
            if zf is None:
                zf = zipfile.ZipFile(zip_path, "r")
                cache[zip_path] = zf
                with self._lock:
                    self._all_zips.append(zf)
            return zf.read(inner)
        raise ValueError(f"Unknown source: {src}")

    def close(self) -> None:
        with self._lock:
            for zf in self._all_zips:
                zf.close()
            self._all_zips.clear()

    def __enter__(self) -> "SourceReader":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()


def ftl_name(raw: bytes) -> str:
    return raw.split(b"\0", 1)[0].decode("latin-1").lower()


class FtlModel:
    """The parts of an uncompressed .ftl file that are needed to check it, see ARX_FTL_Load()"""

    def __init__(self, data: bytes) -> None:
        self.start = FTL_SECTIONS.unpack_from(data, FTL_SECTIONS_OFFSET)[0]
        header = FTL_3D_HEADER.unpack_from(data, self.start)
        vertex_count, face_count, map_count, group_count, action_count, _, self.origin = header

        offset = self.start + FTL_3D_HEADER.size
        self.vertices = [FTL_VERTEX_POS.unpack_from(data, offset + i * FTL_VERTEX_SIZE) for i in range(vertex_count)]
        offset += vertex_count * FTL_VERTEX_SIZE

        # Vertices used by faces, the others are only reference points
        self.mesh = {index for i in range(face_count)
                     for index in FTL_FACE_VERTICES.unpack_from(data, offset + i * FTL_FACE_SIZE)}
        offset += face_count * FTL_FACE_SIZE + map_count * FTL_MAP_SIZE

        group_headers = [FTL_GROUP.unpack_from(data, offset + i * FTL_GROUP.size) for i in range(group_count)]
        offset += group_count * FTL_GROUP.size
        self.pivots = {origin for _, origin, _, _, _ in group_headers}
        self.groups: dict[str, set[int]] = {}
        for name, _, count, _, _ in group_headers:
            self.groups.setdefault(ftl_name(name), set()).update(struct.unpack_from(f"<{count}i", data, offset))
            offset += count * 4

        self.actions_offset = offset
        actions = [FTL_ACTION.unpack_from(data, offset + i * FTL_ACTION.size) for i in range(action_count)]
        self.actions = [(ftl_name(name), index) for name, index in actions]

        # The engine does not load such files either
        indices = {self.origin, *self.mesh, *self.pivots, *(index for _, index in self.actions)}
        indices = indices.union(*self.groups.values())
        if min(indices) < 0 or max(indices) >= vertex_count:
            raise ValueError("invalid vertex index")

    def find_action(self, name: str) -> int | None:
        """Vertex of the first action point with that name, like getNamedVertex()"""
        return next((index for action, index in self.actions if action == name), None)


def add_ftl_vertex(data: bytes, position: tuple[float, float, float], neighbor: int) -> tuple[bytes, int]:
    """Add a vertex that is not used by any face, and moves with the same bones as the vertex neighbor

    Returns the new file and the index of the vertex.
    """
    sections = FTL_SECTIONS.unpack_from(data, FTL_SECTIONS_OFFSET)
    start = sections[0]
    vertex_count, face_count, map_count, group_count, *other = FTL_3D_HEADER.unpack_from(data, start)
    if vertex_count >= FTL_MAX_VERTICES:
        raise ValueError("too many vertices")
    vertices_end = start + FTL_3D_HEADER.size + vertex_count * FTL_VERTEX_SIZE
    groups = vertices_end + face_count * FTL_FACE_SIZE + map_count * FTL_MAP_SIZE
    indices = groups + group_count * FTL_GROUP.size

    group_headers = b""
    group_indices = b""
    for i in range(group_count):
        name, group_origin, count, unused, size = FTL_GROUP.unpack_from(data, groups + i * FTL_GROUP.size)
        members = struct.unpack_from(f"<{count}i", data, indices)
        indices += count * 4
        if neighbor in members:
            members += (vertex_count,)
        group_headers += FTL_GROUP.pack(name, group_origin, len(members), unused, size)
        group_indices += struct.pack(f"<{len(members)}i", *members)

    result = bytearray(data[:vertices_end])
    result += bytes(FTL_VERTEX_SIZE)
    FTL_VERTEX_POS.pack_into(result, vertices_end, *position)
    result += data[vertices_end:groups]
    result += group_headers + group_indices
    result += data[indices:]
    FTL_3D_HEADER.pack_into(result, start, vertex_count + 1, face_count, map_count, group_count, *other)
    added = len(result) - len(data)
    FTL_SECTIONS.pack_into(result, FTL_SECTIONS_OFFSET,
                           *(offset + added if offset > start else offset for offset in sections))
    return bytes(result), vertex_count


def set_ftl_actions(data: bytes, vertices: dict[int, int]) -> bytes:
    """Change the vertices of action points: index of the action point -> index of the vertex"""
    offset = FtlModel(data).actions_offset
    result = bytearray(data)
    for action, vertex in vertices.items():
        struct.pack_into("<i", result, offset + action * FTL_ACTION.size + 256, vertex)
    return bytes(result)


def fix_ftl_origin(data: bytes) -> tuple[bytes, str | None]:
    """Give a model whose origin vertex is somewhere else an origin vertex at (0,0,0)

    All models of the game have their origin vertex at (0,0,0). For others the engine moves the whole model until it is
    there (see EERIE_OBJECT_CenterObjectCoordinates()): items lying in the world are then drawn beside their position or
    sink into the ground. This happens when a mesh is edited without paying attention to the origin vertex.

    If the origin vertex is far away for the size of the model, the whole model was probably moved together with it, and
    the engine is right to move it back.
    """
    model = FtlModel(data)
    position = model.vertices[model.origin]
    if position == (0.0, 0.0, 0.0) or not model.mesh:
        return data, None
    where = "({:.1f}, {:.1f}, {:.1f})".format(*position)
    axes = list(zip(*(model.vertices[index] for index in model.mesh)))
    size = math.dist([min(axis) for axis in axes], [max(axis) for axis in axes])
    if math.hypot(*position) > size * FTL_MAX_ORIGIN_OFFSET:
        return data, f"Warning: origin vertex at {where} not changed, the engine moves the model by that"

    if model.origin in model.mesh | model.pivots | {index for _, index in model.actions}:
        data, vertex = add_ftl_vertex(data, (0.0, 0.0, 0.0), model.origin)
        result = bytearray(data)
        struct.pack_into("<i", result, model.start + 6 * 4, vertex)
    else:
        # Nothing else needs it. If it stayed there the engine would count it as a part of the model for its physics box
        result = bytearray(data)
        offset = model.start + FTL_3D_HEADER.size + model.origin * FTL_VERTEX_SIZE
        FTL_VERTEX_POS.pack_into(result, offset, 0.0, 0.0, 0.0)
    return bytes(result), f"moved the origin from {where} to (0, 0, 0)"


def fix_ftl_hit_points(data: bytes) -> tuple[bytes, str | None]:
    """Move the hit points of a weapon to its head if they are all behind the grip

    The game looks for something to hit around the hit_* points of a weapon (see ARX_EQUIPMENT_Strike_Check()). They are
    between the grip (primary_attach) and the tip for all weapons of the game. Edited models can have them at the end of
    the handle, so that the weapon only hits what is close to the hand.
    """
    model = FtlModel(data)
    grip = model.find_action("primary_attach")
    points = {i: index for i, (name, index) in enumerate(model.actions) if name.startswith("hit_")}
    if grip is None or not points or not model.mesh:
        return data, None

    grip_position = model.vertices[grip]
    mesh = [model.vertices[index] for index in sorted(model.mesh)]
    tip = max(mesh, key=lambda position: math.dist(position, grip_position))
    axis = [a - b for a, b in zip(tip, grip_position)]
    length_squared = sum(c * c for c in axis)
    if length_squared == 0:
        return data, None

    def along(position: tuple[float, float, float]) -> float:
        """0 at the grip, 1 at the tip"""
        return sum((a - b) * c for a, b, c in zip(position, grip_position, axis)) / length_squared

    def width(position: tuple[float, float, float]) -> float:
        """Distance from the line through the grip and the tip"""
        t = along(position)
        return math.dist(position, [b + t * c for b, c in zip(grip_position, axis)])

    if any(along(model.vertices[index]) >= 0 for index in points.values()):
        return data, None
    if along(max(mesh, key=width)) < 0:
        # The head or the guard is behind the grip too: what looks like the tip is the end of a long handle
        return data, None

    head = [position for position in mesh if along(position) > 0.5]
    center = tuple((min(values) + max(values)) / 2 for values in zip(*head))
    data, vertex = add_ftl_vertex(data, center, grip)
    return set_ftl_actions(data, dict.fromkeys(points, vertex)), "moved the hit points from the handle to the head"


def fix_ftl_attach_points(data: bytes) -> tuple[bytes, str | None]:
    """Move left_attach and view_attach of a character back to the left hand and the eyes

    If vertices are removed from a mesh without updating its action points, these end up at the vertices after the ones
    they belong to: left_attach at the eyes and view_attach at the right hand. The engine then attaches weapons and
    spells of the left hand to the head.

    The right vertices are still there, not used by anything. Models with only one of the points somewhere else are not
    changed, the game has some (such as the priests, with left_attach at the wrist).
    """
    model = FtlModel(data)
    left, right, view = (model.find_action(name) for name in ("left_attach", "primary_attach", "view_attach"))
    left_hand, head = model.groups.get("left_hand", set()), model.groups.get("head", set())
    if left is None or right is None or view is None or not left_hand or not head:
        return data, None
    if left in left_hand or view in head:
        return data, None

    others = {index for name, index in model.actions if name not in ("left_attach", "view_attach")}
    used = model.mesh | model.pivots | {model.origin} | others
    x, y, z = model.vertices[right]
    hands = [index for index in left_hand - used if math.dist(model.vertices[index], (-x, y, z)) < FTL_MAX_HAND_DISTANCE]
    eyes = list(head - used)
    if len(hands) != 1 or len(eyes) != 1:
        return data, "Warning: left_attach and view_attach are at the wrong vertices, could not find the right ones"

    targets = {"left_attach": hands[0], "view_attach": eyes[0]}
    data = set_ftl_actions(data, {i: targets[name] for i, (name, _) in enumerate(model.actions) if name in targets})
    return data, "moved left_attach and view_attach back to the left hand and the eyes"


def fix_ftl(data: bytes) -> tuple[bytes, list[str]]:
    """Fix mistakes in edited models, returns the new file and what was changed or could not be fixed"""
    notes = []
    if data[:3] == b"FTL":  # Not compressed like the files of the original game
        for fix in (fix_ftl_origin, fix_ftl_hit_points, fix_ftl_attach_points):
            data, note = fix(data)
            if note:
                notes.append(note)
    return data, notes


def bleed_rgb_into_transparent(rgb: Image.Image, alpha: Image.Image, passes: int = 3) -> Image.Image:
    """Dilate RGB from opaque texels into alpha==0 texels so bilinear/mip filtering never produces black fringes."""
    mask = alpha.point(lambda v: 255 if v > 0 else 0)
    if mask.getextrema() == (255, 255) or mask.getextrema() == (0, 0):
        return rgb

    w, h = rgb.size
    cur_rgb = rgb
    cur_mask = mask
    offsets = ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (-1, -1), (1, -1), (-1, 1))

    for _ in range(passes):
        if cur_mask.getextrema() == (255, 255):
            break
        for dx, dy in offsets:
            shifted_mask = Image.new("L", (w, h), 0)
            shifted_mask.paste(cur_mask, (dx, dy))
            need = ImageChops.subtract(shifted_mask, cur_mask)
            if need.getextrema()[1] == 0:
                continue
            shifted_rgb = Image.new("RGB", (w, h), (0, 0, 0))
            shifted_rgb.paste(cur_rgb, (dx, dy))
            cur_rgb = Image.composite(shifted_rgb, cur_rgb, need)
            cur_mask = ImageChops.lighter(cur_mask, shifted_mask)
    return cur_rgb


def prepare_image(raw_bytes: bytes, rel_stem: str, ext: str, max_size: int, opaque_threshold: float) -> tuple[Image.Image, bool, tuple[int, int]]:
    """Decode image, apply BMP color-keying if needed, optionally cap resolution, return (Image, has_alpha, orig_size)."""
    im = Image.open(io.BytesIO(raw_bytes))
    im.load()
    orig_size = im.size

    allow_colorkey = ext == ".bmp" and not rel_stem.startswith(NO_COLOR_KEY_PREFIXES)
    has_alpha = False

    if im.mode in ("RGBA", "LA", "PA"):
        rgba = im.convert("RGBA")
        a_min, _ = rgba.getchannel("A").getextrema()
        if a_min < 255:
            has_alpha = True
            im = rgba
        else:
            im = rgba.convert("RGB")
    elif im.mode == "P" and "transparency" in im.info:
        rgba = im.convert("RGBA")
        a_min, _ = rgba.getchannel("A").getextrema()
        if a_min < 255:
            has_alpha = True
            im = rgba
        else:
            im = rgba.convert("RGB")
    else:
        rgb = im.convert("RGB")
        if allow_colorkey:
            r, g, b = rgb.split()
            mx = ImageChops.lighter(ImageChops.lighter(r, g), b)
            black_count = mx.histogram()[0]
            total_pixels = rgb.width * rgb.height
            if black_count > 0 and (black_count / total_pixels) > opaque_threshold:
                has_alpha = True
                alpha = mx.point(lambda v: 0 if v == 0 else 255)
                im = Image.merge("RGBA", (*rgb.split(), alpha))
            else:
                im = rgb
        else:
            im = rgb

    if has_alpha:
        rgb = bleed_rgb_into_transparent(im.convert("RGB"), im.getchannel("A"), passes=3)
        im = Image.merge("RGBA", (*rgb.split(), im.getchannel("A")))

    # Optional resolution cap (only on 3D textures; never resize 2D UI or item [icon] textures)
    is_3d_tex = rel_stem.startswith("graph/obj3d/") and not is_ui_icon(rel_stem)
    if max_size > 0 and is_3d_tex and max(im.width, im.height) > max_size:
        scale = max_size / float(max(im.width, im.height))
        new_w = max(1, int(round(im.width * scale)))
        new_h = max(1, int(round(im.height * scale)))
        if has_alpha:
            rgb_s = im.convert("RGB").resize((new_w, new_h), Image.Resampling.LANCZOS)
            a_s = im.getchannel("A").resize((new_w, new_h), Image.Resampling.BOX)
            rgb_s = bleed_rgb_into_transparent(rgb_s, a_s, passes=2)
            im = Image.merge("RGBA", (*rgb_s.split(), a_s))
        else:
            im = im.resize((new_w, new_h), Image.Resampling.LANCZOS)

    return im, has_alpha, orig_size


def generate_mipmaps(base: Image.Image, has_alpha: bool) -> list[Image.Image]:
    """Generate full mipmap chain down to 1x1."""
    mips = [base]
    cur = base
    while cur.width > 1 or cur.height > 1:
        nw = max(cur.width // 2, 1)
        nh = max(cur.height // 2, 1)
        if has_alpha:
            rgb = cur.convert("RGB").resize((nw, nh), Image.Resampling.BOX)
            a = cur.getchannel("A").resize((nw, nh), Image.Resampling.BOX)
            rgb = bleed_rgb_into_transparent(rgb, a, passes=1)
            cur = Image.merge("RGBA", (*rgb.split(), a))
        else:
            cur = cur.resize((nw, nh), Image.Resampling.BOX)
        mips.append(cur)
    return mips


def write_ktx1(path: Path, width: int, height: int, gl_internal_fmt: int, gl_base_fmt: int, mip_blobs: list[bytes],
               albedo_id: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    entry = KTX_ALBEDO_ID_KEY.encode("ascii") + b"\x00" + albedo_id.encode("ascii") + b"\x00"
    key_values = struct.pack("<I", len(entry)) + entry + b"\x00" * ((4 - (len(entry) & 3)) & 3)
    header = KTX1_MAGIC + struct.pack(
        "<13I",
        0x04030201,       # endianness
        0,                # glType (compressed)
        1,                # glTypeSize
        0,                # glFormat (compressed)
        gl_internal_fmt,  # glInternalFormat
        gl_base_fmt,      # glBaseInternalFormat (GL_RGB or GL_RGBA)
        width,            # pixelWidth
        height,           # pixelHeight
        0,                # pixelDepth
        0,                # numberOfArrayElements
        1,                # numberOfFaces
        len(mip_blobs),   # numberOfMipmapLevels
        len(key_values),  # bytesOfKeyValueData
    )
    with open(path, "wb") as f:
        f.write(header)
        f.write(key_values)
        for blob in mip_blobs:
            f.write(struct.pack("<I", len(blob)))
            f.write(blob)
            pad = (4 - (len(blob) & 3)) & 3
            if pad:
                f.write(b"\x00" * pad)


def image_luma_grid(im: Image.Image) -> list[float]:
    """Return flat row-major float luma in [0, 1] matching dot(rgb, (0.2126, 0.7152, 0.0722))."""
    rgb = im.convert("RGB") if im.mode != "RGB" else im
    raw = rgb.tobytes()
    r_k = 0.2126 / 255.0
    g_k = 0.7152 / 255.0
    b_k = 0.0722 / 255.0
    return [
        raw[i] * r_k + raw[i + 1] * g_k + raw[i + 2] * b_k
        for i in range(0, len(raw), 3)
    ]


def generate_relief_map(albedo_mips: list[Image.Image], max_relief_size: int) -> Image.Image:
    """
    Generate a relief map matching psNormalMap in src/graphics/d3d11/D3D11Shaders.h:
      - R, G: Sobel brightness slope (du, dv) * 0.125 + 0.5 with outermost border flattened to 0.5
      - B:    coarse height from a ~64 px mip level relative to the 1x1 average brightness
    """
    mip_shift = 0
    rw, rh = albedo_mips[0].size
    if max_relief_size > 0:
        while (rw > max_relief_size or rh > max_relief_size) and mip_shift + 1 < len(albedo_mips):
            mip_shift += 1
            rw, rh = albedo_mips[mip_shift].size

    src_mips = albedo_mips[mip_shift:]
    src_levels = len(src_mips)
    h0 = image_luma_grid(src_mips[0])

    coarse_level = max(0, min(int(math.log2(max(rw, rh))) - 6, src_levels - 1))
    cw, ch = src_mips[coarse_level].size
    hc = h0 if coarse_level == 0 else image_luma_grid(src_mips[coarse_level])
    avg_luma = image_luma_grid(src_mips[-1])[0]

    x0_arr = [0] * rw
    x1_arr = [0] * rw
    fx_arr = [0.0] * rw
    cw_last = cw - 1
    inv_rw = cw / float(rw)
    for x in range(rw):
        px = (x + 0.5) * inv_rw - 0.5
        bx = int(math.floor(px))
        fx_arr[x] = px - bx
        x0_arr[x] = 0 if bx < 0 else (cw_last if bx > cw_last else bx)
        bx1 = bx + 1
        x1_arr[x] = 0 if bx1 < 0 else (cw_last if bx1 > cw_last else bx1)

    out = bytearray(rw * rh * 3)
    ch_last = ch - 1
    inv_rh = ch / float(rh)
    last_x = rw - 1
    last_y = rh - 1

    for y in range(rh):
        py = (y + 0.5) * inv_rh - 0.5
        by = int(math.floor(py))
        fy = py - by
        y0_c = (0 if by < 0 else (ch_last if by > ch_last else by)) * cw
        by1 = by + 1
        y1_c = (0 if by1 < 0 else (ch_last if by1 > ch_last else by1)) * cw

        row_above = (y - 1 if y > 0 else 0) * rw
        row_cur = y * rw
        row_below = (y + 1 if y < last_y else last_y) * rw
        border_y = (y == 0 or y == last_y)
        out_idx = row_cur * 3

        for x in range(rw):
            if border_y or x == 0 or x == last_x:
                r_byte = 128
                g_byte = 128
            else:
                xm = x - 1
                xp = x + 1
                du = (h0[row_above + xp] + 2.0 * h0[row_cur + xp] + h0[row_below + xp]) \
                     - (h0[row_above + xm] + 2.0 * h0[row_cur + xm] + h0[row_below + xm])
                dv = (h0[row_below + xm] + 2.0 * h0[row_below + x] + h0[row_below + xp]) \
                     - (h0[row_above + xm] + 2.0 * h0[row_above + x] + h0[row_above + xp])
                rv = du * 0.125 + 0.5
                gv = dv * 0.125 + 0.5
                r_byte = 0 if rv <= 0.0 else (255 if rv >= 1.0 else int(rv * 255.0 + 0.5))
                g_byte = 0 if gv <= 0.0 else (255 if gv >= 1.0 else int(gv * 255.0 + 0.5))

            cx0 = x0_arr[x]
            cx1 = x1_arr[x]
            fx = fx_arr[x]
            c00 = hc[y0_c + cx0]
            c01 = hc[y0_c + cx1]
            c10 = hc[y1_c + cx0]
            c11 = hc[y1_c + cx1]
            top = c00 + (c01 - c00) * fx
            bot = c10 + (c11 - c10) * fx
            coarse = top + (bot - top) * fy
            bv = 0.5 + (coarse - avg_luma) * 2.0
            b_byte = 0 if bv <= 0.0 else (255 if bv >= 1.0 else int(bv * 255.0 + 0.5))

            out[out_idx] = r_byte
            out[out_idx + 1] = g_byte
            out[out_idx + 2] = b_byte
            out_idx += 3

    return Image.frombytes("RGB", (rw, rh), bytes(out))


def encode_astc_mips(
    mips: list[Image.Image],
    has_alpha: bool,
    block_str: str,
    astcenc_bin: str,
    quality: str,
    label: str,
    td: str,
    prefix: str,
) -> tuple[int, list[bytes]]:
    gl_internal_fmt, bw, bh = ASTC_GL_FORMATS[block_str]
    mip_blobs: list[bytes] = []
    for level, mip in enumerate(mips):
        png_path = os.path.join(td, f"{prefix}{level}.png")
        astc_path = os.path.join(td, f"{prefix}{level}.astc")
        mip.save(png_path, format="PNG", compress_level=1)
        cmd = [astcenc_bin, "-cl", png_path, astc_path, block_str, f"-{quality}", "-j", "1", "-silent"]
        if has_alpha:
            cmd.extend(["-a", "1"])
        subprocess.run(cmd, check=True)
        astc_raw = Path(astc_path).read_bytes()
        # .astc header is 16 bytes
        blocks = astc_raw[16:]
        expected = ((mip.width + bw - 1) // bw) * ((mip.height + bh - 1) // bh) * 16
        if len(blocks) != expected:
            raise RuntimeError(f"ASTC size mismatch for {label} mip {level}: {len(blocks)} != {expected}")
        mip_blobs.append(blocks)
    return gl_internal_fmt, mip_blobs


def convert_one(
    rel_stem: str,
    src: str,
    inner: str,
    ext: str,
    reader: SourceReader,
    out_dir: Path,
    astcenc_bin: str,
    opaque_block: str,
    alpha_block: str,
    quality: str,
    max_size: int,
    opaque_threshold: float,
    relief_maps: bool,
    relief_size: int,
    relief_block: str,
    tmp_root: str,
) -> tuple[str, int, int, int, int, bool, int, int, int]:
    raw_bytes = reader.read_bytes(src, inner)
    im, has_alpha, (orig_w, orig_h) = prepare_image(raw_bytes, rel_stem, ext, max_size, opaque_threshold)
    w, h = im.size

    block_str = alpha_block if has_alpha else opaque_block
    gl_base_fmt = GL_RGBA if has_alpha else GL_RGB

    mips = generate_mipmaps(im, has_alpha)
    relief_disk = 0
    relief_raw_vram = 0
    relief_astc_vram = 0

    with tempfile.TemporaryDirectory(dir=tmp_root) as td:
        gl_internal_fmt, mip_blobs = encode_astc_mips(
            mips, has_alpha, block_str, astcenc_bin, quality, rel_stem, td, "m"
        )
        h_albedo = hashlib.sha256(struct.pack("<4I", w, h, gl_internal_fmt, gl_base_fmt))
        for blob in mip_blobs:
            h_albedo.update(blob)
        albedo_id = h_albedo.hexdigest()[:16]
        out_path = out_dir / f"{rel_stem}.ktx"
        write_ktx1(out_path, w, h, gl_internal_fmt, gl_base_fmt, mip_blobs, albedo_id)
        relief_path = out_dir / f"{rel_stem}.relief.ktx"

        is_3d_tex = rel_stem.startswith("graph/obj3d/") and not is_ui_icon(rel_stem)
        if relief_maps and is_3d_tex and len(mips) > 1:
            relief_im = generate_relief_map(mips, relief_size)
            rw, rh = relief_im.size
            relief_mips = generate_mipmaps(relief_im, has_alpha=False)
            relief_fmt, relief_blobs = encode_astc_mips(
                relief_mips, False, relief_block, astcenc_bin, quality, f"{rel_stem}.relief", td, "r"
            )
            write_ktx1(relief_path, rw, rh, relief_fmt, GL_RGB, relief_blobs, albedo_id)
            relief_disk = relief_path.stat().st_size
            relief_raw_vram = int(rw * rh * 4 * 4 / 3)
            relief_astc_vram = sum(len(b) for b in relief_blobs)
        else:
            # Not the one of an earlier run into the same output directory
            relief_path.unlink(missing_ok=True)

    raw_vram = int(orig_w * orig_h * 4 * 4 / 3)
    astc_vram = sum(len(b) for b in mip_blobs)
    return (
        rel_stem, len(raw_bytes), out_path.stat().st_size, raw_vram, astc_vram, has_alpha,
        relief_disk, relief_raw_vram, relief_astc_vram,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Optimize Arx Libertatis VR HD textures into Quest 3 ASTC .ktx files")
    parser.add_argument("inputs", nargs="+", help="Input directories or .zip archives (later overrides earlier)")
    parser.add_argument("-o", "--output", required=True, help="Output directory (will contain graph/ etc.)")
    parser.add_argument("--astcenc", default=None, help="Path to astcenc binary")
    parser.add_argument("--opaque-block", default="6x6", choices=sorted(ASTC_GL_FORMATS.keys()),
                        help="ASTC block size for opaque textures (default: 6x6 = 3.56 bpp)")
    parser.add_argument("--alpha-block", default="4x4", choices=sorted(ASTC_GL_FORMATS.keys()),
                        help="ASTC block size for alpha/cutout textures (default: 4x4 = 8 bpp)")
    parser.add_argument("--quality", default="medium", choices=("fastest", "fast", "medium", "thorough"),
                        help="astcenc quality preset (default: medium)")
    parser.add_argument("--max-size", type=int, default=1024,
                        help="Max dimension for 3D textures; 0 keeps original size (default: 1024)")
    parser.add_argument("--opaque-threshold", type=float, default=0.0,
                        help="Treat .bmp files with <= this fraction of (0,0,0) pixels as opaque (default: 0.0 = exact Arx behavior)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="Parallel worker threads")
    parser.add_argument("--only-3d", action="store_true",
                        help="Only convert graph/obj3d/ textures to .ktx; copy other textures raw")
    parser.add_argument("--relief-maps", action=argparse.BooleanOptionalAction, default=True,
                        help="Pre-bake ASTC .relief.ktx sidecar maps for 3D textures (default: enabled)")
    parser.add_argument("--relief-size", type=int, default=256,
                        help="Max dimension for pre-baked relief maps (default: 256)")
    parser.add_argument("--relief-block", default="5x5", choices=sorted(ASTC_GL_FORMATS.keys()),
                        help="ASTC block size for relief maps (default: 5x5 = 5.12 bpp)")
    parser.add_argument("--fix-models", action=argparse.BooleanOptionalAction, default=True,
                        help="Fix the origin, hit points and attach points of .ftl models (default: enabled)")
    args = parser.parse_args()

    astcenc_bin = find_astcenc(args.astcenc)
    out_dir = Path(args.output)
    out_dir.mkdir(parents=True, exist_ok=True)

    t0 = time.monotonic()
    textures, other_files = collect_inputs(args.inputs)
    if not args.relief_maps:
        other_files = {rel: val for rel, val in other_files.items() if not rel.endswith(".relief.ktx")}
    print(f"Found {len(textures)} unique textures and {len(other_files)} non-texture assets across {len(args.inputs)} input(s)")
    relief_desc = f"{args.relief_size}px/{args.relief_block}" if args.relief_maps else "off"
    print(f"Using {astcenc_bin} | opaque={args.opaque_block} alpha={args.alpha_block} relief={relief_desc} quality={args.quality} max_size={args.max_size} jobs={args.jobs}")

    with SourceReader() as reader:
        to_convert = []
        copied_raw = 0
        copied_ktx = 0
        for rel_stem, (src, inner, ext) in sorted(textures.items()):
            if ext == ".ktx":
                dest = out_dir / f"{rel_stem}.ktx"
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(reader.read_bytes(src, inner))
                if f"{rel_stem}.relief.ktx" not in other_files:
                    # Not the one of an earlier run into the same output directory
                    (out_dir / f"{rel_stem}.relief.ktx").unlink(missing_ok=True)
                copied_ktx += 1
            elif args.only_3d and not rel_stem.startswith("graph/obj3d/"):
                dest = out_dir / f"{rel_stem}{ext}"
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(reader.read_bytes(src, inner))
                copied_raw += 1
            elif rel_stem.startswith("graph/particles/") or rel_stem.startswith("graph/interface/") or is_ui_icon(rel_stem):
                # Keep UI/item icons (CreateHalo / pixel-size dependent) and Intensity particles raw
                dest = out_dir / f"{rel_stem}{ext}"
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(reader.read_bytes(src, inner))
                copied_raw += 1
            else:
                # The relief map is baked again with the texture
                other_files.pop(f"{rel_stem}.relief.ktx", None)
                to_convert.append((rel_stem, src, inner, ext))

        # Copy non-texture assets (e.g. .ftl models and pre-existing .relief.ktx sidecars)
        fixed_models = 0
        for rel, (src, inner) in sorted(other_files.items()):
            dest = out_dir / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            data = reader.read_bytes(src, inner)
            if args.fix_models and rel.endswith(".ftl"):
                try:
                    fixed, notes = fix_ftl(data)
                except (struct.error, ValueError) as e:
                    fixed, notes = data, [f"Warning: could not read the model, copied as it is ({e})"]
                for note in notes:
                    print(f"  {rel}: {note}")
                if fixed != data:
                    data = fixed
                    fixed_models += 1
            dest.write_bytes(data)

        total_src_disk = 0
        total_out_disk = 0
        total_raw_vram = 0
        total_astc_vram = 0
        total_relief_disk = 0
        total_relief_raw_vram = 0
        total_relief_astc_vram = 0
        relief_count = 0
        alpha_count = 0
        opaque_count = 0
        done = 0

        with tempfile.TemporaryDirectory(prefix="arx-astc-") as tmp_root:
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
                futures = [
                    pool.submit(
                        convert_one,
                        rel_stem, src, inner, ext,
                        reader, out_dir, astcenc_bin,
                        args.opaque_block, args.alpha_block, args.quality,
                        args.max_size, args.opaque_threshold,
                        args.relief_maps, args.relief_size, args.relief_block, tmp_root,
                    )
                    for (rel_stem, src, inner, ext) in to_convert
                ]
                for fut in concurrent.futures.as_completed(futures):
                    (_, src_sz, out_sz, raw_vram, astc_vram, has_alpha,
                     rel_disk, rel_raw_vram, rel_astc_vram) = fut.result()
                    total_src_disk += src_sz
                    total_out_disk += out_sz
                    total_raw_vram += raw_vram
                    total_astc_vram += astc_vram
                    if rel_disk > 0:
                        relief_count += 1
                        total_relief_disk += rel_disk
                        total_relief_raw_vram += rel_raw_vram
                        total_relief_astc_vram += rel_astc_vram
                    if has_alpha:
                        alpha_count += 1
                    else:
                        opaque_count += 1
                    done += 1
                    if done % 100 == 0 or done == len(to_convert):
                        print(f"  Converted {done}/{len(to_convert)} ({time.monotonic() - t0:.1f}s)...", flush=True)

    elapsed = time.monotonic() - t0
    print(f"\nDone in {elapsed:.1f}s!")
    print(f"  Converted to ASTC .ktx : {done} (opaque {args.opaque_block}: {opaque_count}, alpha {args.alpha_block}: {alpha_count})")
    if relief_count:
        print(f"  Baked ASTC relief maps : {relief_count} ({args.relief_size}px max, {args.relief_block})")
    if copied_ktx:
        print(f"  Copied existing .ktx   : {copied_ktx}")
    if copied_raw:
        print(f"  Copied raw (UI/FX)     : {copied_raw}")
    print(f"  Copied non-textures    : {len(other_files)}")
    if fixed_models:
        print(f"  Fixed models           : {fixed_models}")
    print(f"  Disk size (textures)   : {total_src_disk / 1e6:.1f} MB -> {total_out_disk / 1e6:.1f} MB ({total_src_disk / max(total_out_disk, 1):.1f}x)")
    print(f"  GPU VRAM (with mips)   : {total_raw_vram / 1e6:.1f} MB -> {total_astc_vram / 1e6:.1f} MB ({total_raw_vram / max(total_astc_vram, 1):.1f}x)")
    if relief_count:
        print(f"  Relief disk size       : {total_relief_disk / 1e6:.1f} MB")
        print(f"  Relief VRAM (with mips): {total_relief_raw_vram / 1e6:.1f} MB -> {total_relief_astc_vram / 1e6:.1f} MB ({total_relief_raw_vram / max(total_relief_astc_vram, 1):.1f}x)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
