# SPDX-License-Identifier: GPL-3.0-or-later
"""Cross-platform LLVM 18 build driver for yt2k PS5 ELF payloads (Windows & Linux).

Builds:
  - target/lib/crt1.o from ps5-payload-dev/sdk master crt/ (14.23/14.40/14.42 support)
  - build/libyt2k_mbedtls.a from mbedtls-3.6.8 (minimal TLS 1.2 + X.509 + ECDSA P-256 + SHA-1/256 + Base64)
  - build/ytm-probe.elf  (standalone 440 Hz background-audio probe)
  - build/ytm-stream.elf (v2 daemon + embedded loopback-only SceShellUI worker)
"""

from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS_ROOT = Path(os.environ.get("PS5_TOOLS_ROOT", ROOT / ".local-tools"))
LLVM_BIN = Path(os.environ.get("LLVM_BIN", TOOLS_ROOT / "llvm-18" / "bin"))
SDK_DIR = Path(os.environ.get("PS5_PAYLOAD_SDK", TOOLS_ROOT / "ps5-payload-sdk"))
CRT_SRC = Path(os.environ.get("PS5_CRT_SRC", TOOLS_ROOT / "sdk-crt-master"))
MBEDTLS_DIR = Path(os.environ.get("MBEDTLS_DIR", TOOLS_ROOT / "mbedtls-3.6.8"))
BUILD = ROOT / "build"
OBJ_DIR = BUILD / "obj"

EXE_SUFFIX = ".exe" if os.name == "nt" else ""


def _resolve_tool(name: str) -> Path:
    cand = LLVM_BIN / f"{name}{EXE_SUFFIX}"
    if cand.exists():
        return cand
    found = shutil.which(f"{name}-18") or shutil.which(name)
    if found:
        return Path(found)
    return cand


CLANG = _resolve_tool("clang")
CLANGXX = _resolve_tool("clang++")
LD = _resolve_tool("ld.lld")
AR = _resolve_tool("llvm-ar")
NM = _resolve_tool("llvm-nm")
READELF = _resolve_tool("llvm-readelf")

CRT_SOURCES = [
    "crt.c", "syscall.c", "klog.c", "nid.c", "kernel.c", "rtld.c",
    "rtld_so.c", "rtld_sprx.c", "rtld_payload.c", "rtld_dlfcn.c",
    "mdbg.c", "patch.c", "kernel_procio.c", "kernel_iommu.c", "_start.S",
]

MBEDTLS_SOURCES = [
    "aes.c", "asn1parse.c", "asn1write.c", "base64.c",
    "bignum.c", "bignum_core.c", "block_cipher.c",
    "cipher.c", "cipher_wrap.c", "constant_time.c", "ctr_drbg.c",
    "ecdh.c", "ecdsa.c", "ecp.c", "ecp_curves.c",
    "entropy.c", "error.c", "gcm.c", "md.c", "oid.c",
    "pem.c", "pk.c", "pk_ecc.c", "pk_wrap.c", "pkparse.c", "pkwrite.c",
    "platform.c", "platform_util.c",
    "sha1.c", "sha256.c", "sha512.c",
    "ssl_ciphersuites.c", "ssl_msg.c", "ssl_tls.c", "ssl_tls12_server.c",
    "version.c",
    "x509.c", "x509_create.c", "x509_crt.c", "x509write.c", "x509write_crt.c",
]

PROBE_CONFIG_MAGIC = 0x59544D50524F4231
WORKER_CONFIG_MAGIC = 0x59544D574F524B31
DAEMON_CONFIG_MAGIC = 0x59544D4441454D32
PAGE_SIZE = 0x4000


def run(cmd: list[str | Path]) -> subprocess.CompletedProcess[str]:
    str_cmd = [str(x) for x in cmd]
    res = subprocess.run(str_cmd, text=True, capture_output=True)
    if res.returncode != 0:
        print("FAILED:", " ".join(str_cmd), file=sys.stderr)
        if res.stdout:
            print(res.stdout, end="", file=sys.stderr)
        if res.stderr:
            print(res.stderr, end="", file=sys.stderr)
        raise RuntimeError(f"Command failed ({res.returncode})")
    if res.stderr:
        print(res.stderr, end="", file=sys.stderr)
    return res


