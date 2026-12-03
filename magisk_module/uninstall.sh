#!/system/bin/sh
for n in rock_oc_mt6789 overclock_mt6789_v2 overclock_mt6789; do
  [ -d "/sys/module/$n" ] && rmmod "$n" 2>/dev/null
done
exit 0
