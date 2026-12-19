#!/usr/bin/env python3
"""
Production CASyncFix build-profile extractor for macOS 26 (Tahoe) x86_64h dyld shared caches.

Modes:
  1. Remote Apple OTA build (downloads ONLY cryptex-system-x86_64 via HTTP range requests,
     unpacks RIDIFF10 -> DMG, mounts read-only, extracts & verifies profile, unmounts & deletes DMG):
       tools/extract_profile.py --build 25G76 --out-json /tmp/casync_profiles/25G76.json

  2. Local dyld_shared_cache_x86_64h:
       tools/extract_profile.py --dsc /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h \
                                --build 25G72 --out-json /tmp/casync_profiles/25G72.json

  3. Emit C++ FzBuildProfile initializer entries from one or more profile JSONs:
       tools/extract_profile.py --emit-cpp /tmp/casync_profiles/25G72.json /tmp/casync_profiles/25G76.json
"""

import argparse
from concurrent.futures import ProcessPoolExecutor
import glob
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid as uuid_mod
import zipfile
import zlib

DEFAULT_OTA_JSON = "/tmp/macos_appledb_ota.json"
DEFAULT_MIN_CAVE = 3600
EXPECTED_CACHE_BASE = 0x7FF800000000
CRYPTEX_ZIP_MEMBER = "AssetData/payloadv2/image_patches/cryptex-system-x86_64"
PROBE_STR = (
    b"*** Solver: Testing proposed tile addition for spid = %llu "
    b"{origin=(%f, %f), size=(%f, %f)}\x00"
)

# Hot core runtime libraries to avoid for fallback code caves when a clean framework exists.
HOT_CORE_SUBSTRS = (
    "/usr/lib/system/",
    "libsystem_",
    "libSystem.",
    "libobjc",
    "libxpc",
    "libdispatch",
    "libdyld",
)

WANT_SYMS = {
    "libsystem_kernel.dylib": [
        "_mach_vm_region",
        "_mach_vm_allocate",
        "_mach_absolute_time",
        "_mach_task_self_",
    ],
    "libsystem_trace.dylib": [
        "__os_log_impl",
    ],
    "QuartzCore": [
        "_kCAWindowLayerFlattenModeAlways",
        "__ZN2CA3OGL7ContextC2Ev",
        "__ZN2CA3OGL17new_metal_contextEPvS1_PNS0_7ContextEjjNS0_13MetalPriorityEPK10__CFString",
    ],
    "SkyLight": [
        "_SLSCurrentRealTime",
        "_WSDisplayScheduleGetNextVBL",
        "___sessionControlRef",
        "_default_log",
        "__ZZL26UseCAWindowLayerFlatteningvE4once",
        "__ZNK20FlatteningPolicyData15change_detectedER22FlatteningPolicyReason",
        "__ZN2WS7Updater14defenestrator3L30ca_prepare_begin_window_updateEP9CGXWindowRNS0_11UpdateStateEb",
        "__ZN2WS7UpdaterL21prepare_coreanimationERNS0_11UpdateStateE17CGXWindowSubArray",
        "__ZN2WS7Updater14defenestrator3L30ca_window_prep_ingestion_phaseEP9CGXWindowRNS0_11UpdateStateER27WSCAContextScopeTransaction",
        "__ZN2WS8Displays9CDDisplay14present_updateERNS0_6UpdateENS0_8SyncTypeE",
        "_WSWindowGetLevel",
        "__XGetWindowTransform",
        "__ZL22_forciblyEndWindowDragv",
        "__ZN9CGXWindow13set_mesh_warpEP13CGXConnectionjjPKf",
    ],
}

# ---------------------------------------------------------------------------
# Remote OTA zip range reader & cryptex unpack/mount
# ---------------------------------------------------------------------------

class RemoteFile:
    def __init__(self, url):
        self.url = url
        hdrs = subprocess.check_output(
            ["curl", "-4", "-fsSI", "--retry", "5", "--retry-delay", "2", url],
            text=True,
        )
        self.size = None
        for line in hdrs.splitlines():
            if line.lower().startswith("content-length:"):
                self.size = int(line.split(":", 1)[1].strip())
        if self.size is None:
            raise RuntimeError(f"Missing Content-Length header for {url}")
        self.pos = 0

    def seek(self, offset, whence=0):
        if whence == 0:
            self.pos = offset
        elif whence == 1:
            self.pos += offset
        elif whence == 2:
            self.pos = self.size + offset
        return self.pos

    def tell(self):
        return self.pos

    def seekable(self):
        return True

    def read(self, n=-1):
        if n == 0:
            return b""
        end = self.size - 1 if n < 0 else min(self.size - 1, self.pos + n - 1)
        if self.pos > end:
            return b""
        data = subprocess.check_output(
            [
                "curl", "-4", "-fsSL",
                "--retry", "5", "--retry-delay", "2",
                "-r", f"{self.pos}-{end}",
                self.url,
            ]
        )
        self.pos += len(data)
        return data


def ensure_ota_json(ota_json_path):
    if os.path.exists(ota_json_path) and os.path.getsize(ota_json_path) > 1000:
        return
    print(f"[ota] Generating {ota_json_path} via ipsw...", file=sys.stderr, flush=True)
    out = subprocess.check_output(
        ["ipsw", "download", "appledb", "--os", "macOS", "--type", "ota", "--release", "--json"]
    )
    tmp = ota_json_path + f".tmp.{os.getpid()}"
    with open(tmp, "wb") as f:
        f.write(out)
    os.replace(tmp, ota_json_path)


def find_ota_url(build, ota_json_path):
    ensure_ota_json(ota_json_path)
    with open(ota_json_path, "r") as f:
        d = json.load(f)
    for r in d.get("releases", []):
        if r.get("build") == build:
            for a in r.get("artifacts", []):
                if a.get("delivery") == "full" and a.get("active_url"):
                    return r.get("version", ""), a["active_url"]
    raise RuntimeError(f"Full OTA URL for build {build} not found in {ota_json_path}")


def fetch_and_unpack_dmg(build, work_dir, ota_json_path):
    ver, url = find_ota_url(build, ota_json_path)
    print(f"[{build} / macOS {ver}] Inspecting remote OTA zip...", file=sys.stderr, flush=True)
    rf = RemoteFile(url)
    with zipfile.ZipFile(rf) as zf:
        info = zf.getinfo(CRYPTEX_ZIP_MEMBER)
        rf.seek(info.header_offset)
        lh = rf.read(30)
        sig, _, _, _, _, _, _, _, _, fn_len, ex_len = struct.unpack("<IHHHHHIIIHH", lh)
        if sig != 0x04034B50:
            raise RuntimeError(f"Bad zip local header signature {sig:#x}")
        data_start = info.header_offset + 30 + fn_len + ex_len
        data_end = data_start + info.compress_size - 1
        ctype = info.compress_type
        print(
            f"[{build}] {CRYPTEX_ZIP_MEMBER}: compress_type={ctype}, "
            f"size={info.compress_size / 1e6:.1f} MB",
            file=sys.stderr,
            flush=True,
        )

    os.makedirs(work_dir, exist_ok=True)
    raw_dl = os.path.join(work_dir, "cryptex-system-x86_64.dl")
    ridiff = os.path.join(work_dir, "cryptex-system-x86_64")
    dmg = ridiff + ".dmg"

    if not os.path.exists(dmg):
        if not os.path.exists(ridiff):
            print(f"[{build}] Downloading range {data_start}-{data_end}...", file=sys.stderr, flush=True)
            subprocess.run(
                [
                    "curl", "-4", "-fL",
                    "--retry", "5", "--retry-delay", "3",
                    "-r", f"{data_start}-{data_end}",
                    "-o", raw_dl,
                    url,
                ],
                check=True,
            )
            if ctype == 0:
                os.replace(raw_dl, ridiff)
            elif ctype == 8:
                print(f"[{build}] Inflating deflate stream...", file=sys.stderr, flush=True)
                dec = zlib.decompressobj(-15)
                with open(raw_dl, "rb") as fin, open(ridiff, "wb") as fout:
                    while True:
                        chunk = fin.read(4 << 20)
                        if not chunk:
                            break
                        fout.write(dec.decompress(chunk))
                    fout.write(dec.flush())
                os.unlink(raw_dl)
            else:
                raise RuntimeError(f"Unsupported zip compress_type {ctype}")

        print(f"[{build}] Unpacking RIDIFF10 -> DMG...", file=sys.stderr, flush=True)
        subprocess.run(["ipsw", "ota", "patch", "rsr", "--cryptex", ridiff], check=True)
        if os.path.exists(ridiff):
            os.unlink(ridiff)

    print(
        f"[{build}] Ready DMG: {dmg} ({os.path.getsize(dmg) / 1e9:.2f} GB)",
        file=sys.stderr,
        flush=True,
    )
    return ver, dmg