def check_prereqs(need_mbedtls: bool) -> None:
    paths = [CLANG, CLANGXX, LD, AR, NM, READELF, SDK_DIR / "ldscripts" / "elf_x86_64.x", CRT_SRC]
    if need_mbedtls:
        paths.append(MBEDTLS_DIR / "include" / "mbedtls" / "ssl.h")
    for p in paths:
        if not p.exists():
            raise FileNotFoundError(f"Missing required path: {p}")


def build_crt1_master() -> None:
    sdk_crt1 = SDK_DIR / "target" / "lib" / "crt1.o"
    backup = SDK_DIR / "target" / "lib" / "crt1.v050.o.bak"
    crt1_out = BUILD / "crt1.master.o"
    if crt1_out.exists() and sdk_crt1.exists() and backup.exists():
        print(f"=== [crt1.o] Up to date ({crt1_out.stat().st_size} bytes) ===")
        return

    print("=== [crt1.o] Rebuilding from sdk master (14.23 support) ===")
    crt_obj_dir = OBJ_DIR / "crt"
    crt_obj_dir.mkdir(parents=True, exist_ok=True)
    objs: list[Path] = []
    cflags = [
        "-ffreestanding", "-fno-builtin", "-nostdlib", "-fPIC",
        "-target", "x86_64-sie-ps5", "-fno-plt", "-fno-stack-protector",
        "-fvisibility-nodllstorageclass=default", "-Wall", "-Werror",
        "-fms-extensions", "-Wno-microsoft-anon-tag", "-O1",
    ]
    for src_name in CRT_SOURCES:
        src = CRT_SRC / src_name
        obj = crt_obj_dir / (Path(src_name).stem + ".o")
        cmd: list[str | Path] = [CLANG, "-c", *cflags]
        if src_name.endswith(".S"):
            cmd.append("-masm=intel")
        cmd.extend(["-o", obj, src])
        run(cmd)
        objs.append(obj)

    run([LD, "-m", "elf_x86_64", "-r", "-o", crt1_out, *objs])
    if sdk_crt1.exists() and not backup.exists():
        shutil.copy2(sdk_crt1, backup)
    shutil.copy2(crt1_out, sdk_crt1)
    print(f"Installed master crt1.o ({crt1_out.stat().st_size} bytes).")


def build_mbedtls() -> Path:
    lib_out = BUILD / "libyt2k_mbedtls.a"
    cfg_h = ROOT / "ps5" / "tls" / "yt2k_mbedtls_config.h"
    if lib_out.exists() and lib_out.stat().st_mtime >= cfg_h.stat().st_mtime:
        print(f"=== [mbedtls] Up to date ({lib_out.stat().st_size} bytes) ===")
        return lib_out

    print(f"=== [mbedtls] Building minimal libyt2k_mbedtls.a ({len(MBEDTLS_SOURCES)} files) ===")
    m_obj_dir = OBJ_DIR / "mbedtls"
    m_obj_dir.mkdir(parents=True, exist_ok=True)
    objs: list[Path] = []
    cflags = [
        "-target", "x86_64-sie-ps5",
        "-isysroot", SDK_DIR,
        "-isystem", SDK_DIR / "target" / "include",
        "-I", MBEDTLS_DIR / "include",
        "-I", MBEDTLS_DIR / "library",
        "-I", ROOT / "ps5" / "tls",
        '-DMBEDTLS_CONFIG_FILE="yt2k_mbedtls_config.h"',
        "-fno-stack-protector", "-fno-plt", "-femulated-tls",
        "-O2", "-w",
    ]
    for src_name in MBEDTLS_SOURCES:
        src = MBEDTLS_DIR / "library" / src_name
        obj = m_obj_dir / (Path(src_name).stem + ".o")
        run([CLANG, "-c", *cflags, "-std=c11", "-o", obj, src])
        objs.append(obj)

    if lib_out.exists():
        lib_out.unlink()
    run([AR, "rcs", lib_out, *objs])
    print(f"  [mbedtls] Built {lib_out} ({lib_out.stat().st_size} bytes)")
    return lib_out


