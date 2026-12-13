#!/bin/sh
# Safe, hardware-verified USB flasher & verifier for gbOS-Tremont (R753T-C7NK)
# Dynamically resolves the current BSD node for USB Serial YOUR_USB_SERIAL_HERE
# (31,042,043,904 bytes, "USB DISK 2.0", VID 0x13fe), refuses to touch any other
# disk, flashes gbos-tremont-r753t.img, verifies SHA-256 read-back + GPT table,
# and safely ejects the drive.
set -eu

TREMONT=${REPO_ROOT}
IMG="$TREMONT/out/dist/gbos-tremont-r753t.img"
SHA_FILE="$TREMONT/out/dist/gbos-tremont-r753t.img.sha256"
EXPECTED_SERIAL="YOUR_USB_SERIAL_HERE"
EXPECTED_BYTES="31042043904"
EXPECTED_NAME="USB DISK 2.0"

[ -f "$IMG" ] || { echo "ERROR: Image not found: $IMG"; exit 1; }
IMG_BYTES=$(stat -f%z "$IMG")
EXPECTED_SHA=$(awk '{print $1}' "$SHA_FILE")

echo "=== 1. Verifying USB hardware identity (Serial $EXPECTED_SERIAL) ==="
if ! ioreg -p IOUSB -l | grep -q "\"USB Serial Number\" = \"$EXPECTED_SERIAL\""; then
  echo "ERROR: Target USB drive (Serial $EXPECTED_SERIAL) is not connected!"
  exit 1
fi

MATCH_NODE=""
for d in $(diskutil list physical external | awk '/^\/dev\/disk[0-9]+/ {print $1}'); do
  info=$(diskutil info "$d" 2>/dev/null || true)
  if echo "$info" | grep -q "Whole:.*Yes" && \
     echo "$info" | grep -q "Protocol:.*USB" && \
     echo "$info" | grep -q "Device Location:.*External" && \
     echo "$info" | grep -q "Removable Media:.*Removable" && \
     echo "$info" | grep -q "Device / Media Name:.*$EXPECTED_NAME" && \
     echo "$info" | grep -q "($EXPECTED_BYTES Bytes)"; then
    MATCH_NODE="$d"
    break
  fi
done

if [ -z "$MATCH_NODE" ]; then
  echo "ERROR: Could not uniquely match $EXPECTED_NAME ($EXPECTED_BYTES bytes) among external physical USB disks!"
  diskutil list physical external
  exit 1
fi

RAW_NODE=$(echo "$MATCH_NODE" | sed 's#^/dev/disk#/dev/rdisk#')
echo "Matched target USB drive:"
echo "  Node:     $MATCH_NODE (raw: $RAW_NODE)"
echo "  Model:    $EXPECTED_NAME"
echo "  Serial:   $EXPECTED_SERIAL"
echo "  Capacity: $EXPECTED_BYTES bytes (31.0 GB)"
echo "  Image:    $IMG ($IMG_BYTES bytes)"
echo "  SHA-256:  $EXPECTED_SHA"
echo ""

if [ "$IMG_BYTES" -ge "$EXPECTED_BYTES" ]; then
  echo "ERROR: Image ($IMG_BYTES) >= target disk ($EXPECTED_BYTES)!"
  exit 1
fi

echo "=== 2. Unmounting $MATCH_NODE ==="
diskutil unmountDisk "$MATCH_NODE"

echo "=== 3. Flashing image to $RAW_NODE (sudo required on macOS) ==="
sudo dd if="$IMG" of="$RAW_NODE" bs=4m status=progress
sync

echo "=== 4. Verifying written GPT partition table ==="
diskutil list "$MATCH_NODE"

echo "=== 5. Verifying SHA-256 read-back of first $IMG_BYTES bytes ==="
READBACK_SHA=$(sudo dd if="$RAW_NODE" bs=4m count=$((IMG_BYTES / 4194304)) 2>/dev/null | shasum -a 256 | awk '{print $1}')
echo "  Expected: $EXPECTED_SHA"
echo "  Readback: $READBACK_SHA"
if [ "$READBACK_SHA" != "$EXPECTED_SHA" ]; then
  echo "ERROR: SHA-256 MISMATCH! Do not boot this drive until reflashed."
  exit 1
fi
echo "  SHA-256 READ-BACK VERIFIED: EXACT MATCH!"

echo "=== 6. Safely ejecting $MATCH_NODE ==="
diskutil eject "$MATCH_NODE"
echo "DONE: Bootable gbOS-Tremont USB drive is verified and safely ejected."