def mount_dmg(dmg_path, mount_point):
    os.makedirs(mount_point, exist_ok=True)
    subprocess.run(
        [
            "hdiutil", "attach",
            "-readonly", "-nobrowse", "-noverify",
            "-mountpoint", mount_point,
            dmg_path,
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    direct = os.path.join(mount_point, "System/Library/dyld/dyld_shared_cache_x86_64h")
    if os.path.exists(direct):
        return direct
    for root, _, files in os.walk(mount_point):
        if "dyld_shared_cache_x86_64h" in files:
            return os.path.join(root, "dyld_shared_cache_x86_64h")
    raise RuntimeError(f"dyld_shared_cache_x86_64h not found inside {mount_point}")


def unmount_dmg(mount_point):
    if not mount_point or not os.path.exists(mount_point):
        return
    r = subprocess.run(
        ["hdiutil", "detach", mount_point],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if r.returncode != 0:
        subprocess.run(
            ["hdiutil", "detach", "-force", mount_point],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


# ---------------------------------------------------------------------------
# Shared cache parsing & disassembly helpers
# ---------------------------------------------------------------------------

def run_cmd(cmd):
    return subprocess.check_output(cmd, stderr=subprocess.STDOUT, text=True)


def parse_dsc_header(dsc_path):
    with open(dsc_path, "rb") as f:
        hdr = f.read(0x200)
        magic = hdr[:16].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        mapping_off, mapping_cnt = struct.unpack_from("<II", hdr, 0x10)
        images_off_old, images_cnt_old = struct.unpack_from("<II", hdr, 0x18)
        raw_uuid = hdr[0x58:0x68]
        cache_uuid = str(uuid_mod.UUID(bytes=raw_uuid)).upper()
        images_off_new, images_cnt_new = struct.unpack_from("<II", hdr, 0x1C0)
        f.seek(mapping_off)
        maps = []
        for _ in range(mapping_cnt):
            addr, size, foff, maxp, initp = struct.unpack("<QQQII", f.read(32))
            maps.append((addr, size, foff, maxp, initp))
    images_off = images_off_old if images_cnt_old > 0 else images_off_new
    images_cnt = images_cnt_old if images_cnt_old > 0 else images_cnt_new
    return {
        "magic": magic,
        "uuid": cache_uuid,
        "maps": maps,
        "images_off": images_off,
        "images_cnt": images_cnt,
    }


def get_ipsw_header_info(dsc_path):
    out = run_cmd(["ipsw", "dyld", "info", dsc_path])
    info = {}
    for line in out.splitlines():
        m = re.match(r"OS Version\s*=\s*(.+)", line)
        if m:
            info["os_version"] = m.group(1).strip()
        m = re.match(r">\s*Cache UUID:\s*([0-9A-Fa-f-]+)", line)
        if m and "uuid" not in info:
            info["uuid"] = m.group(1).strip().upper()
    return info


def parse_image_segments(dsc_path, image_name):
    out = run_cmd(["ipsw", "dyld", "macho", dsc_path, image_name])
    segs = {}
    for line in out.splitlines():
        m = re.search(
            r"addr=(0x[0-9a-fA-F]+)\s*-\s*(0x[0-9a-fA-F]+).*?\b(__TEXT|__DATA_CONST|__DATA|__LINKEDIT)\b",
            line,
        )
        if m and m.group(3) not in segs:
            s, e = int(m.group(1), 16), int(m.group(2), 16)
            segs[m.group(3)] = (s, e - s)
    return segs


def resolve_symbols(dsc_path):
    res = {}
    for img, wants in WANT_SYMS.items():
        want_set = set(wants)
        out = run_cmd(["ipsw", "dyld", "symaddr", dsc_path, "--image", img])
        for line in out.splitlines():
            m = re.match(r"(0x[0-9a-fA-F]+):\s+\([^)]+\)\s+(\S+)", line)
            if m:
                addr, sym = int(m.group(1), 16), m.group(2)
                if sym in want_set and sym not in res:
                    res[sym] = addr
    return res


def vaddr_to_foff(maps, vaddr):
    for addr, size, foff, _, _ in maps:
        if addr <= vaddr < addr + size:
            return foff + (vaddr - addr)
    return None


def read_vm(f, maps, vaddr, size):
    foff = vaddr_to_foff(maps, vaddr)
    if foff is None:
        return None
    f.seek(foff)
    return f.read(size)


def make_macho(raw, vaddr):
    hdr_sz, seg_sz = 32, 152
    hdr = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x01000007, 3, 2, 1, seg_sz, 0, 0)
    off = hdr_sz + seg_sz
    seg = struct.pack(
        "<II16sQQQQiiii",
        0x19, seg_sz, b"__TEXT", vaddr, len(raw), off, len(raw), 7, 5, 1, 0,
    )
    sect = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text", b"__TEXT", vaddr, len(raw), off, 0, 0, 0, 0x80000400, 0, 0, 0,
    )
    return hdr + seg + sect + raw


def disass_bytes(raw, vaddr):
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(make_macho(raw, vaddr))
        path = tf.name
    try:
        out = subprocess.check_output(
            ["/usr/bin/objdump", "-d", "--x86-asm-syntax=att", path],
            stderr=subprocess.DEVNULL,
            text=True,
        )
    finally:
        if os.path.exists(path):
            os.unlink(path)
    return out


def parse_objdump_lines(text):
    insns = []
    for line in text.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s)+)\s*(.*)", line)
        if m:
            addr = int(m.group(1), 16)
            b = bytes.fromhex(m.group(2).strip())
            asm = m.group(3).strip()
            insns.append((addr, b, asm))
    return insns


def list_main_text_images(dsc_path, hdr_info):
    """Return sorted list of (text_start, text_end, image_path) inside maps[0] (__TEXT)."""
    t_start, t_size, t_foff, _, _ = hdr_info["maps"][0]
    t_end = t_start + t_size
    map_path = dsc_path + ".map"
    images = []
    if os.path.exists(map_path):
        img = None
        with open(map_path, "r") as mf:
            for line in mf:
                if line.startswith("/"):
                    img = line.strip()
                elif "__TEXT 0x" in line and img:
                    parts = line.split()
                    s, e = int(parts[1], 16), int(parts[3], 16)
                    if t_start <= s < t_end:
                        images.append((s, e, img))
        if images:
            images.sort()
            return images

    # Fallback: parse dyld_shared_cache image list + Mach-O LC_SEGMENT_64 __TEXT headers
    with open(dsc_path, "rb") as f:
        f.seek(hdr_info["images_off"])
        raw_imgs = f.read(hdr_info["images_cnt"] * 32)
        for i in range(hdr_info["images_cnt"]):
            addr, _, _, path_off, _ = struct.unpack_from("<QQQII", raw_imgs, i * 32)
            if not (t_start <= addr < t_end):
                continue
            f.seek(path_off)
            path_bytes = f.read(512).split(b"\x00", 1)[0]
            im_path = path_bytes.decode("utf-8", errors="replace")
            f.seek(t_foff + (addr - t_start))
            mh = f.read(32)
            magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack("<IIIIIIII", mh)
            if magic != 0xFEEDFACF:
                continue
            cmds = f.read(sizeofcmds)
            pos = 0
            for _ in range(ncmds):
                if pos + 8 > len(cmds):
                    break
                cmd, cmdsize = struct.unpack_from("<II", cmds, pos)
                if cmd == 0x19 and pos + 40 <= len(cmds):
                    segname = cmds[pos + 8 : pos + 24].split(b"\x00", 1)[0]
                    if segname == b"__TEXT":
                        vmaddr, vmsize = struct.unpack_from("<QQ", cmds, pos + 24)
                        images.append((vmaddr, vmaddr + vmsize, im_path))
                        break
                pos += cmdsize
    images.sort()
    return images


# ---------------------------------------------------------------------------
# Fast multi-process 7-subcache uniqueness scanner (single streaming pass/file)
# ---------------------------------------------------------------------------

def _scan_file_worker(args):
    path, pattern_items = args
    chunk_size = 16 << 20
    overlap = max(len(p) for _, p in pattern_items) - 1
    counts = {name: 0 for name, _ in pattern_items}
    with open(path, "rb") as f:
        file_size = os.fstat(f.fileno()).st_size
        tail = b""
        while True:
            buf = f.read(chunk_size)
            if not buf:
                break
            data = tail + buf
            is_last = f.tell() >= file_size
            base_limit = len(data) if is_last else max(0, len(data) - overlap)
            for name, pat in pattern_items:
                pos = 0
                while True:
                    idx = data.find(pat, pos)
                    if idx == -1 or idx >= base_limit:
                        break
                    counts[name] += 1
                    pos = idx + 1
            if is_last:
                break
            tail = data[len(data) - overlap :] if overlap > 0 and len(data) >= overlap else b""
    return counts


