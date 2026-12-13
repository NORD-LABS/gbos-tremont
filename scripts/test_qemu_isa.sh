#!/bin/sh
# Boot our compiled Tremont Linux 6.18 kernel inside QEMU with STRICT Tremont CPU
# restrictions (NO AVX, NO AVX2, NO BMI1, NO BMI2, NO FMA, NO F16C, NO AVX-VNNI, NO AVX-IFMA)
# running our static test_tremont_isa suite as PID 1 (/init).
set -eu
[ -d /Applications/Docker.app/Contents/Resources/bin ] && PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
TREMONT_ROOT=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
KOUT=$TREMONT_ROOT/out/kernel
LOG=$TREMONT_ROOT/out/qemu_isa_test.log

[ -f "$KOUT/BOOTX64.EFI" ] || { echo "Missing $KOUT/BOOTX64.EFI"; exit 1; }
[ -x "$KOUT/test_tremont_isa" ] || { echo "Missing $KOUT/test_tremont_isa"; exit 1; }

docker run --rm --platform linux/amd64 \
  -v "$KOUT":/k:ro \
  -v "$TREMONT_ROOT/out":/out \
  gbos-tremont-tools bash -c '
  set -eu
  W=/tmp/isa_initrd
  rm -rf $W; mkdir -p $W/dev $W/proc $W/sys
  cp /k/test_tremont_isa $W/init
  chmod +x $W/init
  (cd $W && find . | cpio -o -H newc --quiet | gzip -1) > /tmp/initrd.gz

  echo "=== Booting QEMU (strict Tremont CPU: -avx -avx2 -bmi1 -bmi2 -fma -f16c -gfni -avx-vnni -avx-ifma) ==="
  timeout 120 qemu-system-x86_64 \
    -machine q35 \
    -cpu Nehalem,+sse4.2,+aes,+pclmulqdq,+sha-ni,+popcnt,+movbe,+rdrand,+rdseed,-avx,-avx2,-bmi1,-bmi2,-fma,-f16c,-gfni,-avx-vnni,-avx-ifma \
    -m 1024 -smp 2 \
    -kernel /k/BOOTX64.EFI \
    -initrd /tmp/initrd.gz \
    -append "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 rdinit=/init ignore_loglevel panic=1" \
    -nographic -no-reboot -monitor none 2>&1 | tee /out/qemu_isa_test.log || true

  echo "=== Checking test result ==="
  grep -E "TREMONT_ISA_EMU_|PASS|FAIL|isa_emu_tremont|UNHANDLED" /out/qemu_isa_test.log | tail -n 40
  grep -q "TREMONT_ISA_EMU_PASS" /out/qemu_isa_test.log
'
