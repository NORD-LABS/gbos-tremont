#!/bin/sh
# Download and locally prepare all third-party build prerequisites for gbOS-Tremont.
#
# IMPORTANT LICENSING NOTICE:
# Proprietary Googlebook OS recovery images (lapis) and Android 17 generic emulator
# images are NEVER redistributed in this repository or its releases. This script
# downloads them directly from official upstream URLs into your local workspace
# (${WORK_DIR}) for personal, local image assembly and binary patching.
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
WORKSPACE_DIR=${WORKSPACE_DIR:-$(cd "$REPO_ROOT/.." && pwd)}
GBOS_X86_DIR=${GBOS_X86_DIR:-"$WORKSPACE_DIR/gbos-x86"}
WORK_DIR=${WORK_DIR:-"$WORKSPACE_DIR/work"}

GBOS_X86_URL=${GBOS_X86_URL:-"https://github.com/linuxkid473/gbos-x86.git"}
GBOS_X86_COMMIT=${GBOS_X86_COMMIT:-"c1026f18153cd61f910babd34fd16ec1e4755b72"}
LAPIS_BUILD=${LAPIS_BUILD:-"17068098"}
LAPIS_URL=${LAPIS_URL:-"https://dl.google.com/device/recovery/lapis-user/${LAPIS_BUILD}/recovery.zip"}
EMU_URL=${EMU_URL:-"https://dl.google.com/android/repository/sys-img/android/x86_64-37.0_r06.zip"}

[ -d /Applications/Docker.app/Contents/Resources/bin ] && \
  PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH

mkdir -p "$WORK_DIR/downloads" "$WORK_DIR/lapis-parts" "$WORK_DIR/emu-parts" "$WORK_DIR/out/donors"

echo "=== 1. Fetching upstream gbos-x86 (pinned commit $GBOS_X86_COMMIT) ==="
if [ ! -d "$GBOS_X86_DIR/.git" ]; then
  git clone "$GBOS_X86_URL" "$GBOS_X86_DIR"
fi
git -C "$GBOS_X86_DIR" fetch origin "$GBOS_X86_COMMIT" 2>/dev/null || true
git -C "$GBOS_X86_DIR" checkout "$GBOS_X86_COMMIT"

echo "=== 2. Building local gbos-tremont-tools Docker image ==="
docker build --platform linux/amd64 -t gbos-tremont-tools -f "$REPO_ROOT/docker/Dockerfile.tools" "$REPO_ROOT/docker"

echo "=== 3. Downloading official Google lapis recovery image (build $LAPIS_BUILD) ==="
LAPIS_ZIP="$WORK_DIR/downloads/lapis-${LAPIS_BUILD}-recovery.zip"
if [ ! -f "$LAPIS_ZIP" ]; then
  curl -fL --retry 5 -C - -o "$LAPIS_ZIP" "$LAPIS_URL"
else
  echo "  Already downloaded: $LAPIS_ZIP"
fi

echo "=== 4. Downloading official Android 17 generic x86_64 emulator donor image ==="
EMU_ZIP="$WORK_DIR/downloads/x86_64-37.0_r06.zip"
if [ ! -f "$EMU_ZIP" ]; then
  curl -fL --retry 5 -C - -o "$EMU_ZIP" "$EMU_URL"
else
  echo "  Already downloaded: $EMU_ZIP"
fi

echo "=== 5. Extracting lapis logical partitions (system_a, vendor_a, product_a, system_ext_a, *_dlkm_a) ==="
if [ ! -f "$WORK_DIR/lapis-parts/system_a.img" ]; then
  docker run --rm --platform linux/amd64 \
    -v "$WORK_DIR":/work \
    gbos-tremont-tools bash -ec '
    mkdir -p /tmp/lapis_rec /work/lapis-parts
    unzip -q -o /work/downloads/lapis-'"$LAPIS_BUILD"'-recovery.zip -d /tmp/lapis_rec
    REC_IMG=$(find /tmp/lapis_rec -maxdepth 3 -name "*.bin" -o -name "*.img" | head -n 1)
    [ -n "$REC_IMG" ] || { echo "No recovery image found in zip" >&2; exit 1; }
    # Extract super partition via GPT offset and unpack logical partitions with lpunpack
    python3 - "$REC_IMG" << "PY"