def validate_worker_elf(label: str, data: bytes) -> None:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError(f"{label}: invalid magic/size")
    if (data[4], data[5], data[6]) != (2, 1, 1):
        raise ValueError(f"{label}: must be ELF64 LE v1")

    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff,
     _flags, e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, _shstrndx) = struct.unpack_from(
        "<HHIQQQIHHHHHH", data, 16
    )
    if e_type != 3 or e_machine != 62 or e_version != 1 or e_ehsize != 64:
        raise ValueError(f"{label}: bad header type={e_type} mach={e_machine}")
    if e_phnum == 0 or e_phentsize != 56 or e_shnum >= 0xFF00:
        raise ValueError(f"{label}: bad table header")
    if e_phoff % 8 or e_shoff % 8:
        raise ValueError(f"{label}: unaligned phoff/shoff")

    load_ranges: list[tuple[int, int]] = []
    entry_ok = False
    for i in range(e_phnum):
        p_type, p_flags, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _align = struct.unpack_from(
            "<IIQQQQQQ", data, e_phoff + i * 56
        )
        if p_type == 3:
            raise ValueError(f"{label}: must not contain PT_INTERP")
        if p_type == 1:
            if p_filesz > p_memsz or p_offset + p_filesz > len(data):
                raise ValueError(f"{label}: bad PT_LOAD[{i}]")
            load_ranges.append((p_vaddr, p_vaddr + p_memsz))
            if (p_flags & 1) and p_vaddr <= e_entry < p_vaddr + p_memsz:
                entry_ok = True
        elif p_type == 2:
            saw_null = False
            for off in range(0, p_filesz - 15, 16):
                d_tag, d_val = struct.unpack_from("<qQ", data, p_offset + off)
                if d_tag == 0:
                    saw_null = True
                    break
                if d_tag == 0x6FFFFFFB and (d_val & 0x08000000):
                    raise ValueError(f"{label}: must NOT set DF_1_PIE")
            if not saw_null:
                raise ValueError(f"{label}: PT_DYNAMIC missing DT_NULL")
    if not entry_ok:
        raise ValueError(f"{label}: entry 0x{e_entry:x} not inside executable PT_LOAD")

    for i in range(e_shnum):
        _name, sh_type, _flags, _addr, sh_off, sh_size, _link, _info, _align, sh_entsize = struct.unpack_from(
            "<IIQQQQIIQQ", data, e_shoff + i * 64
        )
        if sh_type == 9:
            raise ValueError(f"{label}: must not contain SHT_REL")
        if sh_type == 4:
            if sh_entsize != 24 or sh_size % 24 or sh_off % 8:
                raise ValueError(f"{label}: malformed SHT_RELA[{i}]")
            for off in range(0, sh_size, 24):
                r_offset, r_info, _addend = struct.unpack_from("<QQq", data, sh_off + off)
                r_type = r_info & 0xFFFFFFFF
                if r_type == 0:
                    continue
                if not any(lo <= r_offset and r_offset + 8 <= hi for lo, hi in load_ranges):
                    raise ValueError(f"{label}: reloc offset out of PT_LOAD: 0x{r_offset:x}")
                if r_type not in (8, 1, 6):
                    raise ValueError(f"{label}: unsupported reloc type {r_type}")
    print(f"  [{label}] ELF bounds OK: size={len(data)} entry=0x{e_entry:x} loads={len(load_ranges)}")


def assert_single_marker(label: str, data: bytes, magic: int, version: int) -> int:
    needle = struct.pack("<QI", magic, version)
    hits = [i for i in range(0, len(data) - len(needle) + 1, 8) if data[i:i + len(needle)] == needle]
    if len(hits) != 1:
        raise ValueError(f"{label}: expected 1 config marker, found {len(hits)}: {hits}")
    print(f"  [{label}] unique config marker (v{version}) at offset 0x{hits[0]:x}")
    return hits[0]


def emit_blob_header(data: bytes, symbol: str, out_path: Path) -> None:
    lines = [
        "/* Auto-generated by tools/build_ps5.py — do not edit. */",
        "#pragma once",
        "#include <stddef.h>",
        "#include <stdint.h>",
        f"static const uint8_t {symbol}[] = {{",
    ]
    for i in range(0, len(data), 16):
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",")
    lines.append("};")
    lines.append(f"static const size_t {symbol}_size = {len(data)}u;")
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def build_freestanding_worker(name: str, src: Path, symbol: str, blob_h: Path, magic: int) -> Path:
    print(f"=== [worker] Building {name}.elf ===")
    w_obj_dir = OBJ_DIR / name
    w_obj_dir.mkdir(parents=True, exist_ok=True)
    obj = w_obj_dir / f"{name}.o"
    elf = BUILD / f"{name}.elf"
    run([
        CLANG, "-c",
        "-target", "x86_64-sie-ps5",
        "-isystem", SDK_DIR / "target" / "include",
        "-ffreestanding", "-fno-builtin", "-nostdlib",
        "-fPIC", "-fno-plt", "-fno-stack-protector",
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-o", obj, src,
    ])
    run([
        LD, "-m", "elf_x86_64",
        "-shared", "-Bsymbolic",
        "-e", "worker_main",
        "-z", f"max-page-size=0x{PAGE_SIZE:x}",
        "-z", "norelro",
        "--no-undefined",
        "-o", elf, obj,
    ])
    data = elf.read_bytes()
    validate_worker_elf(name, data)
    assert_single_marker(name, data, magic, 1)
    emit_blob_header(data, symbol, blob_h)
    return elf


