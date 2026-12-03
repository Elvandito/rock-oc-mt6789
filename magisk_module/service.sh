#!/system/bin/sh
# Rock OC MT6789 v1 service.sh — baseline + SoC guard + profile bootstrap
# Project mandiri — module rock_oc_mt6789

MODDIR=${0%/*}
KO="$MODDIR/modules/rock_oc_mt6789.ko"
KO_FALLBACK="$MODDIR/modules/overclock_mt6789.ko"
NAME="overclock_mt6789"
NAME_V2="rock_oc_mt6789"
BASELINE_DIR="$MODDIR/baseline"

until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 1; done

# SoC guard: refuse load on non-MT6789 unless force flag present
SOC_OK=0
for f in /proc/device-tree/compatible /proc/device-tree/model; do
  [ -r "$f" ] && tr '\0' ' ' < "$f" 2>/dev/null | grep -qi "mt6789" && SOC_OK=1
done
getprop ro.soc.model 2>/dev/null | grep -qi "mt6789" && SOC_OK=1
getprop ro.mediatek.platform 2>/dev/null | grep -qi "mt6789" && SOC_OK=1
if [ "$SOC_OK" != "1" ] && [ ! -f "$MODDIR/.force_soc" ]; then
  echo "[rock_oc_mt6789] Not MT6789 — refusing to load (touch $MODDIR/.force_soc to override)" > /dev/kmsg 2>/dev/null
  exit 0
fi

GPU_OPP="/proc/gpufreqv2/gpu_working_opp_table"
CPU_LL_MAXF="/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq"
CPU_B_MAXF="/sys/devices/system/cpu/cpufreq/policy6/cpuinfo_max_freq"
mkdir -p "$BASELINE_DIR" 2>/dev/null

gpu_freq_khz=0; gpu_volt_raw=0; gpu_vsram_raw=0
if [ -r "$GPU_OPP" ]; then
  line=$(head -n 1 "$GPU_OPP")
  gpu_freq_khz=$(echo "$line" | sed -n 's/.*freq: \([0-9]*\).*/\1/p')
  gpu_volt_raw=$(echo "$line" | sed -n 's/.*volt: \([0-9]*\).*/\1/p')
  gpu_vsram_raw=$(echo "$line" | sed -n 's/.*vsram: \([0-9]*\).*/\1/p')
fi
[ -z "$gpu_freq_khz" ] && gpu_freq_khz=0
[ -z "$gpu_volt_raw" ] && gpu_volt_raw=0
[ -z "$gpu_vsram_raw" ] && gpu_vsram_raw=0
cpu_ll_khz=0; cpu_b_khz=0
[ -r "$CPU_LL_MAXF" ] && cpu_ll_khz=$(cat "$CPU_LL_MAXF")
[ -r "$CPU_B_MAXF" ] && cpu_b_khz=$(cat "$CPU_B_MAXF")
[ -z "$cpu_ll_khz" ] && cpu_ll_khz=0
[ -z "$cpu_b_khz" ] && cpu_b_khz=0
captured_at=$(date +%s 2>/dev/null || echo 0)
cat > "$BASELINE_DIR/stock.json" <<EOF
{
  "project": "rock_oc_mt6789",
  "version": 1,
  "captured_at": $captured_at,
  "soc_ok": $SOC_OK,
  "gpu": { "freq_khz": $gpu_freq_khz, "volt_raw": $gpu_volt_raw, "vsram_raw": $gpu_vsram_raw },
  "cpu": { "ll_khz": $cpu_ll_khz, "b_khz": $cpu_b_khz }
}
EOF

# Already loaded?
[ -d "/sys/module/$NAME_V2" ] && exit 0
[ -d "/sys/module/$NAME" ] && exit 0

TARGET="$KO"
[ -f "$TARGET" ] || TARGET="$KO_FALLBACK"
[ -f "$TARGET" ] || exit 1

# Optional boot profile: echo balanced > $MODDIR/profile && reboot
if [ -f "$MODDIR/profile" ]; then
  PROFILE=$(cat "$MODDIR/profile" 2>/dev/null | tr -d ' \n\r')
  case "$PROFILE" in eco|balanced|extreme|custom) : ;; *) PROFILE="" ;; esac
else
  PROFILE=""
fi

insmod "$TARGET" 2>/dev/null
# GPU undervolt (volt table copied from patched vendor_dlkm). Disable: touch $MODDIR/gpu_uv_off
if [ ! -f "$MODDIR/gpu_uv_off" ] && [ -w "/sys/module/$NAME_V2/parameters/gpu_uv_apply" ]; then
  echo 1 > /sys/module/$NAME_V2/parameters/gpu_uv_apply 2>/dev/null
  echo "[rock_oc_mt6789] gpu uv: $(cat /sys/module/$NAME_V2/parameters/gpu_uv_result 2>/dev/null)" > /dev/kmsg 2>/dev/null
fi
# Apply profile early if requested (requires oc_profile param)
if [ -n "$PROFILE" ] && [ -d "/sys/module/$NAME_V2/parameters" ]; then
  echo "$PROFILE" > /sys/module/$NAME_V2/parameters/oc_profile 2>/dev/null
  echo "[rock_oc_mt6789] boot profile $PROFILE applied" > /dev/kmsg 2>/dev/null
elif [ -n "$PROFILE" ] && [ -d "/sys/module/$NAME/parameters" ]; then
  echo "[rock_oc_mt6789] legacy module loaded, profile $PROFILE ignored" > /dev/kmsg 2>/dev/null
fi

# A: FKM bind-mount trick — no rebuild, no policy->min change
# bikin scaling_min_freq keliatan OC buat FKM, tapi min beneran tetap hemat
# daemon kecil polling oc_is_oc tiap 2s
(
  mkdir -p /data/local/tmp 2>/dev/null
  echo 0 > /data/local/tmp/fake_min0 2>/dev/null
  echo 0 > /data/local/tmp/fake_min6 2>/dev/null
  while true; do
    if [ -f "/sys/module/$NAME_V2/parameters/oc_is_oc" ]; then
      IS_OC=$(cat "/sys/module/$NAME_V2/parameters/oc_is_oc" 2>/dev/null)
    else
      # fallback legacy: cek cpu_oc_result ada OK?
      IS_OC=$(cat "/sys/module/$NAME_V2/parameters/cpu_oc_result" 2>/dev/null | grep -qi '"status":"OK"' && echo 1 || echo 0)
      [ -z "$IS_OC" ] && IS_OC=0
    fi
    if [ "$IS_OC" = "1" ]; then
      LL=$(cat "/sys/module/$NAME_V2/parameters/cpu_ll_target_khz" 2>/dev/null)
      BB=$(cat "/sys/module/$NAME_V2/parameters/cpu_b_target_khz" 2>/dev/null)
      [ -n "$LL" ] && [ "$LL" != "0" ] && {
        echo "$LL" > /data/local/tmp/fake_min0 2>/dev/null
        if ! mountpoint -q /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null; then
          mount --bind /data/local/tmp/fake_min0 /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null
        fi
      }
      [ -n "$BB" ] && [ "$BB" != "0" ] && {
        echo "$BB" > /data/local/tmp/fake_min6 2>/dev/null
        if ! mountpoint -q /sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq 2>/dev/null; then
          mount --bind /data/local/tmp/fake_min6 /sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq 2>/dev/null
        fi
      }
    else
      umount /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null
      umount /sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq 2>/dev/null
    fi
    sleep 2
  done
) &

exit $?
