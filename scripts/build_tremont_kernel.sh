#!/bin/sh
# Build the Jasper Lake (Tremont) Linux 6.18 kernel with:
#   - Per-task software YMMH + Non-AVX #UD emulator + basic-block run-ahead
#   - i915 graphics + eDP gamma/color fixes + Jasper Lake pinctrl/SOF/Wi-Fi/eMMC/zram
#   - Safety lockdown (spi_intel/tpm blacklisted, efi_pstore disabled)
#   - Embedded BusyBox stage0 initramfs
set -eu
[ -d /Applications/Docker.app/Contents/Resources/bin ] && PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
GBOS_HOST=${GBOS_X86_DIR:-"$REPO_ROOT/../gbos-x86"}
TREMONT_ROOT="$REPO_ROOT"
OUT=${OUT:-"$TREMONT_ROOT/out/kernel"}
mkdir -p "$OUT"
JOBS=${1:-16}
VOL=gbos-ksrc
CLANG_DIR=/build/inputs/clang-r584948b

# Ensure busybox exists for stage0 initramfs
if [ ! -x "$GBOS_HOST/kernel/out/busybox" ]; then
  sh "$GBOS_HOST/tools/fetch_busybox.sh"
fi

# Extract base config from gbos-x86 shipped kernel (already based on Google's android17-6.18 config)
BASE_CFG="$OUT/base.config"
python3 "$GBOS_HOST/tools/extract_ikconfig.py" "$GBOS_HOST/usb/out/BOOTX64.EFI" > "$BASE_CFG"
echo "Extracted base config ($(wc -l < "$BASE_CFG") lines)"

# Build kernel + modules + stage0 initramfs in gbos-kbuild container
docker run --rm -i --platform linux/amd64 \
  -v "$VOL":/build \
  -v "$GBOS_HOST":/gbos_host:ro \
  -v "$TREMONT_ROOT/kernel":/tremont_k:ro \
  -v "$OUT":/out \
  gbos-kbuild bash -s <<EOF
set -eu
export PATH=$CLANG_DIR/bin:\$PATH
export LD_LIBRARY_PATH=$CLANG_DIR/lib:\${LD_LIBRARY_PATH:-}
git config --global --add safe.directory /build/inputs/KernelSU
mkdir -p /build/out-tremont
cd /build/src

: > .scmversion
sed -i 's|^\tif ! head=\$(git rev-parse --verify HEAD 2>/dev/null); then|\tif test -e "\$srctree/.scmversion" \|\| ! head=\$(git rev-parse --verify HEAD 2>/dev/null); then|' scripts/setlocalversion || true

# 1. Apply Tremont non-AVX software-YMMH #UD emulator + gbos-x86 ashmem/i915/selinux/ksu patches
python3 /tremont_k/patch_tremont_kernel.py
P=/gbos_host/kernel/ashmem_shim sh /gbos_host/kernel/ashmem_shim/apply.sh
for s in i915_color_pipeline i915_edp_colorspace i915_edp_no_colorspace i915_edp_full_range \
         i915_ignore_gamma debug_selinux; do
  P=/gbos_host/kernel/isa_emu_patch sh /gbos_host/kernel/isa_emu_patch/\$s.sh > /dev/null
done
P=/gbos_host/kernel/kernelsu sh /gbos_host/kernel/kernelsu/apply.sh | tail -n 3

# 2. Configure for Jasper Lake (Tremont) + generic laptop + 4 GB RAM zram + safety lockdown
cp /out/base.config /build/out-tremont/.config
python3 /gbos_host/kernel/configure_whl.py --generic /build/out-tremont/.config /build/out-tremont/.config.new
cp /build/out-tremont/.config.new /build/out-tremont/.config

# Jasper Lake specific + safety + low-RAM zram + QEMU virtio-gpu/vga testing support
/build/src/scripts/config --file /build/out-tremont/.config \
  --set-str LOCALVERSION "-gbos-tremont" \
  --disable EFI_VARS_PSTORE \
  --enable PINCTRL_JASPERLAKE \
  --enable ZRAM \
  --enable ZRAM_BACKEND_LZ4 \
  --enable ZRAM_BACKEND_ZSTD \
  --enable CRYPTO_LZ4 \
  --enable CRYPTO_ZSTD \
  --module DRM_I915 \
  --module DRM_VIRTIO_GPU \
  --module SND_SOC_SOF_JASPERLAKE \
  --enable SERIAL_8250_CONSOLE \
  --enable FRAMEBUFFER_CONSOLE \
  --enable DRM_FBDEV_EMULATION \
  --set-str INITRAMFS_SOURCE ""