def discover_cache_files(dsc_path):
    files = [dsc_path] + sorted(glob.glob(dsc_path + ".[0-9][0-9]"))
    return files


def scan_patterns_across_cache(cache_files, patterns_dict):
    """Count exact occurrences of each bytes pattern across ALL shared cache files."""
    if not patterns_dict:
        return {}
    pitems = list(patterns_dict.items())
    totals = {k: 0 for k in patterns_dict}
    workers = min(len(cache_files), os.cpu_count() or 4)
    if workers > 1:
        with ProcessPoolExecutor(max_workers=workers) as ex:
            for res in ex.map(_scan_file_worker, [(p, pitems) for p in cache_files]):
                for k, v in res.items():
                    totals[k] += v
    else:
        for p in cache_files:
            res = _scan_file_worker((p, pitems))
            for k, v in res.items():
                totals[k] += v
    return totals


# ---------------------------------------------------------------------------
# Struct, register, QuartzCore, site, and cave extractors
# ---------------------------------------------------------------------------

def is_hot_core_lib(image_path):
    return any(sub in image_path for sub in HOT_CORE_SUBSTRS)


def cave_tier(image_path):
    """0 = clean Framework/PrivateFramework, 1 = other non-core dylib, 2 = hot core runtime lib."""
    if is_hot_core_lib(image_path):
        return 2
    if "/Frameworks/" in image_path or "/PrivateFrameworks/" in image_path:
        return 0
    return 1


def rel32_ok(src, dst):
    d = dst - src
    return -0x80000000 <= d <= 0x7FFFFFFF


def extract_quartzcore(f, maps, qc_segs, syms, allow_live_patched=False):
    qstart, qsize = qc_segs["__TEXT"]
    qdata = read_vm(f, maps, qstart, qsize)

    # finish_every: 41 F6 87 <off1:u32> 04 75 0B 41 C7 87 <off2:u32> <imm:u32>, off2 == off1 + 3
    # Stock imm is 0x80; live-patched local cache may have imm == 0x0.
    finish_hits = []
    pos = 0
    while True:
        idx = qdata.find(b"\x41\xf6\x87", pos)
        if idx == -1 or idx + 21 > len(qdata):
            break
        if qdata[idx + 7 : idx + 13] == b"\x04\x75\x0b\x41\xc7\x87":
            off1 = struct.unpack_from("<I", qdata, idx + 3)[0]
            off2 = struct.unpack_from("<I", qdata, idx + 13)[0]
            imm = struct.unpack_from("<I", qdata, idx + 17)[0]
            if off1 < 0x10000 and off2 == off1 + 3 and (imm == 0x80 or (allow_live_patched and imm == 0x0)):
                hit_addr = qstart + idx
                if (hit_addr & 0xFFF) + 21 > 0x1000:
                    raise RuntimeError(f"QuartzCore finish_every pattern at {hex(hit_addr)} crosses 4KB page boundary!")
                finish_hits.append({
                    "addr": hex(hit_addr),
                    "flag_off": off1,
                    "val_off": off2,
                    "imm": imm,
                    "live_patched": (imm != 0x80),
                })
        pos = idx + 1

    # flush_every inside CA::OGL::Context::Context()
    ctx = syms.get("__ZN2CA3OGL7ContextC2Ev")
    flush_info = None
    if ctx:
        cbuf = read_vm(f, maps, ctx, 0x300)
        # Pattern: B8 00 00 80 3F  89 87 <offA:u32>  C7 87 <offB:u32> <imm32>  C7 87 <offC:u32>
        idx = cbuf.find(b"\xb8\x00\x00\x80\x3f\x89\x87")
        if idx != -1 and idx + 27 <= len(cbuf):
            if cbuf[idx + 11 : idx + 13] == b"\xc7\x87" and cbuf[idx + 21 : idx + 23] == b"\xc7\x87":
                off_a = struct.unpack_from("<I", cbuf, idx + 7)[0]
                off_b = struct.unpack_from("<I", cbuf, idx + 13)[0]
                imm = struct.unpack_from("<I", cbuf, idx + 17)[0]
                off_c = struct.unpack_from("<I", cbuf, idx + 23)[0]
                if not (off_a < 0x10000 and off_b < 0x10000 and off_c < 0x10000):
                    raise RuntimeError(f"QuartzCore flush_every struct offset >= 0x10000: {hex(off_a)}, {hex(off_b)}, {hex(off_c)}")
                if imm == 0x40 or allow_live_patched:
                    flush_addr = ctx + idx
                    if (flush_addr & 0xFFF) + 27 > 0x1000:
                        raise RuntimeError(f"QuartzCore flush_every pattern at {hex(flush_addr)} crosses 4KB page boundary!")
                    flush_info = {
                        "addr": hex(flush_addr),
                        "off_a": off_a,
                        "off_b": off_b,
                        "off_c": off_c,
                        "imm": imm,
                        "live_patched": (imm != 0x40),
                    }

    return {
        "finish_every": {
            "hits": finish_hits,
            "count": len(finish_hits),
            "addr": finish_hits[0]["addr"] if finish_hits else None,
            "flag_off": finish_hits[0]["flag_off"] if finish_hits else None,
            "val_off": finish_hits[0]["val_off"] if finish_hits else None,
            "imm": finish_hits[0]["imm"] if finish_hits else None,
            "live_patched": finish_hits[0]["live_patched"] if finish_hits else False,
        },
        "flush_every": flush_info,
    }


