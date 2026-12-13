#!/usr/bin/env python3
"""Scan ALL x86-64 ELF binaries & shared libraries in lapis system_a, vendor_a,
system_ext_a, AND all APEX payloads (excluding com.android.runtime and libcrypto.so
which are already replaced by Tremont-native/donor libs) for tzcnt (F3 0F BC) and
lzcnt (F3 0F BD) instructions — which silently execute as BSF/BSR without trapping
on Intel Jasper Lake / Tremont!

Patches every verified instruction site in-place to 0x06 (tzcnt) / 0x07 (lzcnt) #UD
traps handled by arch/x86/kernel/isa_emu_tremont.c, and packs all patched ELFs into
a single SELinux-labeled EROFS image (tzpatch.erofs) using lapis's exact
plat_file_contexts + vendor_file_contexts + system_ext_file_contexts.
"""
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import patch_tzcnt_lzcnt as P

LAPIS_SYS = "/work/out/donors/_lapis_sys"
LAPIS_VND = "/work/out/donors/_lapis_vnd"
LAPIS_EXT = "/work/out/donors/_lapis_sysext"
STAGE_MANIFEST = "/dist_stage/gbos/gbos/patched/MANIFEST"
OUT_IMG = "/out/tzpatch.erofs"
OUT_LIST = "/out/tzpatch.list"
OUT_APEX_LIST = "/out/tzpatch_apex.list"
WORK_ROOT = "/tmp/tzpatch_root"
APEX_EXTRACT_ROOT = "/tmp/tzpatch_apex_src"

# Never touch masked firmware tools
SKIP_BASENAMES = {
    "flashrom", "futility", "fwupd-binder", "fwupd_blocking_update",
    "fwupdmgr", "vpd", "gscd", "gsctool", "gscutil",
    "com.google.android.system.desktop.gscutil-executor",
}

# APEXes whose bionic/linker are already replaced by Tremont non-AVX donors
# (skip com.android.virt: 69 MB crosvm/pKVM guest VM bundle, unused on non-pKVM Tremont)
SKIP_APEX_PKGS = {"com.android.runtime", "com.android.virt"}

# Libraries/binaries inside APEXes that must NOT be bind-mounted from tzpatch.erofs:
# - libcrypto.so: already replaced by Tremont-compiled FIPS BoringSSL in MANIFEST
# - netbpfload: verifies /proc/self/exe st_dev == /apex/com.android.tethering/etc/bpf/*.o st_dev!
#   (its single lzcnt is only std::sort introsort depth limit, safe on Tremont; libbpf.so stays patched!)
SKIP_APEX_BASENAMES = {"libcrypto.so", "netbpfload"}


def is_elf64(path):
    """Return True iff path is an ELF64 x86-64 (EM_X86_64 = 62) regular file."""
    try:
        if os.path.islink(path) or not os.path.isfile(path):
            return False
        with open(path, "rb") as f:
            hdr = f.read(20)
        return len(hdr) == 20 and hdr[:4] == b"\x7fELF" and hdr[4] == 2 and hdr[18:20] == b"\x3e\x00"
    except OSError:
        return False


def quick_has_f3_0f_bc_bd(path):
    """Fast raw-byte prefilter: tzcnt/lzcnt MUST contain 0x0f 0xbc or 0x0f 0xbd."""
    try:
        data = open(path, "rb").read()
        return (b"\x0f\xbc" in data) or (b"\x0f\xbd" in data)
    except OSError:
        return False


def parse_apex_pkg_name(apex_path):
    """Extract protobuf field 1 (string name) from apex_manifest.pb inside an .apex."""
    with zipfile.ZipFile(apex_path) as z:
        if "apex_manifest.pb" in z.namelist():
            data = z.read("apex_manifest.pb")
            i = 0
            while i < len(data):
                tag = data[i]
                i += 1
                field_num = tag >> 3
                wire_type = tag & 7
                if wire_type == 0:  # varint
                    while i < len(data) and (data[i] & 0x80):
                        i += 1
                    i += 1
                elif wire_type == 2:  # length-delimited
                    length = 0
                    shift = 0
                    while i < len(data):
                        b = data[i]
                        i += 1
                        length |= (b & 0x7f) << shift
                        if not (b & 0x80):
                            break
                        shift += 7
                    val = data[i:i + length]
                    i += length
                    if field_num == 1:
                        return val.decode("utf-8", "ignore")
                elif wire_type == 1:
                    i += 8
                elif wire_type == 5:
                    i += 4
                else:
                    break
    return os.path.basename(apex_path).removesuffix(".apex")


