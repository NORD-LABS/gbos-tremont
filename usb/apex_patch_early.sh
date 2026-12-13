#!/postinstall/busybox sh
# Early APEX patcher run via static /postinstall/busybox sh immediately after
# `exec_start apexd-bootstrap` (BEFORE `perform_apex_config` / `linkerconfig`)
# and again after `wait_for_prop apexd.status activated` (BEFORE `zygote-start`).
#
# 1. Replaces Panther Lake /apex/com.android.runtime/{bin/linker64,lib64/bionic/*}
#    (which use LZCNT inside BionicAllocator) and APEX libcrypto.so copies with
#    our Tremont-safe versions from MANIFEST.
# 2. Bind-mounts SELinux-labeled tzcnt/lzcnt-trapped APEX ELFs (com.android.art
#    libart.so/dex2oat64, adbd, statsd, tethering, audio.desktop, etc.) from
#    /postinstall/tzpatch/apex/<pkg>/<rel> over /apex/<pkg>/<rel> and /apex/<pkg>@*/<rel>.
BB=/postinstall/busybox
M=/postinstall/gbos/patched/MANIFEST
TZLIST=/postinstall/gbos/patched/tzpatch_apex.list
TZROOT=/postinstall/tzpatch
klog() { echo "<6>gbos-apex-early: $*" > /dev/kmsg 2>/dev/null || true; }

ok=0
if [ -f "$M" ]; then
  klog "patching activated APEXes from MANIFEST..."
  while read -r kind rel want file rest; do
    [ "$kind" = apex ] || continue
    P=/postinstall/gbos/$file
    [ -f "$P" ] || continue
    ours=$($BB sha256sum "$P" | $BB cut -d' ' -f1)
    for d in /apex/*; do
      f=$d/$rel
      [ -f "$f" ] || continue
      have=$($BB sha256sum "$f" | $BB cut -d' ' -f1)
      [ "$have" = "$ours" ] && continue
      if [ "$have" = "$want" ]; then
        if $BB mount -o bind "$P" "$f" 2>/dev/null; then
          klog "patched $f"
          ok=$((ok + 1))
        else
          klog "bind FAILED $f"
        fi
      fi
    done
  done < "$M"
fi

tz_ok=0
tz_skip=0
if [ -f "$TZLIST" ] && [ -d "$TZROOT/apex" ]; then
  $BB awk '{print $2}' /proc/mounts > /dev/tz_apex_mounts.tmp 2>/dev/null || true
  while read -r pkg rel; do
    [ -n "$pkg" ] && [ -n "$rel" ] || continue
    src="$TZROOT/apex/$pkg/$rel"
    [ -f "$src" ] || continue
    for d in "/apex/$pkg" /apex/"$pkg"@*; do
      dst="$d/$rel"
      [ -f "$dst" ] || continue
      if $BB grep -qxF "$dst" /dev/tz_apex_mounts.tmp 2>/dev/null; then
        tz_skip=$((tz_skip + 1))
        continue
      fi
      if $BB mount -o bind "$src" "$dst" 2>/dev/null; then
        tz_ok=$((tz_ok + 1))
      fi
    done
  done < "$TZLIST"
  $BB rm -f /dev/tz_apex_mounts.tmp 2>/dev/null || true
fi

klog "done ($ok donor APEX binds, $tz_ok tzpatch APEX binds, $tz_skip skipped)"