import struct, subprocess, sys, os
img = sys.argv[1]
with open(img, "rb") as f:
    f.seek(512)
    hdr = f.read(92)
    lba, n, sz = struct.unpack("<QII", hdr[72:88])
    f.seek(lba * 512)
    tbl = f.read(n * sz)
for i in range(n):
    e = tbl[i*sz:(i+1)*sz]
    name = e[56:128].decode("utf-16le", "ignore").rstrip("\0")
    if name == "super":
        first, last = struct.unpack("<QQ", e[32:48])
        print(f"Extracting super partition: lba {first}..{last}")
        subprocess.run(["dd", f"if={img}", "of=/tmp/super.raw", "bs=512", f"skip={first}", f"count={last-first+1}", "status=none"], check=True)
        break
PY
    simg2img /tmp/super.raw /tmp/super.unsparse 2>/dev/null || mv /tmp/super.raw /tmp/super.unsparse
    lpunpack /tmp/super.unsparse /work/lapis-parts
    rm -rf /tmp/lapis_rec /tmp/super.raw /tmp/super.unsparse
  '
else
  echo "  Partitions already extracted in $WORK_DIR/lapis-parts/"
fi

echo "=== 6. Extracting lapis system_a, vendor_a, system_ext_a for local binary auditing/patching ==="
docker run --rm --platform linux/amd64 -v "$WORK_DIR":/work gbos-tremont-tools bash -ec '
  [ -d /work/out/donors/_lapis_sys/system ] || fsck.erofs --extract=/work/out/donors/_lapis_sys /work/lapis-parts/system_a.img >/dev/null
  [ -d /work/out/donors/_lapis_vnd/bin ]    || fsck.erofs --extract=/work/out/donors/_lapis_vnd /work/lapis-parts/vendor_a.img >/dev/null
  [ -d /work/out/donors/_lapis_sysext/bin ] || fsck.erofs --extract=/work/out/donors/_lapis_sysext /work/lapis-parts/system_ext_a.img >/dev/null
'

echo "=== 7. Extracting Android 17 generic emulator system.img & vendor.img ==="
if [ ! -f "$WORK_DIR/emu-parts/lp/system.img" ]; then
  docker run --rm --platform linux/amd64 -v "$WORK_DIR":/work gbos-tremont-tools bash -ec '
    mkdir -p /work/emu-parts/raw /work/emu-parts/lp
    unzip -q -o /work/downloads/x86_64-37.0_r06.zip "x86_64/system.img" "x86_64/vendor.img" -d /work/emu-parts/raw
    # Unpack Android emulator GPT system.img & vendor.img partitions
    python3 - << "PY"
import struct, subprocess, os
for name in ("system", "vendor"):
    src = f"/work/emu-parts/raw/x86_64/{name}.img"
    dst = f"/work/emu-parts/lp/{name}.img"
    with open(src, "rb") as f:
        f.seek(512)
        hdr = f.read(92)
    if hdr[:8] == b"EFI PART":
        lba, n, sz = struct.unpack("<QII", hdr[72:88])
        with open(src, "rb") as f:
            f.seek(lba * 512)
            tbl = f.read(n * sz)
        # Largest partition is the ext4/erofs payload
        best = max(
            ((struct.unpack("<QQ", tbl[i*sz+32:i*sz+48]) for i in range(n) if tbl[i*sz:i*sz+16] != b"\0"*16),
             key=lambda r: r[1] - r[0])
        )
        subprocess.run(["dd", f"if={src}", f"of={dst}", "bs=512", f"skip={best[0]}", f"count={best[1]-best[0]+1}", "status=none"], check=True)
    else:
        os.link(src, dst)
PY
  '
else
  echo "  Emulator images already extracted in $WORK_DIR/emu-parts/lp/"
fi

echo "=== DONE: Local sources ready under $WORK_DIR ==="
echo "Next steps:"
echo "  1. sh scripts/build_tremont_kernel.sh"
echo "  2. sh scripts/build_boringssl_tremont.sh"
echo "  3. sh scripts/build_anv_tremont.sh"
echo "  4. sh scripts/fetch_jsl_firmware.sh"
echo "  5. Extract donors & build tzpatch.erofs (see README.md)"
echo "  6. sh scripts/build_tremont_image.sh"
