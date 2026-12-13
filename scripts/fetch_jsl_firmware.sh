#!/bin/sh
# Fast, targeted firmware fetch for Acer Chromebook Spin 511 R753T-C7NK (Jasper Lake):
#   - i915/ (Gen11 Jasper Lake/Elkhart Lake/Ice Lake DMC, GuC, HuC)
#   - intel/iwlwifi/ (Intel AX201/9560/etc. Wi-Fi)
#   - intel/ibt-* (Intel Bluetooth)
#   - regulatory.db + regulatory.db.p7s
#   - sof-bin (Intel SOF Jasper Lake audio firmware & topologies)
set -eu
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
TREMONT_ROOT="$REPO_ROOT"
OUT=${1:-"$TREMONT_ROOT/out/firmware"}
W=${FW_CACHE_DIR:-"${WORK_DIR:-$REPO_ROOT/../work}/fw-cache"}
mkdir -p "$W" "$OUT"

if [ ! -d "$W/linux-firmware/.git" ]; then
  git clone --depth 1 --filter=blob:none --no-checkout \
    https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git "$W/linux-firmware"
fi

cd "$W/linux-firmware"
git ls-tree -r --name-only HEAD > "$W/all.txt"
git rev-parse HEAD > "$W/commit.txt"

{
  grep -E '^i915/(icl|ehl|jsl|tgl|rkl)_' "$W/all.txt" || true
  grep -E '^intel/iwlwifi/iwlwifi-(QuZ|Qu|cc|ty|so|9000)' "$W/all.txt" || true
  grep -E '^intel/ibt-' "$W/all.txt" || true
  grep -E '^regulatory\.db' "$W/all.txt" || true
} | sort -u > "$W/want.txt"

echo "Checking out $(wc -l < "$W/want.txt" | tr -d ' ') targeted Jasper Lake firmware files..."
tr '\n' '\0' < "$W/want.txt" | xargs -0 git checkout HEAD --

tar -cf - -T "$W/want.txt" | tar -xf - -C "$OUT"

# Dereference WHENCE links for checked-out files (FAT has no symlinks)
git show HEAD:WHENCE | sed -n 's/^Link: \([^ ]*\) -> \(.*\)$/\1 \2/p' | while read -r l t; do
  src="$OUT/$(dirname "$l")/$t"
  if [ ! -f "$OUT/$l" ] && [ -f "$src" ]; then
    mkdir -p "$OUT/$(dirname "$l")"
    cp "$src" "$OUT/$l"
  fi
done

# iwlwifi expects ucode/pnvm at firmware root (same as gbos-x86)
if [ -d "$OUT/intel/iwlwifi" ]; then
  cp -f "$OUT/intel/iwlwifi/"* "$OUT/" 2>/dev/null || true
fi

# Intel SOF audio firmware (Jasper Lake: sof-jsl.ri + topologies)
SOFV=2025.12.2
if [ ! -d "$W/sof-bin-$SOFV" ]; then
  curl -fL --retry 3 -o "$W/sof.tgz" \
    "https://github.com/thesofproject/sof-bin/releases/download/v$SOFV/sof-bin-$SOFV.tar.gz"
  tar -xzf "$W/sof.tgz" -C "$W"
fi
mkdir -p "$OUT/intel/sof" "$OUT/intel/sof-tplg"
cp -RL "$W/sof-bin-$SOFV/sof/"*jsl* "$OUT/intel/sof/" 2>/dev/null || cp -RL "$W/sof-bin-$SOFV/sof/." "$OUT/intel/sof/"
cp -RL "$W/sof-bin-$SOFV/sof-tplg/"*jsl* "$OUT/intel/sof-tplg/" 2>/dev/null || true
cp -RL "$W/sof-bin-$SOFV/sof-tplg/"*hda* "$OUT/intel/sof-tplg/" 2>/dev/null || true
find "$OUT" -name '*.ldc' -delete
# Dereference any remaining symlinks for FAT32 compatibility
find "$OUT" -type l | while read -r l; do
  t=$(readlink -f "$l" 2>/dev/null || true)
  if [ -n "$t" ] && [ -f "$t" ]; then
    rm "$l"; cp "$t" "$l"
  else
    rm -f "$l"
  fi
done

echo "linux-firmware: $(cat "$W/commit.txt")" > "$OUT/FIRMWARE_SOURCE.txt"
echo "sof-bin: v$SOFV (Jasper Lake)" >> "$OUT/FIRMWARE_SOURCE.txt"
du -sh "$OUT"
echo "DONE_JSL_FIRMWARE"