def extract_all_apexes():
    """Extract all .apex payloads from system_a, vendor_a, system_ext_a into APEX_EXTRACT_ROOT."""
    shutil.rmtree(APEX_EXTRACT_ROOT, ignore_errors=True)
    os.makedirs(APEX_EXTRACT_ROOT, exist_ok=True)
    apex_dirs = [
        os.path.join(LAPIS_SYS, "system/apex"),
        os.path.join(LAPIS_VND, "apex"),
        os.path.join(LAPIS_EXT, "apex"),
    ]
    extracted = []
    seen_pkgs = set()
    for d in apex_dirs:
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".apex"):
                continue
            ap = os.path.join(d, fn)
            try:
                pkg = parse_apex_pkg_name(ap)
            except Exception:
                continue
            if pkg in SKIP_APEX_PKGS or pkg in seen_pkgs:
                continue
            seen_pkgs.add(pkg)
            with tempfile.TemporaryDirectory() as td:
                try:
                    with zipfile.ZipFile(ap) as z:
                        if "apex_payload.img" not in z.namelist():
                            continue
                        z.extract("apex_payload.img", td)
                except Exception:
                    continue
                img = os.path.join(td, "apex_payload.img")
                out = os.path.join(APEX_EXTRACT_ROOT, pkg)
                magic = open(img, "rb").read(2048)
                if len(magic) >= 1028 and magic[1024:1028] == b"\xe2\xe1\xf5\xe0":
                    subprocess.run(["fsck.erofs", f"--extract={out}", img],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                else:
                    os.makedirs(out, exist_ok=True)
                    subprocess.run(["debugfs", "-R", f"rdump / {out}", img],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if os.path.isdir(out):
                    extracted.append((pkg, out))
    return extracted


def process_one(item):
    src, rel, kind = item
    if not quick_has_f3_0f_bc_bd(src):
        return None
    dst = os.path.join(WORK_ROOT, rel)
    try:
        tz, lz = P.patch_elf(src, dst)
    except Exception as e:
        return ("ERR", rel, str(e), kind)
    if tz + lz == 0:
        try:
            os.unlink(dst)
        except OSError:
            pass
        return None
    # Normalize mode so non-root daemons (e.g. logd uid 1036, originally 0550 owned by logd:logd)
    # remain executable when repacked as root:root in tzpatch.erofs!
    is_exec = ("/bin/" in f"/{rel}") or ((os.stat(src).st_mode & 0o111) != 0)
    os.chmod(dst, 0o755 if is_exec else 0o644)
    return ("OK", rel, tz, lz, kind)


def main():
    already_donor = set()
    if os.path.isfile(STAGE_MANIFEST):
        with open(STAGE_MANIFEST) as f:
            for raw in f:
                s = raw.strip()
                if not s or s.startswith("#"):
                    continue
                parts = s.split()
                if parts[0] in ("early", "bind") and "tzpatch/" not in parts[3]:
                    already_donor.add(parts[1].removeprefix("/new/"))

    shutil.rmtree(WORK_ROOT, ignore_errors=True)
    os.makedirs(WORK_ROOT, exist_ok=True)

    candidates = []
    scan_dirs = [
        (LAPIS_SYS, "system/bin", "system/bin"),
        (LAPIS_SYS, "system/bin/hw", "system/bin/hw"),
        (LAPIS_SYS, "system/lib64", "system/lib64"),
        (LAPIS_VND, "bin", "vendor/bin"),
        (LAPIS_VND, "bin/hw", "vendor/bin/hw"),
        (LAPIS_VND, "lib64", "vendor/lib64"),
        (LAPIS_VND, "lib64/hw", "vendor/lib64/hw"),
        (LAPIS_EXT, "bin", "system_ext/bin"),
        (LAPIS_EXT, "bin/hw", "system_ext/bin/hw"),
        (LAPIS_EXT, "lib64", "system_ext/lib64"),
        (LAPIS_EXT, "lib64/hw", "system_ext/lib64/hw"),
    ]
    for base, sub, rel_prefix in scan_dirs:
        d = os.path.join(base, sub)
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if fn in SKIP_BASENAMES:
                continue
            full = os.path.join(d, fn)
            rel = f"{rel_prefix}/{fn}"
            if rel in already_donor:
                continue
            if is_elf64(full):
                candidates.append((full, rel, "root"))

    print("Extracting APEX payloads from system_a, vendor_a, system_ext_a...", flush=True)
    apex_dirs = extract_all_apexes()
    apex_elfs = 0
    for pkg, root in apex_dirs:
        for dp, _, fns in os.walk(root):
            for fn in sorted(fns):
                if fn in SKIP_BASENAMES or fn in SKIP_APEX_BASENAMES:
                    continue
                fp = os.path.join(dp, fn)
                if not is_elf64(fp):
                    continue
                sub_rel = os.path.relpath(fp, root)
                rel = f"apex/{pkg}/{sub_rel}"
                candidates.append((fp, rel, "apex"))
                apex_elfs += 1

    print(f"Scanning {len(candidates)} x86-64 ELFs ({len(candidates) - apex_elfs} partition + {apex_elfs} APEX across {len(apex_dirs)} APEXes)...", flush=True)
    patched_root = []
    patched_apex = []
    errs = 0
    tot_tz = tot_lz = 0
    with concurrent.futures.ProcessPoolExecutor(max_workers=4) as ex:
        for res in ex.map(process_one, candidates):
            if res is None:
                continue
            if res[0] == "ERR":
                errs += 1
                print(f"  WARN {res[1]}: {res[2]}", flush=True)
            else:
                _, rel, tz, lz, kind = res
                if kind == "apex":
                    patched_apex.append(rel)
                else:
                    patched_root.append(rel)
                tot_tz += tz
                tot_lz += lz

    patched_root.sort()
    patched_apex.sort()
    print(f"Patched {len(patched_root)} partition ELFs + {len(patched_apex)} APEX ELFs (tzcnt={tot_tz}, lzcnt={tot_lz}, warnings={errs})", flush=True)

    # Combine fallback APEX rules + lapis plat/vendor/system_ext file_contexts (last match wins)
    fc_path = "/tmp/combined_file_contexts"
    with open(fc_path, "wb") as out_fc:
        out_fc.write(b"/apex(/.*)? u:object_r:system_file:s0\n")
        out_fc.write(b"/apex/[^/]+/lib64(/.*)? u:object_r:system_lib_file:s0\n")
        for p in [
            os.path.join(LAPIS_SYS, "system/etc/selinux/plat_file_contexts"),
            os.path.join(LAPIS_VND, "etc/selinux/vendor_file_contexts"),
            os.path.join(LAPIS_EXT, "etc/selinux/system_ext_file_contexts"),
        ]:
            if os.path.isfile(p):
                out_fc.write(open(p, "rb").read() + b"\n")

    os.makedirs(os.path.dirname(OUT_IMG), exist_ok=True)
    if os.path.exists(OUT_IMG):
        os.unlink(OUT_IMG)
    cmd = [
        "mkfs.erofs", "-zlz4hc",
        f"--file-contexts={fc_path}",
        "--mount-point=/",
        OUT_IMG, WORK_ROOT,
    ]
    print("Running:", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)

    with open(OUT_LIST, "w") as f:
        for rel in patched_root:
            f.write(f"/{rel}\n")

    with open(OUT_APEX_LIST, "w") as f:
        for rel in patched_apex:
            # rel is apex/<pkg>/<sub_rel>
            parts = rel.split("/", 2)
            if len(parts) == 3:
                f.write(f"{parts[1]} {parts[2]}\n")

    sz = os.path.getsize(OUT_IMG)
    print(f"Built {OUT_IMG}: {sz / (1024*1024):.1f} MiB ({len(patched_root)} partition + {len(patched_apex)} APEX ELFs)", flush=True)

    for check_p in ["/system/bin/init", "/system/bin/vold", "/apex/com.android.art/lib64/libart.so", "/apex/com.android.art/bin/dex2oat64"]:
        if check_p.lstrip("/") in patched_root or check_p.lstrip("/") in patched_apex:
            r = subprocess.run(["dump.erofs", f"--path={check_p}", "-x", OUT_IMG], capture_output=True, text=True)
            sel = [l.strip() for l in r.stdout.splitlines() if "selinux" in l or "xattr" in l]
            print(f"  VERIFY {check_p}: {sel}", flush=True)
    print("DONE_TZPATCH_EROFS", flush=True)


if __name__ == "__main__":
    main()
