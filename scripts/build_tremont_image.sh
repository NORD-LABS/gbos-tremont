#!/bin/sh
# Assemble a bootable persistent UEFI GPT USB image for Acer Chromebook Spin 511 R753T-C7NK
# (Jasper Lake / Tremont, 4 GB RAM, 31 GB USB target) using genuine Googlebook OS (lapis 17068098)
# + Tremont Linux 6.18 non-AVX software-YMMH kernel
# + Tremont FIPS BoringSSL + curated Android 17 non-AVX donors + Tremont Mesa ANV Vulkan
# + Jasper Lake i915/iwlwifi/ibt/SOF firmware + R753T-C7NK firmware/eMMC safety lockdown.
set -eu
export PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"

BASE=${WORKSPACE_DIR:-$REPO_ROOT/..}
GBOS_HOST=$BASE/research/gbos-x86
WORK=$BASE/work
TREMONT=$BASE/gbos-tremont
OUT=$TREMONT/out/dist
STAGE=$OUT/stage
IMG_NAME=gbos-tremont-r753t
DATA_MB=${DATA_MB:-2048}   # 2 GiB initial ext4; DATA_GROW=auto expands to fill 31 GB USB on first boot
SYS_MB=${SYS_MB:-6144}     # 6 GiB FAT32 GBOSSYS (fits 3.5 GiB lapis imgs + modules + firmware + patches + logs)
EFI_MB=512
META_MB=64

mkdir -p "$OUT"
rm -rf "$STAGE"
mkdir -p "$STAGE/efi/EFI/BOOT" "$STAGE/gbos/gbos/patched/tremont" "$STAGE/gbos/gbos/patched/tremont_vnd"

echo "=== 1. Verifying required build artifacts ==="
for f in \
  "$TREMONT/out/kernel/BOOTX64.EFI" \
  "$TREMONT/out/boringssl/libcrypto.so" \
  "$GBOS_HOST/kernel/out/busybox" \
  "$WORK/lapis-parts/system_a.img" \
  "$WORK/lapis-parts/vendor_a.img" \
  "$WORK/lapis-parts/product_a.img" \
  "$WORK/lapis-parts/system_ext_a.img" \
  "$WORK/lapis-parts/system_dlkm_a.img" \
  "$WORK/lapis-parts/vendor_dlkm_a.img"
do
  [ -f "$f" ] || { echo "MISSING required artifact: $f" >&2; exit 1; }
done

echo "=== 2. Staging UEFI BOOTX64.EFI ==="
cp "$TREMONT/out/kernel/BOOTX64.EFI" "$STAGE/efi/EFI/BOOT/BOOTX64.EFI"

echo "=== 3. Staging gbos-x86 base runtime scripts & lapis 17068098 partitions ==="
G="$STAGE/gbos/gbos"
cp "$GBOS_HOST/kernel/out/busybox" "$STAGE/gbos/busybox"
for f in \
  early_patch.sh apex_patch.sh hwdetect.sh stick_fat.sh optimize.sh \
  crossystem bootdisk.img soft_gk libkm_compat.so mask_vendor_modules.sh \
  native_zygote.sh ror_clear.sh system_ext_manifest.xml tablet_mode.sh \
  phonehub_fix.sh apps_install.sh sensor_vendor_overlay.sh sleepdiag.sh \
  aidiag.sh sensordiag.sh sensor_trial_diag.sh sysupdate.sh sysupdate.pub \
  report.pub
do
  [ -e "$GBOS_HOST/usb/$f" ] && cp -a "$GBOS_HOST/usb/$f" "$G/"
done
for d in audio display installer thermal ksu apps; do
  [ -d "$GBOS_HOST/usb/$d" ] && cp -a "$GBOS_HOST/usb/$d" "$G/"
done

# Copy genuine lapis 17068098 EROFS partitions (separate files, each < 2 GiB, FAT32-safe!)
for p in system_a vendor_a product_a system_ext_a system_dlkm_a vendor_dlkm_a; do
  cp "$WORK/lapis-parts/$p.img" "$G/$p.img"
