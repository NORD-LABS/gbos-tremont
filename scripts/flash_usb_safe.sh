#!/bin/sh
# Safe, verified USB flasher for gbOS-Tremont disk images (macOS and Linux).
#
# Safety guarantees:
#   - Refuses to write to internal/non-removable system disks
#   - Requires explicit --device <path> (or --serial <usb_serial> on macOS)
#   - Verifies image size < target disk size before writing
#   - Prompts for explicit interactive confirmation (type "FLASH") unless --yes is passed
#   - Performs SHA-256 read-back verification of the written bytes and safely ejects
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
IMG=${IMG:-"$REPO_ROOT/out/dist/gbos-tremont-r753t.img"}
SHA_FILE=${SHA_FILE:-"${IMG}.sha256"}
TARGET_DEV=""
TARGET_SERIAL=""
ASSUME_YES=0

usage() {
  cat <<EOF
Usage: $0 [--device /dev/diskN | /dev/sdX] [--serial USB_SERIAL] [--image PATH] [--yes]

Options:
  --device PATH     Target whole removable USB block device (e.g. /dev/disk6 on macOS, /dev/sdb on Linux)
  --serial SERIAL   (macOS) Dynamically resolve an external removable USB disk by USB Serial Number
  --image PATH      Path to disk image (default: \$REPO_ROOT/out/dist/gbos-tremont-r753t.img)
  --yes             Skip interactive confirmation prompt (still enforces all hardware safety checks)
  -h, --help        Show this help message
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --device)  TARGET_DEV=$2; shift 2 ;;
    --serial)  TARGET_SERIAL=$2; shift 2 ;;
    --image)   IMG=$2; SHA_FILE="${IMG}.sha256"; shift 2 ;;
    --yes)     ASSUME_YES=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

[ -f "$IMG" ] || { echo "ERROR: Disk image not found: $IMG" >&2; exit 1; }
OS=$(uname -s)

if [ "$OS" = "Darwin" ]; then
  IMG_BYTES=$(stat -f%z "$IMG")
  if [ -f "$SHA_FILE" ]; then
    EXPECTED_SHA=$(awk '{print $1}' "$SHA_FILE")
  else
    echo "Computing SHA-256 of $IMG..."
    EXPECTED_SHA=$(shasum -a 256 "$IMG" | awk '{print $1}')
  fi

  if [ -z "$TARGET_DEV" ] && [ -n "$TARGET_SERIAL" ]; then
    if ! ioreg -p IOUSB -l | grep -q "\"USB Serial Number\" = \"$TARGET_SERIAL\""; then
      echo "ERROR: USB device with serial '$TARGET_SERIAL' is not connected." >&2
      exit 1
    fi
    echo "Connected external physical disks:"
    diskutil list physical external
    echo "ERROR: On macOS, pass --device /dev/diskN explicitly after confirming the node above." >&2
    exit 1
  fi

  if [ -z "$TARGET_DEV" ]; then
    echo "Connected external physical disks:"
    diskutil list physical external
    echo ""
    echo "Re-run with --device /dev/diskN (NEVER select /dev/disk0 or any internal drive)."
    exit 1
  fi

  INFO=$(diskutil info "$TARGET_DEV" 2>/dev/null) || { echo "ERROR: Invalid device $TARGET_DEV" >&2; exit 1; }
  echo "$INFO" | grep -q "Whole:.*Yes"              || { echo "ERROR: $TARGET_DEV is not a whole disk." >&2; exit 1; }
  echo "$INFO" | grep -q "Device Location:.*External" || { echo "ERROR: Refusing non-external disk $TARGET_DEV!" >&2; exit 1; }
  echo "$INFO" | grep -q "Protocol:.*USB"            || { echo "ERROR: Refusing non-USB disk $TARGET_DEV!" >&2; exit 1; }
  echo "$INFO" | grep -q "Removable Media:.*Removable" || { echo "ERROR: Refusing non-removable disk $TARGET_DEV!" >&2; exit 1; }

  DISK_BYTES=$(echo "$INFO" | sed -n 's/.*(\([0-9][0-9]*\) Bytes).*/\1/p' | head -n 1)
  DISK_NAME=$(echo "$INFO" | sed -n 's/.*Device \/ Media Name:[[:space:]]*//p' | head -n 1)
  RAW_DEV=$(echo "$TARGET_DEV" | sed 's#^/dev/disk#/dev/rdisk#')

  [ -n "$DISK_BYTES" ] && [ "$IMG_BYTES" -lt "$DISK_BYTES" ] || {
    echo "ERROR: Image ($IMG_BYTES bytes) does not fit on $TARGET_DEV ($DISK_BYTES bytes)." >&2
    exit 1
  }

  echo "=== Target USB Drive Verified (macOS) ==="
  echo "  Device:   $TARGET_DEV (raw: $RAW_DEV)"
  echo "  Model:    $DISK_NAME"
  echo "  Capacity: $DISK_BYTES bytes"
  echo "  Image:    $IMG ($IMG_BYTES bytes)"
  echo "  SHA-256:  $EXPECTED_SHA"
  if [ "$ASSUME_YES" != 1 ]; then
    printf '\nALL DATA ON %s (%s) WILL BE ERASED. Type FLASH to continue: ' "$TARGET_DEV" "$DISK_NAME"
    read -r reply
    [ "$reply" = "FLASH" ] || { echo "Aborted."; exit 1; }
  fi

  diskutil unmountDisk "$TARGET_DEV"
  sudo dd if="$IMG" of="$RAW_DEV" bs=4m status=progress
  sync
  diskutil list "$TARGET_DEV"

  echo "=== Verifying SHA-256 read-back ==="
  diskutil unmountDisk "$TARGET_DEV" >/dev/null 2>&1 || true
  READBACK_SHA=$(sudo dd if="$RAW_DEV" bs=1m count=$((IMG_BYTES / 1048576)) 2>/dev/null | shasum -a 256 | awk '{print $1}')
  echo "  Expected: $EXPECTED_SHA"
  echo "  Readback: $READBACK_SHA"
  [ "$READBACK_SHA" = "$EXPECTED_SHA" ] || { echo "ERROR: SHA-256 MISMATCH!" >&2; exit 1; }
  diskutil eject "$TARGET_DEV"
  echo "DONE: USB drive verified and safely ejected."