def compile_loader_objs() -> list[Path]:
    loader_dir = ROOT / "ps5" / "vendor" / "shellui-loader"
    l_obj_dir = OBJ_DIR / "loader"
    l_obj_dir.mkdir(parents=True, exist_ok=True)
    c_flags = [
        "-target", "x86_64-sie-ps5",
        "-isysroot", SDK_DIR,
        "-isystem", SDK_DIR / "target" / "include",
        "-I", loader_dir,
        "-fno-stack-protector", "-fno-plt", "-femulated-tls",
        "-fno-function-sections", "-O2", "-Wall", "-Wextra",
    ]
    cxx_flags = [
        "-target", "x86_64-sie-ps5",
        "-isysroot", SDK_DIR,
        "-stdlib++-isystem", SDK_DIR / "target" / "include" / "c++" / "v1",
        "-I", loader_dir,
        "-fno-stack-protector", "-fno-plt", "-femulated-tls",
        "-fno-function-sections", "-O2", "-Wall", "-Wextra",
    ]
    objs: list[Path] = []
    for src in (loader_dir / "pt.c", loader_dir / "stable_elfldr_bridge.c"):
        obj = l_obj_dir / (src.stem + ".o")
        run([CLANG, "-c", *c_flags, "-std=c11", "-o", obj, src])
        objs.append(obj)
    for src in (loader_dir / "remote_call.cpp", loader_dir / "stable_shellui_injector.cpp"):
        obj = l_obj_dir / (src.stem + ".o")
        run([CLANGXX, "-c", *cxx_flags, "-std=c++17", "-fno-exceptions", "-fno-rtti", "-o", obj, src])
        objs.append(obj)
    return objs


def verify_parent_elf(name: str, out_elf: Path) -> bytes:
    nm_res = run([NM, "-n", out_elf])
    addrs: dict[str, int] = {}
    for line in nm_res.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] in (
            "commonfps_stable_stager",
            "commonfps_stable_stager_trap",
            "commonfps_stable_stager_end",
        ):
            addrs[parts[2]] = int(parts[0], 16)
    s_beg = addrs["commonfps_stable_stager"]
    s_trap = addrs["commonfps_stable_stager_trap"]
    s_end = addrs["commonfps_stable_stager_end"]
    if not (s_beg < s_trap < s_end):
        raise ValueError(f"{name}: bad stager layout {addrs}")

    data = out_elf.read_bytes()
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phnum = struct.unpack_from("<H", data, 56)[0]
    trap_byte = None
    for i in range(e_phnum):
        p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, _memsz, _align = struct.unpack_from(
            "<IIQQQQQQ", data, e_phoff + i * 56
        )
        if p_type == 1 and p_vaddr <= s_trap < p_vaddr + p_filesz:
            trap_byte = data[p_offset + (s_trap - p_vaddr)]
            break
    if trap_byte != 0xCC:
        raise ValueError(f"{name}: expected 0xCC at 0x{s_trap:x}, got {trap_byte!r}")
    print(f"  [{name}] stager OK (size={s_end - s_beg}, INT3@0x{s_trap:x}), total={len(data)} B")
    return data


def emit_web_blob() -> Path:
    html_path = ROOT / "ps5" / "web" / "index.html"
    data = html_path.read_bytes()
    out_path = BUILD / "yt2k_web_blob.h"
    emit_blob_header(data, "yt2k_index_html", out_path)
    print(f"  [web] Embedded {html_path.name} ({len(data)} bytes) -> {out_path.name}")
    icon_path = ROOT / "assets" / "yt2k-favicon.png"
    idata = icon_path.read_bytes()
    icon_out = BUILD / "yt2k_icon_blob.h"
    emit_blob_header(idata, "yt2k_icon_png", icon_out)
    print(f"  [web] Embedded {icon_path.name} ({len(idata)} bytes) -> {icon_out.name}")
    return out_path