def extract_ingestion(f, maps, syms, allow_live_patched):
    ing = syms["__ZN2WS7Updater14defenestrator3L30ca_window_prep_ingestion_phaseEP9CGXWindowRNS0_11UpdateStateER27WSCAContextScopeTransaction"]
    once = syms["__ZZL26UseCAWindowLayerFlatteningvE4once"]
    scref = syms["___sessionControlRef"]
    chg = syms["__ZNK20FlatteningPolicyData15change_detectedER22FlatteningPolicyReason"]

    buf = read_vm(f, maps, ing, 0x6000)
    insns = parse_objdump_lines(disass_bytes(buf, ing))

    # 1. Detect recReg and winRecOff from prologue: movq 0x18(%rdi), %r14|%rbx
    rec_reg = None
    win_rec_off = None
    win_regs = {"%rdi"}
    win_spill_off = None
    for addr, b, asm in insns[:200]:
        if rec_reg is None:
            m = re.match(r"movq\s+0x([0-9a-f]+)\(%rdi\),\s*(%r\w+)$", asm)
            if m:
                win_rec_off = int(m.group(1), 16)
                rec_reg = m.group(2)
        m = re.match(r"movq\s+(%r\w+),\s*(%r\w+)$", asm)
        if m:
            src, dst = m.group(1), m.group(2)
            if src in win_regs and dst != "%rsp":
                win_regs.add(dst)
            elif dst in win_regs and src not in win_regs:
                win_regs.discard(dst)
        if win_spill_off is None:
            m2 = re.match(r"movq\s+(%r\w+),\s*(-0x[0-9a-f]+)\(%rbp\)$", asm)
            if m2 and m2.group(1) in win_regs:
                win_spill_off = int(m2.group(2), 16)
        if asm.startswith("call"):
            win_regs.difference_update({"%rax", "%rcx", "%rdx", "%rsi", "%rdi", "%r8", "%r9", "%r10", "%r11"})

    if rec_reg not in ("%r14", "%rbx"):
        raise RuntimeError(f"Unsupported rec register in ca_window_prep_ingestion_phase: {rec_reg}")
    rec_reg_id = 0 if rec_reg == "%r14" else 1
    reg_esc = re.escape(rec_reg)

    # 2. Find fzFlat: FIRST cmpq $-1, UseCAWindowLayerFlattening()::once(%rip)
    flat_hits = []
    for idx, (addr, b, asm) in enumerate(insns):
        if len(b) == 8 and b[0:3] == b"\x48\x83\x3d" and b[7] == 0xFF:
            rel = struct.unpack_from("<i", b, 3)[0]
            if addr + 8 + rel == once:
                nxt = insns[idx + 1] if idx + 1 < len(insns) else (0, b"", "")
                flat_hits.append((idx, addr, b, asm, nxt))

    live_flat_patched = False
    flat_site = None
    # Check if the first convergence flat site was already live-patched (E9 rel32 90 90 90 0F 85 ...)
    # On unpatched builds there are 2 cmpq hits (+9546 and +10110 on 25G, +8469 and +9005 on 25D).
    # On live-patched 25G72, the first one (+9546) is replaced by E9 <rel32> 90 90 90, leaving only +10110.
    if allow_live_patched:
        first_cmp_off = (flat_hits[0][1] - ing) if flat_hits else 999999
        for off in range(6000, min(first_cmp_off, len(buf) - 16)):
            if buf[off] == 0xE9 and buf[off + 5 : off + 10] == b"\x90\x90\x90\x0f\x85":
                addr = ing + off
                # Reconstruct exact stock 8-byte cmpq $-1, once(%rip) + unchanged bytes [8:16]
                rel = once - (addr + 8)
                stock8 = b"\x48\x83\x3d" + struct.pack("<i", rel) + b"\xff"
                pat16 = stock8 + buf[off + 8 : off + 16]
                live_pat16 = buf[off : off + 16]
                flat_site = {
                    "addr": addr,
                    "offset": off,
                    "insn_len": 8,
                    "resume_addr": addr + 8,
                    "pattern": pat16,
                    "live_pattern": live_pat16,
                    "live_patched": True,
                }
                live_flat_patched = True
                break

    if flat_site is None:
        if not flat_hits:
            raise RuntimeError("No cmpq $-1, UseCAWindowLayerFlattening()::once(%rip) found")
        idx, addr, b, asm, nxt = flat_hits[0]
        if not nxt[1].startswith(b"\x0f\x85"):
            raise RuntimeError(f"Expected jne after fzFlat at {hex(addr)}, got: {nxt[2]}")
        off = addr - ing
        flat_site = {
            "addr": addr,
            "offset": off,
            "insn_len": 8,
            "resume_addr": addr + 8,
            "pattern": buf[off : off + 16],
            "live_patched": False,
        }

    flat_off = flat_site["offset"]

    # 3. Find fzApply: FIRST cmpl $0x0, <disp32>(%recReg) after fzFlat
    apply_site = None
    rec_dirty_off = None
    expected_apply_len = 8 if rec_reg == "%r14" else 7
    for idx, (addr, b, asm) in enumerate(insns):
        off = addr - ing
        if not (flat_off < off < flat_off + 3000):
            continue
        m = re.match(rf"cmpl\s+\$0x0,\s*0x([0-9a-f]+)\({reg_esc}\)$", asm)
        if m and len(b) == expected_apply_len:
            rec_dirty_off = int(m.group(1), 16)
            apply_site = {
                "addr": addr,
                "offset": off,
                "insn_len": len(b),
                "resume_addr": addr + len(b),
                "pattern": buf[off : off + 16],
                "asm": asm,
            }
            break
    if apply_site is None:
        raise RuntimeError(f"Failed to locate fzApply cmpl $0x0, disp({rec_reg}) after fzFlat")

    apply_off = apply_site["offset"]

    # 4. Extract & verify ALL rec struct offsets from disassembly around fzFlat..fzApply
    rec_mode_off = None
    rec_flags0_off = None
    rec_policy_off = None
    rec_prev_d_off = None
    rec_prev_r_off = None
    rec_decision_off = None
    rec_reason_off = None
    rec_now_off = None

    # 4a. recModeOff: cmpq <off>(%recReg), %rax followed shortly by movq %rax, <off>(%recReg)
    # 4b. recFlags0Off: movzwl <off>(%recReg), %eax followed shortly by movw %ax, <off>(%recReg)
    # 4c. recPrevDOff / recPrevROff: leaq <prevD>(%recReg), %rdi; movb <prevD>(%recReg), ...; movl <prevR>(%recReg), ...
    for idx, (addr, b, asm) in enumerate(insns):
        off = addr - ing
        if flat_off <= off < apply_off:
            if rec_mode_off is None:
                m = re.match(rf"cmpq\s+0x([0-9a-f]+)\({reg_esc}\),\s*%rax$", asm)
                if m:
                    cand = int(m.group(1), 16)
                    for j in range(idx + 1, min(idx + 6, len(insns))):
                        if re.match(rf"movq\s+%rax,\s*0x{cand:x}\({reg_esc}\)$", insns[j][2]):
                            rec_mode_off = cand
                            break
            if rec_flags0_off is None:
                m = re.match(rf"movzwl\s+0x([0-9a-f]+)\({reg_esc}\),\s*(%e\w+)$", asm)
                if m:
                    cand = int(m.group(1), 16)
                    for j in range(idx + 1, min(idx + 8, len(insns))):
                        if re.match(rf"movw\s+%[a-z0-9]+,\s*0x{cand:x}\({reg_esc}\)$", insns[j][2]):
                            rec_flags0_off = cand
                            break
            if rec_prev_d_off is None:
                m = re.match(rf"leaq\s+0x([0-9a-f]+)\({reg_esc}\),\s*%rdi$", asm)
                if m:
                    cand = int(m.group(1), 16)
                    nxt_window = " | ".join(insns[j][2] for j in range(idx + 1, min(idx + 6, len(insns))))
                    if f"0x{cand:x}({rec_reg})" in nxt_window and f"0x{cand + 4:x}({rec_reg})" in nxt_window:
                        rec_prev_d_off = cand
                        rec_prev_r_off = cand + 4

    # 4d. recPolicyOff: leaq <off>(%recReg), %reg where %reg is passed as %rdi to change_detected
    chg_arg_regs = set()
    for idx, (addr, b, asm) in enumerate(insns):
        if len(b) == 5 and b[0] == 0xE8:
            rel = struct.unpack_from("<i", b, 1)[0]
            if addr + 5 + rel == chg:
                for j in range(max(0, idx - 5), idx):
                    m = re.match(r"movq\s+(%r\w+),\s*%rdi$", insns[j][2])
                    if m:
                        chg_arg_regs.add(m.group(1))
    for addr, b, asm in insns:
        off = addr - ing
        if off < flat_off:
            m = re.match(rf"leaq\s+0x([0-9a-f]+)\({reg_esc}\),\s*(%r\w+)$", asm)
            if m and m.group(2) in chg_arg_regs:
                rec_policy_off = int(m.group(1), 16)
                break

    # 4e. recDecisionOff & recReasonOff: movb $0x1, <dec>(%recReg) followed by movl $..., <dec+4>(%recReg)
    for idx, (addr, b, asm) in enumerate(insns):
        off = addr - ing
        if off < flat_off:
            m = re.match(rf"movb\s+\$0x1,\s*0x([0-9a-f]+)\({reg_esc}\)$", asm)
            if m and idx + 1 < len(insns):
                cand = int(m.group(1), 16)
                m2 = re.match(rf"movl\s+\$0x[0-9a-f]+,\s*0x([0-9a-f]+)\({reg_esc}\)", insns[idx + 1][2])
                if m2 and int(m2.group(1), 16) == cand + 4:
                    rec_decision_off = cand
                    rec_reason_off = cand + 4
                    break

    # 4f. recNowOff: movsd %xmm0, <off>(%recReg) in the flattening block (between policy lea and fzFlat)
    for addr, b, asm in insns:
        off = addr - ing
        if 5000 <= off < flat_off:
            m = re.match(rf"movsd\s+%xmm0,\s*0x([0-9a-f]+)\({reg_esc}\)$", asm)
            if m:
                cand = int(m.group(1), 16)
                if rec_decision_off is None or abs(cand - rec_decision_off) <= 0x40:
                    rec_now_off = cand
                    break

    # Cross-check recDirtyOff with orl %eax, <dirty>(%recReg) between flat_off and apply_off
    dirty_or_seen = any(
        re.match(rf"orl\s+%eax,\s*0x{rec_dirty_off:x}\({reg_esc}\)$", asm)
        for addr, _, asm in insns
        if flat_off <= addr - ing < apply_off
    )
    if not dirty_or_seen:
        raise RuntimeError(f"recDirtyOff {hex(rec_dirty_off)} not corroborated by orl after fzFlat")

    # 5. Extract sessionControlRef -> expose & pkg->spaceSwipe offsets
    pkg_swipe_off = None
    session_a_off = None
    pkg_off = None
    expose_off = None
    expose_f0 = None
    expose_f1 = None
    for idx, (addr, b, asm) in enumerate(insns):
        if len(b) >= 7 and b[0] in (0x48, 0x4C) and b[1] == 0x8B and (b[2] & 0xC7) == 0x05:
            rel = struct.unpack_from("<i", b, 3)[0]
            if addr + 7 + rel == scref:
                ctx = [x[2] for x in insns[idx : idx + 12]]
                joined = "\n".join(ctx)
                # Space swipe block: 0x20 -> 0xd8 -> movq <swipe>(%reg), %rdx; testq %rdx, %rdx; setne
                m_sw = re.search(
                    r"movq\s+0x([0-9a-f]+)\(%r\w+\),\s*%rax.*?movq\s+0x([0-9a-f]+)\(%rax\),\s*%rax.*?movq\s+0x([0-9a-f]+)\(%rax\),\s*%rdx",
                    joined,
                    re.S,
                )
                if m_sw and "setne" in joined:
                    session_a_off = int(m_sw.group(1), 16)
                    pkg_off = int(m_sw.group(2), 16)
                    pkg_swipe_off = int(m_sw.group(3), 16)
                # Expose block: 0x20 -> 0x90 -> cmpq $0x0, 0xe8(%rax); jne; cmpq $0x0, 0xe0(%rax)
                m_ex = re.search(
                    r"movq\s+0x([0-9a-f]+)\(%rax\),\s*%rax.*?movq\s+0x([0-9a-f]+)\(%rax\),\s*%rax.*?cmpq\s+\$0x0,\s*0x([0-9a-f]+)\(%rax\).*?cmpq\s+\$0x0,\s*0x([0-9a-f]+)\(%rax\)",
                    joined,
                    re.S,
                )
                if m_ex and int(m_ex.group(3), 16) in (0xE8, 0xE0):
                    expose_off = int(m_ex.group(2), 16)
                    o1, o2 = int(m_ex.group(3), 16), int(m_ex.group(4), 16)
                    expose_f0, expose_f1 = min(o1, o2), max(o1, o2)

    rec_offsets = {
        "dirty": rec_dirty_off,
        "mode": rec_mode_off,
        "flags0": rec_flags0_off,
        "flags1": (rec_flags0_off + 1) if rec_flags0_off is not None else None,
        "policy": rec_policy_off,
        "prev_d": rec_prev_d_off,
        "prev_r": rec_prev_r_off,
        "decision": rec_decision_off,
        "reason": rec_reason_off,
        "now": rec_now_off,
    }
    missing_rec = [k for k, v in rec_offsets.items() if v is None]
    if missing_rec:
        raise RuntimeError(f"Failed to verify rec offsets: {missing_rec}")
    if win_spill_off is None:
        raise RuntimeError("Failed to verify winSpillOff in ca_window_prep_ingestion_phase")
    if pkg_swipe_off is None:
        raise RuntimeError("Failed to verify pkg->spaceSwipe offset in ca_window_prep_ingestion_phase")
    expected_fixed = {
        "win_rec_off": (win_rec_off, 0x18),
        "session_a_off": (session_a_off, 0x20),
        "pkg_off": (pkg_off, 0xD8),
        "expose_off": (expose_off, 0x90),
        "expose_f0": (expose_f0, 0xE0),
        "expose_f1": (expose_f1, 0xE8),
    }
    for name, (actual, want) in expected_fixed.items():
        if actual is None or actual != want:
            raise RuntimeError(f"blob.c hardcoded invariant mismatch for {name}: got {actual}, expected {hex(want)}")

    return {
        "rec_reg": rec_reg.lstrip("%"),
        "rec_reg_id": rec_reg_id,
        "win_rec_off": win_rec_off,
        "win_spill_off": win_spill_off,
        "rec": rec_offsets,
        "pkg_swipe_off": pkg_swipe_off,
        "session_a_off": session_a_off,
        "pkg_off": pkg_off,
        "expose_off": expose_off,
        "expose_f0": expose_f0,
        "expose_f1": expose_f1,
        "flat_site": flat_site,
        "apply_site": apply_site,
        "live_flat_patched": live_flat_patched,
    }