done

# Copy Tremont kernel modules & Jasper Lake firmware
cp -a "$TREMONT/out/kernel/modules" "$G/modules"
if [ -d "$TREMONT/out/firmware" ]; then
  cp -a "$TREMONT/out/firmware" "$G/firmware"
fi

# Copy gbos-x86 base patched gralloc/libgbm helpers + Tremont BoringSSL + Tremont Mesa ANV
cp "$TREMONT/out/boringssl/libcrypto.so" "$G/patched/libcrypto.so"
for f in libgbm.amdgpu.so libminigbm_gralloc.amdgpu.so; do
  [ -f "$GBOS_HOST/usb/patched/$f" ] && cp "$GBOS_HOST/usb/patched/$f" "$G/patched/$f"
done
if [ -f "$TREMONT/out/anv/vulkan.intel.tremont.so" ]; then
  cp "$TREMONT/out/anv/vulkan.intel.tremont.so" "$G/patched/vulkan.intel.tremont.so"
  echo "  Included Tremont Mesa ANV vulkan.intel.tremont.so"
fi

echo "=== 4. Building curated Tremont patched/MANIFEST ==="
python3 - "$GBOS_HOST/usb/patched/MANIFEST" "$WORK/out/donors" "$G/patched" <<'PYEOF'
import os, shutil, sys

base_manifest, donors_dir, dst_patched = sys.argv[1], sys.argv[2], sys.argv[3]
lines = [
    "# gbOS-Tremont patch manifest (lapis-user/17068098, Jasper Lake / Tremont)",
    "# Combines Tremont FIPS BoringSSL + verified non-AVX Android 17 hot libraries.",
]
seen_targets = set()

# 1. Keep libcrypto.so (early + apex), libkm_compat.so, and watch lines from gbos-x86 MANIFEST
with open(base_manifest) as f:
    for raw in f:
        s = raw.strip()
        if not s or s.startswith("#"):
            continue
        parts = s.split()
        kind = parts[0]
        if kind == "watch" or kind == "apex":
            lines.append(s)
        elif kind in ("early", "bind") and ("libcrypto.so" in parts[1] or "libkm_compat.so" in parts[1]):
            lines.append(s)
            seen_targets.add(parts[1])

# 2. Curated high-impact non-AVX Android 17 donor set (fast boot-time sha256 + huge VEX elimination!)
HOT_SYSTEM = {
    "/new/system/bin/bootstrap/linker64",
    "/new/system/lib64/bootstrap/libc.so",
    "/new/system/lib64/bootstrap/libm.so",
    "/new/system/lib64/bootstrap/libdl.so",
    "/new/system/lib64/bootstrap/libdl_android.so",
    "/new/system/apex/com.android.runtime.apex",
    "/new/system/lib64/libz.so",
    "/new/system/lib64/libbase.so",
    "/new/system/lib64/libcutils.so",
    "/new/system/lib64/libutils.so",
    "/new/system/lib64/libbinder.so",
    "/new/system/lib64/libsqlite.so",
    "/new/system/lib64/libpng.so",
    "/new/system/lib64/libjpeg.so",
    "/new/system/lib64/libexpat.so",
    "/new/system/lib64/liblzma.so",
    "/new/system/lib64/liblz4.so",
    "/new/system/lib64/libyuv.so",
    "/new/system/lib64/libui.so",
    "/new/system/lib64/libgui.so",
    "/new/system/lib64/libEGL.so",
    "/new/system/lib64/libGLESv2_angle.so",
    "/new/system/lib64/libharfbuzz_ng.so",
    "/new/system/lib64/libft2.so",
    "/new/system/lib64/libpcre2.so",
    "/new/system/lib64/libselinux.so",
    "/new/system/lib64/libzstd.so",
    "/new/system/lib64/libhidlbase.so",
    "/new/system/lib64/libvulkan.so",
    "/new/system/lib64/libxml2.so",
    "/new/system/lib64/libvintf.so",
    "/new/system/lib64/libperfetto.so",
    "/new/system/lib64/libaudioprocessing.so",
    "/new/system/lib64/libaudioflinger_fastpath.so",
    "/new/system/lib64/libaudiofoundation.so",
    "/new/system/lib64/libchrome.so",
    "/new/system/lib64/libFFTEm.so",
    "/new/system/lib64/libLLVM_android.so",
    "/new/system/lib64/libblas.so",
    "/new/system/lib64/libprotobuf-cpp-lite.so",
    "/new/system/lib64/libprotobuf-cpp-full.so",
    "/new/system/lib64/libskia.so",
    "/new/system/lib64/libhwui.so",
    "/new/system/lib64/libandroid_runtime.so",
}