def build_parent(name: str, src: Path, extra_inc: Path, loader_objs: list[Path],
                 mbedtls_lib: Path | None = None) -> Path:
    print(f"=== [parent] Building {name}.elf ===")
    p_obj_dir = OBJ_DIR / name
    p_obj_dir.mkdir(parents=True, exist_ok=True)
    obj = p_obj_dir / (src.stem + ".o")
    cmd: list[str | Path] = [
        CLANGXX, "-c",
        "-target", "x86_64-sie-ps5",
        "-isysroot", SDK_DIR,
        "-stdlib++-isystem", SDK_DIR / "target" / "include" / "c++" / "v1",
        "-I", BUILD,
        "-I", extra_inc,
        "-I", ROOT / "ps5" / "protocol",
        "-I", ROOT / "ps5" / "dsp",
        "-I", ROOT / "ps5" / "tls",
        "-I", ROOT / "ps5" / "web",
        "-I", ROOT / "ps5" / "vendor" / "shellui-loader",
    ]
    if mbedtls_lib is not None:
        cmd.extend([
            "-I", MBEDTLS_DIR / "include",
            '-DMBEDTLS_CONFIG_FILE="yt2k_mbedtls_config.h"',
        ])
    cmd.extend([
        "-fno-stack-protector", "-fno-plt", "-femulated-tls",
        "-fno-function-sections",
        "-O2", "-Wall", "-Wextra",
        "-std=c++17", "-fno-exceptions", "-fno-rtti",
        "-o", obj, src,
    ])
    run(cmd)

    out_elf = BUILD / f"{name}.elf"
    link_cmd: list[str | Path] = [
        LD, "-m", "elf_x86_64", "-pie", "--eh-frame-hdr",
        "-z", f"max-page-size=0x{PAGE_SIZE:x}",
        "-T", SDK_DIR / "ldscripts" / "elf_x86_64.x",
        "-L", SDK_DIR / "target" / "lib",
        "-o", out_elf,
        SDK_DIR / "target" / "lib" / "crt1.o",
        *loader_objs, obj,
    ]
    if mbedtls_lib is not None:
        link_cmd.append(mbedtls_lib)
    link_cmd.extend(["-lc", "-lkernel_web", "-lSceLibcInternal", "-lSceNet"])
    run(link_cmd)
    return out_elf


def main() -> int:
    targets = set(sys.argv[1:]) or {"probe", "stream"}
    check_prereqs(need_mbedtls=("stream" in targets))
    BUILD.mkdir(parents=True, exist_ok=True)
    build_crt1_master()
    loader_objs = compile_loader_objs()

    if "probe" in targets:
        build_freestanding_worker(
            "probe_worker",
            ROOT / "ps5" / "probe" / "probe_worker.c",
            "probe_worker_elf",
            BUILD / "probe_worker_blob.h",
            PROBE_CONFIG_MAGIC,
        )
        probe_elf = build_parent(
            "ytm-probe",
            ROOT / "ps5" / "probe" / "probe_parent.cpp",
            ROOT / "ps5" / "probe",
            loader_objs,
        )
        verify_parent_elf("ytm-probe", probe_elf)

    if "stream" in targets:
        mbedtls_lib = build_mbedtls()
        emit_web_blob()
        build_freestanding_worker(
            "ytm_worker",
            ROOT / "ps5" / "worker" / "ytm_worker.c",
            "ytm_worker_elf",
            BUILD / "ytm_worker_blob.h",
            WORKER_CONFIG_MAGIC,
        )
        stream_elf = build_parent(
            "ytm-stream",
            ROOT / "ps5" / "daemon" / "ytm_daemon.cpp",
            ROOT / "ps5" / "daemon",
            loader_objs,
            mbedtls_lib=mbedtls_lib,
        )
        data = verify_parent_elf("ytm-stream", stream_elf)
        assert_single_marker("ytm-stream", data, DAEMON_CONFIG_MAGIC, 2)

    print("ALL REQUESTED TARGETS BUILT CLEANLY.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