def extract_present_update(f, maps, syms):
    pu = syms["__ZN2WS8Displays9CDDisplay14present_updateERNS0_6UpdateENS0_8SyncTypeE"]
    rt = syms["_SLSCurrentRealTime"]
    buf = read_vm(f, maps, pu, 0x400)
    insns = parse_objdump_lines(disass_bytes(buf, pu))

    # Verify r14 = this
    r14_this = any(re.match(r"movq\s+%rdi,\s*%r14$", asm) for _, _, asm in insns[:20])
    if not r14_this:
        raise RuntimeError("CDDisplay::present_update did not save %rdi -> %r14 in prologue")

    now_hits = []
    for idx, (addr, b, asm) in enumerate(insns):
        if len(b) == 5 and b[0] == 0xE8:
            rel = struct.unpack_from("<i", b, 1)[0]
            if addr + 5 + rel == rt:
                off = addr - pu
                now_hits.append((addr, off))
    if len(now_hits) != 1:
        raise RuntimeError(f"Expected 1 SLSCurrentRealTime call in present_update, found {len(now_hits)}")

    now_addr, now_off = now_hits[0]
    # ahPresent sits 14 bytes before ahNow: cvtss2sd rip(%rip), %xmm1 (8B); subsd %xmm1, %xmm0 (4B); jmp +5 (2B)
    pres_off = now_off - 14
    pres_addr = pu + pres_off
    pres_bytes14 = buf[pres_off : pres_off + 14]
    if not (
        pres_bytes14[0:4] == b"\xf3\x0f\x5a\x0d"
        and pres_bytes14[8:12] == b"\xf2\x0f\x5c\xc1"
        and pres_bytes14[12:14] == b"\xeb\x05"
    ):
        raise RuntimeError(
            f"Unexpected ahPresent bytes at +{pres_off} ({hex(pres_addr)}): {pres_bytes14.hex()}"
        )

    return {
        "this_reg": "r14",
        "ah_present": {
            "addr": pres_addr,
            "offset": pres_off,
            "insn_len": 12,
            "pattern": pres_bytes14,
            "bytes16": buf[pres_off : pres_off + 16],
        },
        "ah_now": {
            "addr": now_addr,
            "offset": now_off,
            "pattern": buf[now_off : now_off + 16],
        },
    }


def extract_getters(f, maps, syms):
    # 1. CGXWindow::level via _WSWindowGetLevel
    wl = syms["_WSWindowGetLevel"]
    wl_insns = parse_objdump_lines(disass_bytes(read_vm(f, maps, wl, 0x40), wl))
    win_level_off = None
    for _, _, asm in wl_insns:
        m = re.match(r"movl\s+0x([0-9a-f]+)\(%rdi\),\s*%eax$", asm)
        if m:
            win_level_off = int(m.group(1), 16)
            break

    # 2. pkg->draggedId via __ZL22_forciblyEndWindowDragv
    fd = syms["__ZL22_forciblyEndWindowDragv"]
    fd_insns = parse_objdump_lines(disass_bytes(read_vm(f, maps, fd, 0x60), fd))
    pkg_dragged_off = None
    fd_text = "\n".join(x[2] for x in fd_insns)
    m_dr = re.search(
        r"movq\s+0x20\(%rax\),\s*%rax.*?movq\s+0xd8\(%rax\),\s*(%r\w+).*?movl\s+0x([0-9a-f]+)\(\1\),\s*%edi",
        fd_text,
        re.S,
    )
    if m_dr:
        pkg_dragged_off = int(m_dr.group(2), 16)

    # 3. CGXWindow::mesh via CGXWindow::set_mesh_warp
    mw = syms["__ZN9CGXWindow13set_mesh_warpEP13CGXConnectionjjPKf"]
    mw_insns = parse_objdump_lines(disass_bytes(read_vm(f, maps, mw, 0x300), mw))
    win_mesh_off = None
    for _, _, asm in mw_insns:
        m = re.match(r"movq\s+\$0x0,\s*0x(8[0-9a-f]{2})\(%r\w+\)$", asm)
        if m:
            win_mesh_off = int(m.group(1), 16)
            break

    # 4. CGXWindow::transform (+0x498) & move (+0x4f8) via __XGetWindowTransform
    xt = syms["__XGetWindowTransform"]
    xt_insns = parse_objdump_lines(disass_bytes(read_vm(f, maps, xt, 0x200), xt))
    seen_key = False
    xform_offs = []
    for _, _, asm in xt_insns:
        if "$0x7fffff00" in asm:
            seen_key = True
            continue
        if seen_key:
            m = re.search(r"0x(4[0-9a-f]{2})\(%r\w+\)", asm)
            if m:
                xform_offs.append(int(m.group(1), 16))
    win_transform_off = min(xform_offs) if xform_offs else None
    win_move_off = max(xform_offs) if xform_offs else None

    if win_level_off != 0x20:
        raise RuntimeError(f"Unexpected CGXWindow level offset: {win_level_off}")
    if pkg_dragged_off is None:
        raise RuntimeError("Failed to extract pkg->draggedId offset from _forciblyEndWindowDrag")
    if win_mesh_off != 0x878:
        raise RuntimeError(f"Unexpected CGXWindow mesh offset: {win_mesh_off}")
    if win_transform_off != 0x498 or win_move_off != 0x4F8:
        raise RuntimeError(
            f"Unexpected CGXWindow transform/move offsets: {win_transform_off}/{win_move_off}"
        )

    return {
        "win_level_off": win_level_off,
        "pkg_dragged_off": pkg_dragged_off,
        "win_mesh_off": win_mesh_off,
        "win_transform_off": win_transform_off,
        "win_move_off": win_move_off,
    }


