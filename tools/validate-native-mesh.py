"""Exercise the editor's native mesh cache on disposable files, with optional project integration."""

import argparse
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile
import uuid


ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "tools/usd-build/test-scenes"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def checksum(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value


def legacy_triangle():
    # One populated submesh followed by an empty slot. V1 checksums exclude the 48-byte header.
    vertices = b"".join(struct.pack("<14f", x, y, 0, 0, 0, 1, 1, 0, 0, 0, 1, 0, x, y)
                        for x, y in ((0, 0), (1, 0), (0, 1)))
    indices = struct.pack("<3I", 0, 1, 2)
    transform = struct.pack("<16f", *(float(i % 5 == 0) for i in range(16)))
    names = struct.pack("<I4sI4s", 4, b"Node", 4, b"Mesh")
    first = struct.pack("<7I", 0, 0, 0, 3, 3, 0, 1) + transform + names
    empty = struct.pack("<7I", 3, 3, 0, 0, 0, 1, 0) + transform + bytes(8)
    bounds = struct.pack("<8f", 0, 0, 0, 2, 0, 0, 1, 0)
    tables = bounds + struct.pack("<2I", 0, 1) + indices + bytes([0, 1, 2]) + struct.pack("<3I", 0, 3, 0)
    payload = vertices + indices + first + empty + tables
    return struct.pack("<4s11I", b"CMSH", 1, 3, 1, 2, 1, 1, 3, 3, 1, 1, 0) + payload + struct.pack("<Q", checksum(payload))


def run(editor, args, expected, success=True):
    working_directory = ROOT / "Cerberus-Editor" if args[0] == "--scene-roundtrip" else ROOT
    result = subprocess.run([editor, *args], cwd=working_directory, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace")
    require(result.returncode == (0 if success else 1) and expected in result.stdout,
            f"{args}: expected {expected}, exit {result.returncode}\n{result.stdout[-3000:]}")
    return result.stdout


def exercise(editor, directory):
    path = directory / "probe.usdmesh"
    source = directory / "quad.usda"
    shutil.copyfile(FIXTURES / "simple_mesh.usda", source)

    def probe(expected, success=True, importing=False):
        args = ["--native-mesh-test", path]
        if importing:
            args.append(source)
        output = run(editor, args, expected, success)
        if expected.startswith("HIT"):
            require("Cluster LOD build (" not in output, "Unexpected hierarchy build on a cache hit")
        require(not list(directory.glob("cmsh-*.tmp")), "Orphan temporary file")

    probe("STORED v2", importing=True)
    original = path.read_bytes()
    modified = path.stat().st_mtime_ns
    probe("HIT reimport", importing=True)
    probe("HIT v2")
    require(original == path.read_bytes() and modified == path.stat().st_mtime_ns, "Warm load rewrote the cache")
    source.write_bytes(source.read_bytes().replace(b"(-1, 0, -1)", b"(-2, 0, -1)", 1))
    probe("STORED v2", importing=True)
    require(original != path.read_bytes(), "Changed USD geometry was ignored")
    print("PASS import, reimport, warm hit and changed source")

    path.write_bytes(legacy_triangle())
    probe("MIGRATED")
    valid = path.read_bytes()
    require(valid[:8] == struct.pack("<4sI", b"CMSH", 2), "Migration did not produce CMSH v2")
    probe("HIT v2")
    hierarchy = struct.unpack_from("<Q", valid, 48)[0]
    directory_size = struct.unpack_from("<Q", valid, hierarchy + 48)[0]
    first_page = hierarchy + 64 + 2 * 32
    require(directory_size == 7 * 32, "Unexpected directory for the two-submesh fixture")
    print("PASS v1 migration and empty submesh")

    def edit_hierarchy(offset, fmt, value):
        data = bytearray(valid)
        struct.pack_into(fmt, data, hierarchy + offset, value)
        digest = checksum(data[hierarchy:hierarchy + 56] + data[hierarchy + 64:])
        struct.pack_into("<Q", data, hierarchy + 56, digest)
        return data

    stale = edit_hierarchy(16, "<Q", 0)
    damaged = bytearray(valid)
    damaged[-1] ^= 1
    overlap = edit_hierarchy(first_page + 32 - hierarchy, "<Q", struct.unpack_from("<Q", valid, first_page)[0])
    for name, data in (("settings", stale), ("builder", edit_hierarchy(4, "<I", 0)),
                       ("meshoptimizer", edit_hierarchy(8, "<I", 0)), ("checksum", damaged),
                       ("truncation", valid[:-1]), ("page overlap", overlap),
                       ("page overflow", edit_hierarchy(first_page - hierarchy, "<Q", 2**64 - 1)),
                       ("invalid local index", edit_hierarchy(len(valid) - hierarchy - 1, "<B", 255))):
        path.write_bytes(data)
        probe("REBUILT")
        require(path.read_bytes() == valid, f"Non-identical repair after {name}")
        print(f"PASS repair after {name}")

    bad_base = bytearray(valid)
    bad_base[96] ^= 1
    future = bytearray(valid)
    struct.pack_into("<I", future, 4, 99)
    bad_header = bytearray(valid)
    bad_header[56] ^= 1
    for data, reason in ((bad_base, "base geometry checksum mismatch"), (future, "unsupported native mesh version"),
                         (bad_header, "header checksum mismatch"), (edit_hierarchy(0, "<I", 99), "newer hierarchy version")):
        path.write_bytes(data)
        probe(reason, False)
        require(path.read_bytes() == data, f"Rejected input modified after {reason}")
    print("PASS rejection without overwriting damaged or newer files")

    if os.name == "nt":
        path.write_bytes(stale)
        path.chmod(stat.S_IREAD)
        try:
            probe("replacement failed", False)
            require(path.read_bytes() == stale, "Failed replacement modified the previous file")
        finally:
            path.chmod(stat.S_IWRITE)
        probe("REBUILT")
        print("PASS failed replacement and retry")
    return valid


def verify_scene(output, name, phase, events):
    summary = f"[RoundTrip] {phase} phase PASSED: 0 mesh components, 2 instanced components (8 instances), 2 meshes, 2 materials"
    require(summary in output, f"{name}: expected {summary}\n{output[-2000:]}")
    for prototype in ("Rock", "Tree"):
        filename = f"{name}_World__Prototypes_{prototype}.usdmesh"
        for event in events:
            require(any(f"[NativeMesh] {event}" in line and filename in line for line in output.splitlines()),
                    f"{phase}: missing {event} for {filename}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scene", action="store_true", help="Create a registered editor test scene and imported assets")
    parser.add_argument("--jungle", action="store_true", help="Validate temporary copies of all local Jungle Ruins native files")
    parser.add_argument("--release-only", action="store_true", help="Skip Debug and the cross-build byte comparison")
    options = parser.parse_args()
    configurations = ("Release",) if options.release_only else ("Debug", "Release")
    editors = {}
    for config in configurations:
        editor = ROOT / f"bin/{config}-windows-x86_64/Cerberus-Editor/Cerberus-Editor.exe"
        require(editor.is_file(), f"Build {editor} first")
        # Older editors open the GUI when they receive an unknown command-line option.
        binary = editor.read_bytes()
        require(b"--native-mesh-test" in binary and b"[NativeMesh]" in binary,
                f"Rebuild {config} before validation. Missing native mesh probe or diagnostics in {editor}")
        del binary
        editors[config] = editor

    reference = None
    with tempfile.TemporaryDirectory(prefix="cerberus-cache-") as work:
        for config, editor in editors.items():
            directory = Path(work) / config
            directory.mkdir()
            print(config, flush=True)
            actual = exercise(editor, directory)
            require(reference is None or actual == reference, "Debug and Release produced different fixture bytes")
            reference = actual

        editor = editors["Release"]
        if options.jungle:
            folder = ROOT / "Cerberus-Editor/Resources/Meshes/Imported/JungleRuins_Karma"
            files = sorted(folder.glob("*.usdmesh"))
            require(files, f"No native files in {folder}")
            target = Path(work) / "forest.usdmesh"
            for index, asset in enumerate(files, 1):
                print(f"[{index}/{len(files)}] {asset.name}", flush=True)
                shutil.copyfile(asset, target)
                args = ["--native-mesh-test", target]
                run(editor, args, "[NativeMesh]")
                warm = run(editor, args, "HIT v2")
                require("Cluster LOD build (" not in warm, f"Unexpected rebuild for {asset.name}")
            print(f"PASS {len(files)} Jungle Ruins copies")

        if options.scene:
            name = "CacheProbe_" + uuid.uuid4().hex[:8]
            stage = Path(work) / (name + ".usda")
            # Default USD traversal skips abstract prototypes. Only change the disposable stage.
            template = (FIXTURES / "point_instancer.usda").read_bytes()
            scope = b'class Scope "_Prototypes"'
            require(template.count(scope) == 1, "Unexpected point_instancer.usda prototype scope")
            stage.write_bytes(template.replace(scope, b'def Scope "_Prototypes"', 1))
            print(f"Creating editor test scene {name}", flush=True)
            saved = run(editor, ["--scene-roundtrip", "save", stage, name], "save phase PASSED")
            verify_scene(saved, name, "save", ("STORED v2", "HIT reimport"))
            loaded = run(editor, ["--scene-roundtrip", "verify", name], "verify phase PASSED")
            verify_scene(loaded, name, "verify", ("HIT v2",))
            print(f"PASS scene, handles, materials and instances: {name}")
    print("PASS native mesh cache (" + " + ".join(configurations) + ")")


if __name__ == "__main__":
    main()