# Safe cmdline: block SPI/TPM flash drivers, disable efi_pstore, keep console/serial debug available
CMDLINE="\$(cat /gbos_host/kernel/isa_emu_patch/generic_cmdline.txt) efi_pstore.pstore_disable=1 module_blacklist=spi_intel,spi_intel_pci,tpm,tpm_tis,tpm_tis_core,tpm_tis_spi,tpm_tis_i2c_cr50,tpm_crb,cros_ec_debugfs,mtd,spi_nor,spidev"
/build/src/scripts/config --file /build/out-tremont/.config --set-str CMDLINE "\$CMDLINE"

make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 olddefconfig > /dev/null

# 3. Compile bzImage + modules (16 cores!)
echo "=== Building Tremont Linux 6.18 bzImage and modules (-j$JOBS) ==="
make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 -j$JOBS bzImage modules

# 4. Install modules and build stage0 initramfs
rm -rf /build/modroot-tremont
make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 \
  modules_install INSTALL_MOD_PATH=/build/modroot-tremont INSTALL_MOD_STRIP=1 > /dev/null

# Also build standalone test_tremont_isa static binary for QEMU verification!
gcc -static -O2 -mno-avx -mno-avx2 -Wall -Wextra -o /out/test_tremont_isa /tremont_k/test_tremont_isa.c

# Build stage0 initramfs using gbos-x86's busybox + stage0_init.sh + modules
HOST=/gbos_host sh -c '
  set -e
  MODROOT=/build/modroot-tremont
  OUTCPIO=/build/out-tremont/gbos_stage0.cpio
  WORK=/tmp/stage0_tremont
  rm -rf \$WORK; mkdir -p \$WORK/bin \$WORK/sbin \$WORK/proc \$WORK/sys \$WORK/dev \$WORK/new \$WORK/gbos
  cp /gbos_host/kernel/out/busybox \$WORK/bin/busybox
  chmod +x \$WORK/bin/busybox
  cp /gbos_host/usb/stage0_init.sh \$WORK/init
  chmod +x \$WORK/init
  REL=\$(ls \$MODROOT/lib/modules | head -1)
  mkdir -p \$WORK/lib/modules/\$REL
  cp \$MODROOT/lib/modules/\$REL/modules.* \$WORK/lib/modules/\$REL/ 2>/dev/null || true
  while read -r mod; do
    case "\$mod" in ""|\#*) continue;; esac
    f=\$(find \$MODROOT/lib/modules/\$REL -name "\$mod.ko*" | head -1)
    if [ -n "\$f" ]; then
      relf=\${f#\$MODROOT/}
      mkdir -p "\$WORK/\$(dirname "\$relf")"
      cp "\$f" "\$WORK/\$relf"
    fi
  done < /gbos_host/kernel/stage0_modules.txt
  # Also include virtio_gpu in stage0 for QEMU display testing
  for m in virtio_gpu virtio_dma_buf drm_shmem_helper; do
    f=\$(find \$MODROOT/lib/modules/\$REL -name "\$m.ko*" | head -1)
    if [ -n "\$f" ]; then
      relf=\${f#\$MODROOT/}
      mkdir -p "\$WORK/\$(dirname "\$relf")"
      cp "\$f" "\$WORK/\$relf"
    fi
  done
  (cd \$WORK && find . | cpio -o -H newc --quiet) > \$OUTCPIO
'

# Rebuild bzImage with embedded stage0 initramfs
/build/src/scripts/config --file /build/out-tremont/.config --set-str INITRAMFS_SOURCE /build/out-tremont/gbos_stage0.cpio
make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 olddefconfig > /dev/null
make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 -j$JOBS bzImage

cp /build/out-tremont/arch/x86/boot/bzImage /out/BOOTX64.EFI
rm -rf /out/modules
mkdir -p /out/modules/lib
cp -a /build/modroot-tremont/lib/modules /out/modules/lib/
rm -f /out/modules/lib/modules/*/build /out/modules/lib/modules/*/source
cat /build/out-tremont/include/config/kernel.release > /out/kernel.release
echo "KERNEL_BUILD_DONE: \$(cat /out/kernel.release) (\$(stat -c%s /out/BOOTX64.EFI) bytes)"
EOF