def collect_cave_candidates(f, hdr_info, images, sl_base, min_cave_bytes, site_addrs):
    t_start, t_size, t_foff, _, _ = hdr_info["maps"][0]
    t_end = t_start + t_size
    cands = []
    for i, (s, e, im) in enumerate(images):
        if "/SkyLight" in im or "/QuartzCore" in im:
            continue
        if e <= s:
            continue
        page_start = (e - 1) & ~0xFFF
        page_end = page_start + 0x1000
        if page_start < s or page_end > t_end:
            continue
        if i + 1 < len(images) and images[i + 1][0] < page_end:
            continue
        f.seek(t_foff + (page_start - t_start))
        page = f.read(0x1000)
        if len(page) != 0x1000:
            continue
        last_nz = 0xFFF
        while last_nz >= 0 and page[last_nz] == 0:
            last_nz -= 1
        if last_nz < 15:
            continue
        raw_end = max(e, page_start + last_nz + 1)
        cave_start = (raw_end + 15) & ~15
        cave_size = page_end - cave_start
        if cave_size < min_cave_bytes:
            continue
        if any(page[cave_start - page_start :]):
            continue
        # Verify signed int32 rel32 reachability (accounting for 5-byte jmp/call next-RIP)
        if not all(
            rel32_ok(sa + 5, cave_start)
            and rel32_ok(sa + 5, page_end)
            and rel32_ok(cave_start + 5, sa)
            and rel32_ok(page_end + 5, sa)
            for sa in site_addrs
        ):
            continue
        sig_off = last_nz - 15
        if sig_off + 16 >= (cave_start - page_start):
            continue   # keep >= 1 guard/NUL byte between signature and caveStart
        sig_addr = page_start + sig_off
        sig = page[sig_off : sig_off + 16]
        if sig == b"\x00" * 16:
            continue
        cands.append({
            "image": im,
            "tier": cave_tier(im),
            "dist": abs(page_start - sl_base),
            "page_start": page_start,
            "static_addr": sig_addr,
            "page_off": sig_off,
            "cave_start": cave_start,
            "cave_size": cave_size,
            "pattern": sig,
        })

    cands.sort(key=lambda c: (c["tier"], c["dist"]))
    return cands


def measure_skylight_tail_cave(f, maps, sl_segs):
    sstart, ssize = sl_segs["__TEXT"]
    if ssize <= 0:
        return 0
    send = sstart + ssize
    page_start = (send - 1) & ~0xFFF
    page_end = page_start + 0x1000
    page = read_vm(f, maps, page_start, 0x1000)
    last_nz = 0xFFF
    while last_nz >= 0 and page[last_nz] == 0:
        last_nz -= 1
    raw_end = max(send, page_start + last_nz + 1)
    cave_aligned = (raw_end + 15) & ~15
    return max(0, page_end - cave_aligned)


def make_site_entry(static_addr, cache_base, pattern_bytes, extra=None):
    page_off = static_addr & 0xFFF
    file_off = (static_addr - cache_base) & ~0xFFF
    if page_off + len(pattern_bytes) > 0x1000:
        raise RuntimeError(
            f"Site pattern at {hex(static_addr)} (pageOff={hex(page_off)}, len={len(pattern_bytes)}) crosses 4KB page boundary!"
        )
    entry = {
        "static_addr": hex(static_addr),
        "page_off": hex(page_off),
        "file_off": hex(file_off),
        "pattern_hex": pattern_bytes.hex(),
        "pattern_len": len(pattern_bytes),
    }
    if extra:
        entry.update(extra)
    return entry


