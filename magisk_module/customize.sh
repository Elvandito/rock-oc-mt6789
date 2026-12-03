#!/system/bin/sh
# Rock OC v1 customize.sh — project mandiri

for KO in "$MODPATH/modules/rock_oc_mt6789.ko" "$MODPATH/modules/overclock_mt6789.ko"; do
  [ -f "$KO" ] && FOUND=1
done
[ "$FOUND" = "1" ] || abort "! Kernel module not found (expected modules/rock_oc_mt6789.ko)"

set_perm "$MODPATH/customize.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
for KO in "$MODPATH/modules/"*.ko; do [ -f "$KO" ] && set_perm "$KO" 0 0 0644; done

ui_print "- Rock OC MT6789 v1.1.0"
ui_print "- Project mandiri — Standalone Helio G99 OC"
ui_print "- SoC guard ON (touch .force_soc to bypass)"
ui_print "- debugfs at /sys/kernel/debug/rock_oc_mt6789/"
ui_print "- Standalone: no DLKM flash needed (OPP patched at runtime)"
ui_print "- GPU guard: VSRAM >= 750 mV, Vgpu >= stock/OPP1"

# warn if kernel differs from the one the .ko was built for (insmod would fail)
KO_MAIN="$MODPATH/modules/rock_oc_mt6789.ko"
[ -f "$KO_MAIN" ] || KO_MAIN="$MODPATH/modules/overclock_mt6789.ko"
KO_VER=$(strings "$KO_MAIN" 2>/dev/null | sed -n 's/^vermagic=\([^ ]*\).*/\1/p' | head -n 1)
[ -n "$KO_VER" ] && [ "$KO_VER" != "$(uname -r)" ] && ui_print "! .ko built for $KO_VER, running $(uname -r) — insmod may fail"
:
