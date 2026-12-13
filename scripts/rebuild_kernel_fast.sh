#!/bin/sh
# Fast ~20s incremental rebuild of isa_emu.c -> bzImage -> BOOTX64.EFI + in-place GPT EFI update
set -eu
[ -d /Applications/Docker.app/Contents/Resources/bin ] && PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
T=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
CLANG_DIR=/build/inputs/clang-r584948b

docker run --rm --platform linux/amd64 \
  -v gbos-ksrc:/build \
  -v "$T/kernel":/tk:ro \
  -v "$T/out/kernel":/out \
  gbos-kbuild bash -c "
  set -eu
  export PATH=$CLANG_DIR/bin:\$PATH
  export LD_LIBRARY_PATH=$CLANG_DIR/lib:\${LD_LIBRARY_PATH:-}
  cp /tk/isa_emu_tremont.c /build/src/arch/x86/kernel/fpu/isa_emu.c
  cp /tk/isa_emu_tremont.h /build/src/arch/x86/kernel/fpu/isa_emu.h
  make -C /build/src O=/build/out-tremont ARCH=x86_64 LLVM=$CLANG_DIR/bin/ CC=$CLANG_DIR/bin/clang-22 -j16 bzImage
  cp /build/out-tremont/arch/x86/boot/bzImage /out/BOOTX64.EFI
  echo \"FAST_REBUILD_DONE: \$(stat -c%s /out/BOOTX64.EFI) bytes\"
"

# Update EFI/BOOT/BOOTX64.EFI inside existing gbos-tremont-r753t.img in 0.5s!
if [ -f "$T/out/dist/gbos-tremont-r753t.img" ]; then
  docker run --rm --platform linux/amd64 \
    -v "$T/out/kernel":/k:ro \
    -v "$T/out/dist":/d \
    gbos-tremont-tools bash -c '
      echo '\''drive e: file="/d/gbos-tremont-r753t.img" offset=1048576'\'' > /tmp/m
      MTOOLSRC=/tmp/m mcopy -o /k/BOOTX64.EFI e:/EFI/BOOT/BOOTX64.EFI
      MTOOLSRC=/tmp/m mdir e:/EFI/BOOT
    '
fi
