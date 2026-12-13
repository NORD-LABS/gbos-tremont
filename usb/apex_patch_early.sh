#!/postinstall/busybox sh
# Early APEX patcher run via static /postinstall/busybox sh immediately after
# `exec_start apexd-bootstrap` and BEFORE `perform_apex_config` (linkerconfig).
# Replaces Panther Lake /apex/com.android.runtime/{bin/linker64,lib64/bionic/*}
# (which use LZCNT inside BionicAllocator and crash on Tremont with "invalid type: 60")
# and APEX libcrypto.so copies with our Tremont-safe versions.
BB=/postinstall/busybox
M=/postinstall/gbos/patched/MANIFEST
klog() { echo "<6>gbos-apex-early: $*" > /dev/kmsg 2>/dev/null || true; }

[ -f "$M" ] || { klog "$M missing"; exit 0; }
klog "patching activated APEXes before linkerconfig..."
ok=0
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
klog "done ($ok APEX bind mounts applied)"