def extract_profile(dsc_path, build, os_version_override=None, min_cave_bytes=DEFAULT_MIN_CAVE, allow_live_patched=False):
    t0 = time.time()
    hdr_info = parse_dsc_header(dsc_path)
    ipsw_info = get_ipsw_header_info(dsc_path)
    maps = hdr_info["maps"]
    cache_base = maps[0][0]
    if cache_base != EXPECTED_CACHE_BASE:
        raise RuntimeError(f"Unexpected cacheBase {hex(cache_base)} (expected {hex(EXPECTED_CACHE_BASE)})")
    text_map_end = cache_base + maps[0][1]

    if ipsw_info.get("uuid") and ipsw_info["uuid"] != hdr_info["uuid"]:
        raise RuntimeError(f"UUID mismatch: header={hdr_info['uuid']} vs ipsw={ipsw_info['uuid']}")

    sl_segs = parse_image_segments(dsc_path, "SkyLight")
    qc_segs = parse_image_segments(dsc_path, "QuartzCore")
    syms = resolve_symbols(dsc_path)

    sl_base, sl_size = sl_segs["__TEXT"]

    with open(dsc_path, "rb") as f:
        # Verify SkyLight __dso_handle is a 64-bit Mach-O header
        sl_hdr = read_vm(f, maps, sl_base, 4)
        if struct.unpack("<I", sl_hdr)[0] != 0xFEEDFACF:
            raise RuntimeError(f"SkyLight __TEXT base {hex(sl_base)} does not start with MH_MAGIC_64")

        # Locate FZ_PROBE_FORMAT inside SkyLight __TEXT (must occur exactly once)
        sl_data = read_vm(f, maps, sl_base, sl_size)
        pidx = sl_data.find(PROBE_STR)
        if pidx == -1:
            raise RuntimeError("FZ_PROBE_FORMAT string not found in SkyLight __TEXT")
        if sl_data.find(PROBE_STR, pidx + 1) != -1:
            raise RuntimeError("FZ_PROBE_FORMAT string occurs more than once in SkyLight __TEXT")
        probe_format_addr = sl_base + pidx

        # Assemble & verify all 15 runtime symbols
        runtime_syms = {
            "mach_vm_region": syms.get("_mach_vm_region"),
            "mach_vm_allocate": syms.get("_mach_vm_allocate"),
            "mach_absolute_time": syms.get("_mach_absolute_time"),
            "mach_task_self": syms.get("_mach_task_self_"),
            "os_log_impl": syms.get("__os_log_impl"),
            "kCAWindowLayerFlattenModeAlways": syms.get("_kCAWindowLayerFlattenModeAlways"),
            "SLSCurrentRealTime": syms.get("_SLSCurrentRealTime"),
            "WSDisplayScheduleGetNextVBL": syms.get("_WSDisplayScheduleGetNextVBL"),
            "sessionControlRef": syms.get("___sessionControlRef"),
            "default_log": syms.get("_default_log"),
            "probe_format": probe_format_addr,
            "flat_once": syms.get("__ZZL26UseCAWindowLayerFlatteningvE4once"),
            "change_detected": syms.get("__ZNK20FlatteningPolicyData15change_detectedER22FlatteningPolicyReason"),
            "ca_prepare_begin_window_update": syms.get("__ZN2WS7Updater14defenestrator3L30ca_prepare_begin_window_updateEP9CGXWindowRNS0_11UpdateStateEb"),
            "skylight_dso_handle": sl_base,
        }
        missing_syms = [k for k, v in runtime_syms.items() if not v]
        if missing_syms:
            raise RuntimeError(f"Missing required runtime symbols: {missing_syms}")

        # 1. Call sites in prepare_coreanimation
        prep = syms["__ZN2WS7UpdaterL21prepare_coreanimationERNS0_11UpdateStateE17CGXWindowSubArray"]
        callee = runtime_syms["ca_prepare_begin_window_update"]
        prep_buf = read_vm(f, maps, prep, 0x6000)
        raw_calls = []
        for i in range(len(prep_buf) - 16):
            if prep_buf[i] == 0xE8:
                rel = struct.unpack_from("<i", prep_buf, i + 1)[0]
                if prep + i + 5 + rel == callee:
                    raw_calls.append((prep + i, i, prep_buf[i : i + 16]))
        if not (1 <= len(raw_calls) <= 3):
            raise RuntimeError(f"Expected 1..3 prepare_coreanimation call sites, found {len(raw_calls)}")

        # 2. Ingestion phase (fzFlat, fzApply, recReg, winSpillOff, rec offsets, pkg swipe)
        ing_res = extract_ingestion(f, maps, syms, allow_live_patched)

        # 3. Present update (ahPresent, ahNow)
        pu_res = extract_present_update(f, maps, syms)

        # 4. Getters (CGXWindow offsets + pkg->draggedId)
        get_res = extract_getters(f, maps, syms)

        # 5. QuartzCore finish_every / flush_every verification
        qc_res = extract_quartzcore(f, maps, qc_segs, syms, allow_live_patched=allow_live_patched)

        # 6. Measure SkyLight tail cave (informational) & collect fallback cave candidates
        sl_tail_cave = measure_skylight_tail_cave(f, maps, sl_segs)
        images = list_main_text_images(dsc_path, hdr_info)
        site_addrs = (
            [a for a, _, _ in raw_calls]
            + [
                ing_res["apply_site"]["addr"],
                ing_res["apply_site"]["resume_addr"],
                ing_res["flat_site"]["addr"],
                ing_res["flat_site"]["resume_addr"],
                pu_res["ah_present"]["addr"],
                pu_res["ah_now"]["addr"],
            ]
        )
        cave_cands = collect_cave_candidates(f, hdr_info, images, sl_base, min_cave_bytes, site_addrs)
        if not cave_cands:
            raise RuntimeError(f"No fallback cave candidate >= {min_cave_bytes} bytes found in main __TEXT")

    # 7. CRITICAL UNIQUENESS CHECK across ALL 7 shared cache files
    cache_files = discover_cache_files(dsc_path)
    if len(cache_files) < 7:
        print(
            f"[{build}] WARNING: expected 7 shared cache files, found {len(cache_files)}",
            file=sys.stderr,
            flush=True,
        )

    site_pats = {}
    for idx, (_, _, pat) in enumerate(raw_calls):
        site_pats[f"call_{idx}"] = pat
    site_pats["apply"] = ing_res["apply_site"]["pattern"]
    site_pats["flat"] = ing_res["flat_site"]["pattern"]
    if ing_res["live_flat_patched"]:
        site_pats["flat_live"] = ing_res["flat_site"]["live_pattern"]
    site_pats["ah_present"] = pu_res["ah_present"]["pattern"]
    site_pats["ah_now"] = pu_res["ah_now"]["pattern"]

    chosen_cave = None
    site_counts = None
    batch_size = 12
    for start in range(0, len(cave_cands), batch_size):
        batch = cave_cands[start : start + batch_size]
        scan_map = dict(site_pats) if site_counts is None else {}
        for j, cand in enumerate(batch):
            scan_map[f"cave_{start + j}"] = cand["pattern"]
        print(
            f"[{build}] Scanning {len(cache_files)} cache files for {len(scan_map)} patterns "
            f"(cave batch {start}..{start + len(batch) - 1})...",
            file=sys.stderr,
            flush=True,
        )
        counts = scan_patterns_across_cache(cache_files, scan_map)
        if site_counts is None:
            site_counts = {k: counts[k] for k in site_pats}
        for j, cand in enumerate(batch):
            cnt = counts[f"cave_{start + j}"]
            if cnt == 1:
                chosen_cave = cand
                chosen_cave["uniqueness_count"] = cnt
                break
            else:
                print(
                    f"[{build}]   skipping cave candidate {cand['image']} (sig count={cnt} != 1)",
                    file=sys.stderr,
                    flush=True,
                )
        if chosen_cave is not None:
            break

    if chosen_cave is None:
        raise RuntimeError(f"No fallback cave candidate had a unique 16-byte signature across all {len(cache_files)} cache files")

    # Verify site uniqueness
    live_patched_notes = []
    if ing_res["live_flat_patched"]:
        live_patched_notes.append(
            f"fzFlat at {hex(ing_res['flat_site']['addr'])} was live-patched in local cache; "
            f"stock pattern reconstructed from once={hex(runtime_syms['flat_once'])} + trailing 8 live bytes"
        )
    if qc_res["finish_every"] and qc_res["finish_every"]["live_patched"]:
        live_patched_notes.append(
            f"QuartzCore finish_every at {qc_res['finish_every']['addr']} has live-patched imm={hex(qc_res['finish_every']['imm'])} (stock=0x80)"
        )
    if qc_res["flush_every"] and qc_res["flush_every"]["live_patched"]:
        live_patched_notes.append(
            f"QuartzCore flush_every at {qc_res['flush_every']['addr']} has live-patched imm={hex(qc_res['flush_every']['imm'])} (stock=0x40)"
        )
    if sl_tail_cave < 100 and allow_live_patched:
        live_patched_notes.append(
            f"Old SkyLight tail cave has only {sl_tail_cave} free bytes (live-patched on this Mac); "
            f"selected unpatched fallback cave in {chosen_cave['image']}"
        )

    all_sites_unique = True
    for k, cnt in site_counts.items():
        if k == "flat" and ing_res["live_flat_patched"]:
            # Stock fzFlat bytes must occur 0 times in live cache (the 1 stock location is patched in-place)
            # and the live-patched 16-byte pattern must occur exactly once.
            if cnt != 0 or site_counts.get("flat_live") != 1:
                all_sites_unique = False
        elif k == "flat_live":
            if cnt != 1:
                all_sites_unique = False
        else:
            if cnt != 1:
                all_sites_unique = False

    if not all_sites_unique:
        raise RuntimeError(f"Uniqueness check FAILED across {len(cache_files)} cache files: {site_counts}")

    # Build final structured profile
    calls_out = [
        make_site_entry(
            addr,
            cache_base,
            pat,
            {"func_offset": off, "uniqueness_count": site_counts[f"call_{idx}"]},
        )
        for idx, (addr, off, pat) in enumerate(raw_calls)
    ]

    apply_out = make_site_entry(
        ing_res["apply_site"]["addr"],
        cache_base,
        ing_res["apply_site"]["pattern"],
        {
            "func_offset": ing_res["apply_site"]["offset"],
            "insn_len": ing_res["apply_site"]["insn_len"],
            "resume_addr": hex(ing_res["apply_site"]["resume_addr"]),
            "asm": ing_res["apply_site"]["asm"],
            "uniqueness_count": site_counts["apply"],
        },
    )

    flat_out = make_site_entry(
        ing_res["flat_site"]["addr"],
        cache_base,
        ing_res["flat_site"]["pattern"],
        {
            "func_offset": ing_res["flat_site"]["offset"],
            "insn_len": ing_res["flat_site"]["insn_len"],
            "resume_addr": hex(ing_res["flat_site"]["resume_addr"]),
            "live_patched": ing_res["live_flat_patched"],
            "uniqueness_count": 1 if (ing_res["live_flat_patched"] and site_counts["flat"] == 0 and site_counts["flat_live"] == 1) else site_counts["flat"],
            "raw_scan_count": site_counts["flat"],
        },
    )

    ah_present_out = make_site_entry(
        pu_res["ah_present"]["addr"],
        cache_base,
        pu_res["ah_present"]["pattern"],
        {
            "func_offset": pu_res["ah_present"]["offset"],
            "insn_len": pu_res["ah_present"]["insn_len"],
            "bytes16_hex": pu_res["ah_present"]["bytes16"].hex(),
            "uniqueness_count": site_counts["ah_present"],
        },
    )

    ah_now_out = make_site_entry(
        pu_res["ah_now"]["addr"],
        cache_base,
        pu_res["ah_now"]["pattern"],
        {
            "func_offset": pu_res["ah_now"]["offset"],
            "uniqueness_count": site_counts["ah_now"],
        },
    )

    cave_out = make_site_entry(
        chosen_cave["static_addr"],
        cache_base,
        chosen_cave["pattern"],
        {
            "image": chosen_cave["image"],
            "page_start": hex(chosen_cave["page_start"]),
            "cave_start": hex(chosen_cave["cave_start"]),
            "cave_size": chosen_cave["cave_size"],
            "dist_from_skylight_mb": round((chosen_cave["page_start"] - sl_base) / 1e6, 2),
            "uniqueness_count": chosen_cave["uniqueness_count"],
            "skylight_tail_cave_size": sl_tail_cave,
        },
    )

    profile = {
        "schema_version": 1,
        "build": build,
        "os_version": os_version_override or ipsw_info.get("os_version", ""),
        "dsc_os_version": ipsw_info.get("os_version", ""),
        "cache_uuid": hdr_info["uuid"],
        "cache_base": hex(cache_base),
        "text_map_end": hex(text_map_end),
        "live_patched": bool(live_patched_notes),
        "live_patched_notes": live_patched_notes,
        "symbols": {k: hex(v) for k, v in runtime_syms.items()},
        "sites": {
            "calls": calls_out,
            "apply": apply_out,
            "flat": flat_out,
            "ah_present": ah_present_out,
            "ah_now": ah_now_out,
            "cave": cave_out,
        },
        "layout": {
            "rec_reg": ing_res["rec_reg"],
            "rec_reg_id": ing_res["rec_reg_id"],
            "win_spill_off": ing_res["win_spill_off"],
            "rec": ing_res["rec"],
            "pkg": {
                "dragged_id": get_res["pkg_dragged_off"],
                "space_swipe": ing_res["pkg_swipe_off"],
                "session_a_off": ing_res["session_a_off"],
                "expose_off": ing_res["expose_off"],
                "expose_f0": ing_res["expose_f0"],
                "expose_f1": ing_res["expose_f1"],
                "pkg_off": ing_res["pkg_off"],
            },
            "cgx_window": {
                "rec": ing_res["win_rec_off"],
                "level": get_res["win_level_off"],
                "transform": get_res["win_transform_off"],
                "move": get_res["win_move_off"],
                "mesh": get_res["win_mesh_off"],
            },
            "present_update": {
                "this_reg": pu_res["this_reg"],
            },
        },
        "quartzcore": qc_res,
        "verification": {
            "cache_file_count": len(cache_files),
            "all_15_symbols_resolved": len(runtime_syms) == 15,
            "all_sites_unique": all_sites_unique,
            "cave_size_ok": chosen_cave["cave_size"] >= min_cave_bytes,
            "rel32_ok": True,
            "page_bounds_ok": True,
            "qc_finish_every_unique": qc_res["finish_every"]["count"] == 1,
            "qc_flush_every_found": qc_res["flush_every"] is not None,
            "all_passed": (
                len(runtime_syms) == 15
                and all_sites_unique
                and chosen_cave["cave_size"] >= min_cave_bytes
                and qc_res["finish_every"]["count"] == 1
                and qc_res["flush_every"] is not None
            ),
            "elapsed_sec": round(time.time() - t0, 2),
        },
    }
    if not profile["verification"]["all_passed"]:
        raise RuntimeError(f"Profile verification failed for {build}: {profile['verification']}")
    return profile


