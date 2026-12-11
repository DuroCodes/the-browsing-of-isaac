#!/usr/bin/env python3
"""Compile the lifted tree + native macOS host into a standalone .app bundle."""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOST = HERE.parent / "host"
REPO_ROOT = HERE.parents[2]
TOOLS_DL = REPO_ROOT.parent / "tools-dl"
OUT_LIFT = REPO_ROOT / "output" / "recomp" / "lift"
OUT_HOST = REPO_ROOT / "output" / "recomp" / "host"
BOOT_OUT = OUT_LIFT / "boot-native"
LUA_SRC = REPO_ROOT / "tools" / "lua-5.3.3" / "src"
LUA_LIB = OUT_HOST / "lua-native" / "liblua.a"
SDL3_INC = Path("/opt/homebrew/opt/sdl3/include")
SDL3_LIB = Path("/opt/homebrew/opt/sdl3/lib")
KHRONOS_INC = REPO_ROOT / "tools" / "khronos" if (REPO_ROOT / "tools" / "khronos").exists() else TOOLS_DL / "khronos"
ANGLE_LIB = REPO_ROOT / "tools" / "angle" if (REPO_ROOT / "tools" / "angle").exists() else TOOLS_DL / "angle"
GAME_BUNDLE = REPO_ROOT / ".scratch" / "game-bundle"

LIFT_CFLAGS = [
    "-O3", "-mllvm", "-inline-threshold=45", "-w",
    "-DRECOMP_MEM_CHECK=0", "-DRECOMP_CALL_IC=1",
    "-DRECOMP_MEM_IDENTITY=0", "-DISAAC_NATIVE=1",
]
HOST_CFLAGS = [
    "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Wno-unused-parameter",
    "-DISAAC_NATIVE=1", "-DRECOMP_MEM_IDENTITY=0",
]


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True)


def cached_object_matches(obj: Path, receipt: Path, source_sha: str) -> bool:
    try:
        hashes = receipt.read_text().split()
        return (len(hashes) == 2 and hashes[0] == source_sha
                and hashes[1] == hashlib.sha256(obj.read_bytes()).hexdigest())
    except FileNotFoundError:
        return False


def compile_one(cc: str, src: Path, obj: Path, flags: list[str]) -> dict:
    obj.parent.mkdir(parents=True, exist_ok=True)
    r = run([cc, "-c", *flags, str(src), "-o", str(obj)])
    msg = (r.stderr or "") + (r.stdout or "")
    return {
        "src": str(src), "obj": str(obj), "rc": r.returncode,
        "errors": msg.count("error:"), "warnings": msg.count("warning:"),
        "tail": "\n".join(msg.splitlines()[-30:]),
    }


def extract_pe_icon_png(exe_path: Path) -> bytes | None:
    """Extract the primary 256x256 PNG RT_ICON embedded in the game's PE .rsrc."""
    if not exe_path.exists():
        return None
    data = exe_path.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    pe_off = struct.unpack_from("<I", data, 0x3c)[0]
    if data[pe_off:pe_off + 4] != b"PE\0\0":
        return None
    n_sec = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe_off + 20)[0]
    sec_off = pe_off + 24 + opt_sz
    rsrc = None
    for i in range(n_sec):
        s = sec_off + i * 40
        if data[s:s + 8].rstrip(b"\0") == b".rsrc":
            va, raw_sz, raw_ptr = struct.unpack_from("<III", data, s + 12)[0], struct.unpack_from("<I", data, s + 16)[0], struct.unpack_from("<I", data, s + 20)[0]
            rsrc = (va, raw_sz, raw_ptr)
            break
    if not rsrc:
        return None
    rsrc_va, _, rsrc_ptr = rsrc

    def walk_dir(rel_off: int):
        n_named, n_id = struct.unpack_from("<HH", data, rsrc_ptr + rel_off + 12)
        out = []
        for idx in range(n_named + n_id):
            name_or_id, off = struct.unpack_from("<II", data, rsrc_ptr + rel_off + 16 + idx * 8)
            out.append((name_or_id, bool(off & 0x80000000), off & 0x7fffffff))
        return out

    for r_id, is_dir, off in walk_dir(0):
        if r_id == 3 and is_dir:  # RT_ICON
            for icon_id, is_sub, sub_off in walk_dir(off):
                if icon_id == 3 and is_sub:
                    for _, is_sub2, data_off in walk_dir(sub_off):
                        if not is_sub2:
                            rva, sz = struct.unpack_from("<II", data, rsrc_ptr + data_off)
                            file_off = rsrc_ptr + (rva - rsrc_va)
                            blob = data[file_off:file_off + sz]
                            if blob.startswith(b"\x89PNG\r\n\x1a\n"):
                                return blob
    return None