HOT_VENDOR = {
    "/new/vendor/lib64/libz.so",
    "/new/vendor/lib64/libbase.so",
    "/new/vendor/lib64/libcutils.so",
    "/new/vendor/lib64/libutils.so",
    "/new/vendor/lib64/libhidlbase.so",
    "/new/vendor/lib64/libsqlite.so",
    "/new/vendor/lib64/libpng.so",
    "/new/vendor/lib64/libjpeg.so",
    "/new/vendor/lib64/libexpat.so",
    "/new/vendor/lib64/liblz4.so",
    "/new/vendor/lib64/libpcre2.so",
    "/new/vendor/lib64/libui.so",
    "/new/vendor/lib64/libxml2.so",
    "/new/vendor/lib64/libprotobuf-cpp-lite.so",
    "/new/vendor/lib64/libprotobuf-cpp-full.so",
}

added = 0
for mfile, allow in [
    (os.path.join(donors_dir, "MANIFEST.tremont_cpuid"), None),
    (os.path.join(donors_dir, "MANIFEST.tremont"), HOT_SYSTEM),
    (os.path.join(donors_dir, "MANIFEST.tremont_vnd"), HOT_VENDOR),
]:
    if not os.path.isfile(mfile):
        continue
    with open(mfile) as f:
        for raw in f:
            s = raw.strip()
            if not s or s.startswith("#"):
                continue
            kind, target, want, pfile = s.split()[:4]
            if allow is not None and (target in seen_targets or target not in allow):
                continue
            if allow is None and kind != "apex" and target in seen_targets:
                continue
            src = os.path.join(donors_dir, "files", pfile.removeprefix("patched/"))
            if not os.path.isfile(src):
                continue
            dst = os.path.join(dst_patched, pfile.removeprefix("patched/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(src, dst)
            lines.append(f"{kind} {target} {want} {pfile}")
            if kind != "apex":
                seen_targets.add(target)
            added += 1

with open(os.path.join(dst_patched, "MANIFEST"), "w") as f:
    f.write("\n".join(lines) + "\n")
print(f"Wrote curated patched/MANIFEST: {added} Tremont non-AVX donors + BoringSSL/APEX entries ({len(lines)} lines)")
PYEOF

echo "=== 5. Installing R753T-C7NK hook.sh + hook_tremont.sh + gbos.cfg ==="
cp "$GBOS_HOST/usb/hook.sh" "$G/hook.sh"
cp "$TREMONT/usb/hook_tremont.sh" "$G/hook_tremont.sh"
printf '\n# gbOS-Tremont Jasper Lake R753T-C7NK safety lockdown & ANV GPU hook\n[ -f "$G/hook_tremont.sh" ] && . "$G/hook_tremont.sh"\n' >> "$G/hook.sh"
cp "$TREMONT/usb/gbos.cfg.tremont" "$G/gbos.cfg"

cat > "$STAGE/gbos/README.txt" <<'EOF'
gbOS-Tremont: Genuine Googlebook OS (lapis 17068098) ported for Acer Chromebook Spin 511 R753T-C7NK
(Intel Jasper Lake Celeron N4500/N5100 Tremont, 4 GB RAM, MrChromebox RW_LEGACY / UEFI).
- Linux 6.18 kernel with per-task software YMMH non-AVX #UD emulator + basic-block run-ahead
- Native -march=tremont FIPS BoringSSL + Mesa ANV Vulkan + verified non-AVX Android 17 hot libs
- Safety lockdown: internal eMMC hidden from vold, flashrom/futility/fwupd/vpd/gsc masked, spi_intel/tpm blacklisted
- Settings: gbos/gbos.cfg   Boot logs: gbos/logs/boot-N/
EOF

du -sh "$STAGE/gbos" "$STAGE/gbos/gbos/patched"

echo "=== 6. Assembling GPT persistent USB image (${EFI_MB}M EFI + ${SYS_MB}M GBOSSYS + ${META_MB}M META + ${DATA_MB}M DATA) ==="
docker run --rm --platform linux/amd64 \
  -v "$OUT":/o \
  alpine:latest sh -ec "
  apk add -q mtools dosfstools sfdisk coreutils e2fsprogs >/dev/null
  cd /o
  rm -f p1.fat p2.fat p3.ext4 p4.ext4 ${IMG_NAME}.img

  truncate -s ${EFI_MB}M p1.fat
  mkfs.fat -F 32 -n GBOS_EFI p1.fat >/dev/null
  mcopy -s -i p1.fat stage/efi/EFI ::/

  truncate -s ${SYS_MB}M p2.fat
  mkfs.fat -F 32 -n GBOSSYS p2.fat >/dev/null
  mcopy -s -i p2.fat stage/gbos/* ::/

  truncate -s ${META_MB}M p3.ext4
  mke2fs -F -q -t ext4 -E nodiscard -L GBOS_META p3.ext4

  truncate -s ${DATA_MB}M p4.ext4
  mke2fs -F -q -t ext4 -E nodiscard -m 0 -O verity -L GBOS_DATA p4.ext4

  TOTAL_MB=\$(( 1 + ${EFI_MB} + ${SYS_MB} + ${META_MB} + ${DATA_MB} + 1 ))
  truncate -s \${TOTAL_MB}M ${IMG_NAME}.img

  P1_SEC=\$(( ${EFI_MB} * 2048 ))
  P2_SEC=\$(( ${SYS_MB} * 2048 ))
  P3_SEC=\$(( ${META_MB} * 2048 ))
  P4_SEC=\$(( ${DATA_MB} * 2048 ))

  printf 'label: gpt\nstart=2048, size=%d, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name=\"GBOS_EFI\"\nsize=%d, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=\"GBOSSYS\"\nsize=%d, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=\"GBOS_META\"\nsize=%d, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=\"GBOS_DATA\"\n' \
    \"\$P1_SEC\" \"\$P2_SEC\" \"\$P3_SEC\" \"\$P4_SEC\" | sfdisk -q ${IMG_NAME}.img

  SEEK1=1
  SEEK2=\$(( SEEK1 + ${EFI_MB} ))
  SEEK3=\$(( SEEK2 + ${SYS_MB} ))
  SEEK4=\$(( SEEK3 + ${META_MB} ))

  dd if=p1.fat of=${IMG_NAME}.img bs=1M seek=\$SEEK1 conv=notrunc,sparse status=none
  dd if=p2.fat of=${IMG_NAME}.img bs=1M seek=\$SEEK2 conv=notrunc,sparse status=none
  dd if=p3.ext4 of=${IMG_NAME}.img bs=1M seek=\$SEEK3 conv=notrunc,sparse status=none
  dd if=p4.ext4 of=${IMG_NAME}.img bs=1M seek=\$SEEK4 conv=notrunc,sparse status=none

  rm -f p1.fat p2.fat p3.ext4 p4.ext4
  sfdisk -l ${IMG_NAME}.img
  mdir -i ${IMG_NAME}.img@@\$(( 1048576 * SEEK1 )) ::/EFI/BOOT
  mdir -i ${IMG_NAME}.img@@\$(( 1048576 * SEEK2 )) ::/gbos | head -n 30
  echo \"IMAGE_BUILD_DONE: ${IMG_NAME}.img (\$(stat -c%s ${IMG_NAME}.img) bytes)\"
"