# ---------------------------------------------------------------------------
# C++ FzBuildProfile emitter (--emit-cpp)
# ---------------------------------------------------------------------------

def _fmt_hex_bytes_padded16(hex_str):
    bs = bytes.fromhex(hex_str)
    if len(bs) > 16:
        raise ValueError(f"Pattern length {len(bs)} exceeds FzSite::find[16]")
    padded = bs + b"\x00" * (16 - len(bs))
    return ", ".join(f"0x{b:02X}" for b in padded)


def _fmt_site(site):
    return (
        f"{{{site['static_addr']}ULL, {site['page_off']}, {site['pattern_len']}, "
        f"{{{_fmt_hex_bytes_padded16(site['pattern_hex'])}}}}}"
    )


def emit_cpp(json_paths):
    profiles = []
    for p in json_paths:
        with open(p, "r") as f:
            profiles.append(json.load(f))

    lines = []
    lines.append("// Auto-generated by tools/extract_profile.py --emit-cpp")
    lines.append("// Builds: " + ", ".join(p["build"] for p in profiles))
    lines.append("// Layout matches CASyncFix/freeze_sites.hpp FzSite & FzBuildProfile (C11 / C++14 positional init).")
    lines.append("")
    lines.append("static const FzBuildProfile fzProfiles[] = {")
    for p in profiles:
        b = p["build"]
        s = p["sites"]
        sym = p["symbols"]
        lay = p["layout"]
        rec = lay["rec"]
        pkg = lay["pkg"]
        calls = s["calls"]
        reg_enum = "fzRegR14" if lay["rec_reg_id"] == 0 else "fzRegRbx"

        call_inits = []
        for idx in range(3):
            if idx < len(calls):
                call_inits.append(_fmt_site(calls[idx]))
            else:
                call_inits.append("{0ULL, 0, 0, {0}}")

        lines.append(f"    // {b} (macOS {p['os_version']}, UUID {p['cache_uuid']})")
        lines.append(f"    // Cave: {s['cave']['image']} ({s['cave']['cave_size']} B @ {s['cave']['cave_start']})")
        lines.append("    {")
        lines.append(f"        \"{b}\",")
        lines.append(f"        {p['cache_base']}ULL,")
        lines.append("        {")
        for ci in call_inits:
            lines.append(f"            {ci},")
        lines.append("        },")
        lines.append(f"        {len(calls)},")
        lines.append(f"        {_fmt_site(s['apply'])},")
        lines.append(f"        {_fmt_site(s['flat'])},")
        lines.append(f"        {_fmt_site(s['cave'])},")
        lines.append(f"        {_fmt_site(s['ah_present'])},")
        lines.append(f"        {_fmt_site(s['ah_now'])},")
        lines.append(f"        {s['cave']['cave_start']}ULL, {s['cave']['cave_size']}u,")
        lines.append(f"        {s['apply']['resume_addr']}ULL, {s['flat']['resume_addr']}ULL,")
        lines.append(f"        {reg_enum}, {lay['win_spill_off']},")
        lines.append(
            f"        {hex(rec['dirty'])}, {hex(rec['mode'])}, {hex(rec['flags0'])}, {hex(rec['flags1'])},"
        )
        lines.append(
            f"        {hex(rec['policy'])}, {hex(rec['prev_d'])}, {hex(rec['prev_r'])},"
        )
        lines.append(
            f"        {hex(rec['decision'])}, {hex(rec['reason'])}, {hex(rec['now'])},"
        )
        lines.append(
            f"        {hex(pkg['dragged_id'])}, {hex(pkg['space_swipe'])},"
        )
        lines.append(
            f"        {sym['mach_vm_region']}ULL, {sym['mach_vm_allocate']}ULL, "
            f"{sym['mach_absolute_time']}ULL, {sym['mach_task_self']}ULL,"
        )
        lines.append(
            f"        {sym['kCAWindowLayerFlattenModeAlways']}ULL, {sym['ca_prepare_begin_window_update']}ULL, "
            f"{sym['SLSCurrentRealTime']}ULL, {sym['WSDisplayScheduleGetNextVBL']}ULL,"
        )
        lines.append(
            f"        {sym['os_log_impl']}ULL, {sym['skylight_dso_handle']}ULL, "
            f"{sym['default_log']}ULL, {sym['probe_format']}ULL,"
        )
        lines.append(
            f"        {sym['sessionControlRef']}ULL, {sym['change_detected']}ULL, "
            f"{sym['flat_once']}ULL,"
        )
        lines.append("    },")
    lines.append("};")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# CLI entry point
# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description="Extract and verify CASyncFix macOS 26 build profiles.")
    ap.add_argument("--build", help="macOS build identifier (e.g. 25G76, 25G72)")
    ap.add_argument("--dsc", help="Path to local dyld_shared_cache_x86_64h (skips OTA download)")
    ap.add_argument("--out-json", help="Output JSON path (defaults to stdout)")
    ap.add_argument("--work-dir", help="Temp work directory for remote OTA DMG (default: /tmp/casync_re/<build>)")
    ap.add_argument("--ota-json", default=DEFAULT_OTA_JSON, help="AppleDB OTA JSON path")
    ap.add_argument("--min-cave-bytes", type=int, default=DEFAULT_MIN_CAVE, help="Minimum fallback cave size (default: 3600)")
    ap.add_argument("--keep-dmg", action="store_true", help="Do not delete temp DMG after extraction")
    ap.add_argument("--allow-live-patched", action="store_true", help="Allow live-patched local cache detection")
    ap.add_argument("--emit-cpp", nargs="+", metavar="JSON", help="Emit C++ FzBuildProfile initializers from profile JSON files")
    ap.add_argument("--out-cpp", help="Output file for --emit-cpp (defaults to stdout)")
    args = ap.parse_args()

    if args.emit_cpp:
        cpp = emit_cpp(args.emit_cpp)
        if args.out_cpp:
            os.makedirs(os.path.dirname(os.path.abspath(args.out_cpp)), exist_ok=True)
            with open(args.out_cpp, "w") as f:
                f.write(cpp)
        else:
            sys.stdout.write(cpp)
        return

    if not args.build:
        ap.error("--build is required unless --emit-cpp is specified")

    if args.dsc:
        allow_live = True if args.allow_live_patched or args.dsc.startswith("/System/") else False
        profile = extract_profile(
            args.dsc,
            args.build,
            min_cave_bytes=args.min_cave_bytes,
            allow_live_patched=allow_live,
        )
    else:
        work_dir = args.work_dir or f"/tmp/casync_re/{args.build}"
        mnt = os.path.join(work_dir, "mnt")
        dmg = None
        try:
            ver, dmg = fetch_and_unpack_dmg(args.build, work_dir, args.ota_json)
            dsc_path = mount_dmg(dmg, mnt)
            profile = extract_profile(
                dsc_path,
                args.build,
                os_version_override=ver,
                min_cave_bytes=args.min_cave_bytes,
                allow_live_patched=args.allow_live_patched,
            )
        finally:
            unmount_dmg(mnt)
            if not args.keep_dmg and os.path.exists(work_dir):
                shutil.rmtree(work_dir, ignore_errors=True)
                print(f"[{args.build}] Cleaned up {work_dir}", file=sys.stderr, flush=True)

    payload = json.dumps(profile, indent=2) + "\n"
    if args.out_json:
        os.makedirs(os.path.dirname(os.path.abspath(args.out_json)), exist_ok=True)
        with open(args.out_json, "w") as f:
            f.write(payload)
        print(
            f"[{args.build}] Wrote verified profile to {args.out_json} "
            f"(cave={profile['sites']['cave']['image']} {profile['sites']['cave']['cave_size']}B, "
            f"elapsed={profile['verification']['elapsed_sec']}s)",
            file=sys.stderr,
            flush=True,
        )
    else:
        sys.stdout.write(payload)


if __name__ == "__main__":
    main()