def build_app_icns(res_dir: Path) -> bool:
    """Create Contents/Resources/isaac.icns from the EXE's embedded game icon."""
    png_bytes = extract_pe_icon_png(REPO_ROOT / "tools" / "isaac-ng.unpacked.exe")
    if not png_bytes:
        return False
    if not shutil.which("sips") or not shutil.which("iconutil"):
        return False
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        src_png = tmp / "icon_256.png"
        src_png.write_bytes(png_bytes)
        iconset = tmp / "isaac.iconset"
        iconset.mkdir()
        sizes = [
            ("icon_16x16.png", 16),
            ("icon_16x16@2x.png", 32),
            ("icon_32x32.png", 32),
            ("icon_32x32@2x.png", 64),
            ("icon_128x128.png", 128),
            ("icon_128x128@2x.png", 256),
            ("icon_256x256.png", 256),
            ("icon_256x256@2x.png", 512),
            ("icon_512x512.png", 512),
        ]
        for name, px in sizes:
            dst = iconset / name
            if px == 256:
                shutil.copy2(src_png, dst)
            else:
                subprocess.run(["sips", "-z", str(px), str(px), str(src_png), "--out", str(dst)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        subprocess.run(["iconutil", "-c", "icns", str(iconset), "-o", str(res_dir / "isaac.icns")],
                       check=True)
    return True


def package_app(bin_path: Path, bundle_dir: Path) -> Path:
    app = bundle_dir / "The Binding of Isaac Repentance+.app"
    contents = app / "Contents"
    macos = contents / "MacOS"
    fw = contents / "Frameworks"
    res = contents / "Resources"
    for d in (macos, fw, res):
        d.mkdir(parents=True, exist_ok=True)

    exe = macos / "isaac"
    shutil.copy2(bin_path, exe)
    exe.chmod(0o755)

    # Copy SDL3 + ANGLE dylibs and make them self-contained under @executable_path/../Frameworks
    sdl_real = (SDL3_LIB / "libSDL3.0.dylib").resolve()
    shutil.copy2(sdl_real, fw / "libSDL3.0.dylib")
    shutil.copy2(ANGLE_LIB / "libEGL.dylib", fw / "libEGL.dylib")
    shutil.copy2(ANGLE_LIB / "libGLESv2.dylib", fw / "libGLESv2.dylib")

    for dylib_name in ("libSDL3.0.dylib", "libEGL.dylib", "libGLESv2.dylib"):
        p = fw / dylib_name
        p.chmod(0o755)
        subprocess.run(["install_name_tool", "-id", f"@rpath/{dylib_name}", str(p)], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", str(p)], check=True)

    # Fix executable rpaths and SDL3 reference
    out = subprocess.check_output(["otool", "-L", str(exe)], text=True)
    for line in out.splitlines()[1:]:
        dep = line.strip().split(" ")[0]
        if "libSDL3" in dep:
            subprocess.run(["install_name_tool", "-change", dep, "@rpath/libSDL3.0.dylib", str(exe)], check=True)
    subprocess.run(["install_name_tool", "-add_rpath", "@executable_path/../Frameworks", str(exe)],
                   stderr=subprocess.DEVNULL)

    # Copy game resources + isaac.mem
    shutil.copy2(OUT_HOST / "isaac.mem", res / "isaac.mem")
    if (GAME_BUNDLE / "savedatapath.txt").exists():
        shutil.copy2(GAME_BUNDLE / "savedatapath.txt", res / "savedatapath.txt")
    res_dst = res / "resources"
    if not res_dst.exists():
        shutil.copytree(GAME_BUNDLE / "resources", res_dst)

    has_icon = build_app_icns(res)
    icon_entry = "  <key>CFBundleIconFile</key><string>isaac</string>\n" if has_icon else ""

    plist = f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key><string>isaac</string>
  <key>CFBundleIdentifier</key><string>com.local.the-browsing-of-isaac</string>
  <key>CFBundleName</key><string>The Binding of Isaac: Repentance+</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.9.7.17</string>
{icon_entry}  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
"""
    (contents / "Info.plist").write_text(plist, encoding="utf-8")
    subprocess.run(["codesign", "--force", "--deep", "--sign", "-", str(app)], check=True)
    return app


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src-dir", type=Path, default=OUT_LIFT / "gu")
    ap.add_argument("--dir", type=Path, default=OUT_LIFT / "gu-native")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    ap.add_argument("--recompile-lifted", action="store_true")
    ap.add_argument("--skip-copy", action="store_true")
    ap.add_argument("--skip-patches", action="store_true")
    args = ap.parse_args()

    cc = shutil.which("clang") or "/usr/bin/clang"
    src_dir = args.src_dir.resolve()
    lift_dir = args.dir.resolve()
    if not args.skip_copy and src_dir != lift_dir:
        if not lift_dir.exists():
            print(f"copy : {src_dir} -> {lift_dir}")
            shutil.copytree(src_dir, lift_dir)
        else:
            print(f"reuse: {lift_dir} (pass --skip-copy to silence)")

    if not any(lift_dir.glob("lifted_*.c")):
        print(f"no lifted_*.c in {lift_dir}")
        return 2
    if not LUA_LIB.exists():
        print(f"missing {LUA_LIB}")
        return 2

    if not args.skip_patches:
        sys.path.insert(0, str(HERE))
        from lift_patches import (
            apply_lift_patches, apply_purge_patches, apply_wrap_patches,
            apply_block_patches, apply_entry_first, apply_call_slim,
            apply_ret_eip, apply_dead_pending, apply_cold_minsize, apply_cold_no_ic,
        )
        from split_giants import apply_split_giants
        patched = (set(apply_lift_patches(lift_dir)) | set(apply_purge_patches(lift_dir))
                   | set(apply_wrap_patches(lift_dir)) | set(apply_block_patches(lift_dir))
                   | set(apply_entry_first(lift_dir)))
        patched |= set(apply_split_giants(lift_dir))
        patched |= set(apply_call_slim(lift_dir))
        patched |= set(apply_ret_eip(lift_dir))
        patched |= set(apply_dead_pending(lift_dir))
        patched |= set(apply_cold_minsize(lift_dir))
        patched |= set(apply_cold_no_ic(lift_dir))
        print(f"lift-patches: {len(patched)} TU(s) touched")

    BOOT_OUT.mkdir(parents=True, exist_ok=True)
    obj_dir = BOOT_OUT / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    r = run([sys.executable, str(HERE / "check_lifted.py"), "--dir", str(lift_dir), "--module", "lifted"])
    print((r.stdout or "").strip() or "check_lifted.py")
    if r.returncode:
        print(r.stderr)
        return 1

    r = run([sys.executable, str(HERE / "mkstubs.py"), "--dir", str(lift_dir), "--no-import-stubs"])
    print((r.stdout or "").strip() or "mkstubs.py")
    if r.returncode:
        print(r.stderr + r.stdout)
        return 1

    r = run([sys.executable, str(HERE / "mkdispatch.py"), "--dir", str(lift_dir)])
    print((r.stdout or "").strip() or "mkdispatch.py")
    if r.returncode:
        print(r.stderr + r.stdout)
        return 1

    inc_host = [
        "-I", str(HOST / "include"), "-I", str(HOST / "generated"),
        "-I", str(HERE), "-I", str(lift_dir),
        "-I", str(LUA_SRC), "-I", str(SDL3_INC), "-I", str(KHRONOS_INC),
    ]
    inc_lift = ["-I", str(HERE), "-I", str(lift_dir), "-I", str(HOST / "include")]

    host_srcs = [p for p in sorted(HOST.glob("src/*.c")) if p.name != "host_audio_web.c"]
    host_srcs += sorted(HOST.glob("src/*.m"))
    host_srcs += sorted(HOST.glob("generated/*.c"))
    extra_srcs = [HERE / "recomp_rt.c", lift_dir / "stubs.c", lift_dir / "dispatch_tbl.c"]

    t0 = time.time()
    host_objs = []
    for src in host_srcs + extra_srcs:
        obj = obj_dir / (src.stem + ".o")
        if src.suffix == ".m":
            flags = ["-fobjc-arc", *HOST_CFLAGS, *inc_host]
        elif src in extra_srcs:
            flags = LIFT_CFLAGS + inc_lift
        else:
            flags = HOST_CFLAGS + inc_host
        info = compile_one(cc, src, obj, flags)
        if info["rc"] != 0:
            print(f"FAIL {src.name}\n{info['tail']}")
            return 1
        host_objs.append(obj)
    print(f"host : {len(host_objs)} TUs in {time.time() - t0:.1f}s")

    lifted_cs = sorted(lift_dir.glob("lifted_*.c"))
    dep_h = sorted(set(lift_dir.glob("*.h")) | set((HOST / "include").glob("*.h")) | set(HERE.glob("*.h")))
    dep_fp = hashlib.sha256()
    for h in dep_h:
        dep_fp.update(h.name.encode())
        dep_fp.update(h.read_bytes())
    dep_fp.update(repr(LIFT_CFLAGS + inc_lift).encode())
    dep_hex = dep_fp.hexdigest()

    lifted_objs, need_compile, lifted_sha = [], [], {}
    for src in lifted_cs:
        obj = lift_dir / (src.stem + ".native.o")
        sha_file = lift_dir / (src.stem + ".native.o.sha")
        sha = hashlib.sha256(src.read_bytes() + dep_hex.encode()).hexdigest()
        lifted_sha[src] = (sha, sha_file)
        if not args.recompile_lifted and cached_object_matches(obj, sha_file, sha):
            lifted_objs.append(obj)
        else:
            need_compile.append((src, obj))

    t1 = time.time()
    if need_compile:
        print(f"lift : compiling {len(need_compile)} / {len(lifted_cs)} TUs ({args.jobs} jobs)")
        with cf.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            for info in ex.map(lambda p: compile_one(cc, p[0], p[1], LIFT_CFLAGS + inc_lift), need_compile):
                if info["rc"] != 0:
                    print(f"FAIL {Path(info['src']).name}\n{info['tail']}")
                    return 1
                obj = Path(info["obj"])
                lifted_objs.append(obj)
                sha, sha_file = lifted_sha[Path(info["src"])]
                sha_file.write_text(f"{sha} {hashlib.sha256(obj.read_bytes()).hexdigest()}\n")
    print(f"lift : {len(lifted_objs)} objects in {time.time() - t1:.1f}s")

    t2 = time.time()
    bin_path = BOOT_OUT / "isaac"
    link_cmd = [
        cc, "-O2",
        *[str(o) for o in host_objs],
        *[str(o) for o in lifted_objs],
        str(LUA_LIB),
        f"-L{SDL3_LIB}", "-lSDL3",
        f"-L{ANGLE_LIB}", "-lEGL", "-lGLESv2",
        "-framework", "Cocoa",
        "-lm", "-lpthread",
        "-o", str(bin_path),
    ]
    r = run(link_cmd)
    if r.returncode != 0:
        print(f"LINK FAILED:\n{r.stderr}\n{r.stdout}")
        return 1
    print(f"link : {bin_path} in {time.time() - t2:.1f}s")

    app = package_app(bin_path, BOOT_OUT)
    print(f"app  : {app}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