elif [ "$OS" = "Linux" ]; then
  IMG_BYTES=$(stat -c%s "$IMG")
  if [ -f "$SHA_FILE" ]; then
    EXPECTED_SHA=$(awk '{print $1}' "$SHA_FILE")
  else
    EXPECTED_SHA=$(sha256sum "$IMG" | awk '{print $1}')
  fi

  if [ -z "$TARGET_DEV" ]; then
    echo "Connected removable USB disks:"
    lsblk -d -o NAME,TRAN,RM,SIZE,MODEL,SERIAL | grep -E "NAME|usb" || true
    echo ""
    echo "Re-run with --device /dev/sdX."
    exit 1
  fi

  TRAN=$(lsblk -dn -o TRAN "$TARGET_DEV" 2>/dev/null || true)
  RM=$(lsblk -dn -o RM "$TARGET_DEV" 2>/dev/null || true)
  DISK_BYTES=$(lsblk -dbn -o SIZE "$TARGET_DEV" 2>/dev/null || true)
  MODEL=$(lsblk -dn -o MODEL "$TARGET_DEV" 2>/dev/null || true)

  [ "$TRAN" = "usb" ] && [ "$RM" = "1" ] || {
    echo "ERROR: Refusing $TARGET_DEV (TRAN=$TRAN RM=$RM); must be a removable USB whole disk." >&2
    exit 1
  }
  [ -n "$DISK_BYTES" ] && [ "$IMG_BYTES" -lt "$DISK_BYTES" ] || {
    echo "ERROR: Image ($IMG_BYTES bytes) does not fit on $TARGET_DEV ($DISK_BYTES bytes)." >&2
    exit 1
  }

  echo "=== Target USB Drive Verified (Linux) ==="
  echo "  Device:   $TARGET_DEV"
  echo "  Model:    $MODEL"
  echo "  Capacity: $DISK_BYTES bytes"
  echo "  Image:    $IMG ($IMG_BYTES bytes)"
  echo "  SHA-256:  $EXPECTED_SHA"
  if [ "$ASSUME_YES" != 1 ]; then
    printf '\nALL DATA ON %s (%s) WILL BE ERASED. Type FLASH to continue: ' "$TARGET_DEV" "$MODEL"
    read -r reply
    [ "$reply" = "FLASH" ] || { echo "Aborted."; exit 1; }
  fi

  for part in "${TARGET_DEV}"?*; do
    [ -b "$part" ] && sudo umount "$part" 2>/dev/null || true
  done
  sudo dd if="$IMG" of="$TARGET_DEV" bs=4M conv=fsync status=progress
  sync
  sudo sfdisk -l "$TARGET_DEV"

  echo "=== Verifying SHA-256 read-back ==="
  READBACK_SHA=$(sudo dd if="$TARGET_DEV" bs=1M count=$((IMG_BYTES / 1048576)) iflag=direct 2>/dev/null | sha256sum | awk '{print $1}')
  echo "  Expected: $EXPECTED_SHA"
  echo "  Readback: $READBACK_SHA"
  [ "$READBACK_SHA" = "$EXPECTED_SHA" ] || { echo "ERROR: SHA-256 MISMATCH!" >&2; exit 1; }
  echo "DONE: USB drive verified."
else
  echo "ERROR: Unsupported host OS: $OS" >&2
  exit 1
fi
