# rock_oc_mt6789

Helio G99 OC. It works. Don't overthink it.

> MT6789 (Helio G99) CPU + GPU overclock kernel module. Standalone, no Rock Project dependency. v1.0.0.

---

### changelog

**v1.2.0** — GPU undervolt = patched vendor_dlkm
- 45-OPP Vgpu table (1100 MHz @ 718.75 mV … 390 MHz @ 550 mV, Vsram 750 mV) copied from `mtk_gpufreq_mt6789.ko`, matched by freq on the working table
- new params: `gpu_uv_apply` (1=apply, 0=restore), `gpu_uv_result`
- `service.sh` applies UV after insmod; `touch gpu_uv_off` in module dir to skip
- **.ko must be rebuilt** from this source (bundled .ko is still v1.0.0)

**v1.1.0** — GPU panic fix (`__gpufreq_abort`), standalone (no DLKM)
- WebUI blocks Apply if Vgpu < max(stock OPP0, live OPP1)
- VSRAM = max(750 mV floor from OPP table, Vgpu), no longer mirrored down
- baseline path fixed to `/data/adb/modules/rock_oc_mt6789/`
- install warns if `.ko` vermagic != running kernel

---

### wtf is this

Patches `gpufreq` working table + `cpufreq-hw` LUT at runtime. No kernel rebuild.  
Forked from the original `overclock_mt6789.c` (you know the one) and rewritten because the original was... adventurous.

What's fixed:
- actually checks you are on MT6789 before bricking your phone
- doesn't poll like an idiot 20 times/sec doing nothing
- thermal guard (won't OC at 75°C, you're welcome)
- transactional patch — fails clean, doesn't leave half-baked OPP table
- `capable()` check so random app can't echo shit into sysfs

Full rant in [IMPROVEMENTS.md](./IMPROVEMENTS.md) if you care.

---

### build

You need kernel source for your device. If you don't have it, stop here.

```sh
make -C ~/kernel_mt6789 M=$PWD/addons/rock_oc_mt6789 modules

# output:
# rock_oc_mt6789.ko
```

clang, aarch64, whatever. You know the drill.

```sh
CROSS_COMPILE=aarch64-linux-gnu- CC=clang make KERNEL_SRC=~/kernel
```

Copy to `modules/`:

```sh
cp addons/rock_oc_mt6789/rock_oc_mt6789.ko modules/
```

---

### install

Flash as Magisk / KernelSU module. Or manually:

```sh
insmod modules/rock_oc_mt6789.ko
ls /sys/module/rock_oc_mt6789/parameters/
```

Uninstall:

```sh
rmmod rock_oc_mt6789
# or flash uninstall.sh — it does the same thing
```

Service script does baseline capture on boot (`baseline/stock.json`) before patching, so WebUI can show real stock values instead of already-OC'd garbage.

Force on non-MT6789 (not recommended, obviously):

```sh
touch /data/adb/modules/rock_oc_mt6789/.force_soc
reboot
```

---

### usage

All via sysfs. WebUI (KernelSU) does this for you, but if you like pain:

**GPU:**
```sh
echo 1600000 > /sys/module/rock_oc_mt6789/parameters/gpu_target_freq  # KHz
echo 92500   > /sys/module/rock_oc_mt6789/parameters/gpu_target_volt  # mV*100 (925.00 mV)
echo 92500   > /sys/module/rock_oc_mt6789/parameters/gpu_target_vsram # 0 = same as volt
echo 1       > /sys/module/rock_oc_mt6789/parameters/gpu_oc_apply
cat /sys/module/rock_oc_mt6789/parameters/gpu_oc_result
# {"status":"OK","msg":"idx0 freq=1600000 volt=92500 ..."}
```

Reset:
```sh
echo 0 > /sys/module/rock_oc_mt6789/parameters/gpu_target_freq
echo 1 > /sys/module/rock_oc_mt6789/parameters/gpu_oc_apply
```

**CPU:**
```sh
echo 2400000 > /sys/module/rock_oc_mt6789/parameters/cpu_ll_target_khz  # little
echo 2500000 > /sys/module/rock_oc_mt6789/parameters/cpu_b_target_khz   # big
echo 1       > /sys/module/rock_oc_mt6789/parameters/cpu_oc_apply
cat /sys/module/rock_oc_mt6789/parameters/cpu_oc_result
```

Limits: `stock + 60%` and `cpu_oc_ceiling_khz` (default 2600000, hard cap 3200000). Try to set 3.5GHz, it will just say `FAIL`.

**Profiles (lazy mode):**
```sh
echo balanced > /sys/module/rock_oc_mt6789/parameters/oc_profile
# eco | balanced | extreme | custom
# sets ceiling + thermal limit in one go
```

**Dry run (test without applying):**
```sh
echo 1 > /sys/module/rock_oc_mt6789/parameters/oc_dry_run
echo 1700000 > /sys/module/rock_oc_mt6789/parameters/gpu_target_freq
echo 1 > /sys/module/rock_oc_mt6789/parameters/gpu_oc_apply
cat /sys/module/rock_oc_mt6789/parameters/gpu_oc_result
# {"status":"DRYRUN", ...}
echo 0 > /sys/module/rock_oc_mt6789/parameters/oc_dry_run
```

---

### sysfs cheat sheet

| param | perms | description |
|-------|-------|-------------|
| `gpu_target_freq` | rw | KHz, 0 = disable, 375000–1750000 |
| `gpu_target_volt` | rw | mV*100, 50000–100000 |
| `gpu_target_vsram` | rw | mV*100, 0 = auto = volt |
| `gpu_oc_apply` | w | write 1 to apply |
| `gpu_oc_result` | r | JSON OK/FAIL |
| `cpu_ll_target_khz` | rw | little cluster |
| `cpu_b_target_khz` | rw | big cluster |
| `cpu_oc_apply` | w | write 1 |
| `cpu_oc_result` | r | JSON |
| `cpu_ll_min_khz` / `cpu_b_min_khz` | rw | persistent min lock (0 = off) |
| `cpu_oc_ceiling_khz` | rw | runtime ceiling |
| `oc_profile` | rw | eco/balanced/extreme/custom |
| `oc_thermal_limit_mc` | rw | mC, default 65000, 0 = off |
| `oc_auto_revert_ms` | rw | auto-revert after N ms |
| `oc_dry_run` | rw | 1 = validate only |
| `oc_safety_status` | r | JSON snapshot |
| `oc_soc_info` | r | DT model/compat |
| `oc_version` | r | 1.0.0 |
| `gpu_opp_dump` | r | live OPP table |
| `cpu_lut_dump` | r | RAM vs MMIO LUT |
| `cpu_qos_dump` | r | qos vs policy |
| `cpu_stats_refresh` | rw | 1=little 2=big |

debugfs: `/sys/kernel/debug/rock_oc_mt6789/{gpu_opp,cpu_lut,qos,safety}`

---

### WebUI

`webroot/` is a KernelSU WebUI. Just works.

- Home shows live freq/volt (polls `scaling_cur_freq` + `ged current_freqency`)
- OC sliders are capped by real stock floor (from `baseline/stock.json`, not guessed)
- Control tab writes `scaling_governor/min/max` directly

Patched in `webroot/rock_oc_patch.js` — reads `oc_safety_status` for the badge.

---

### wtf is that footer `SVS AUTO • HARD CAP 3.2 GHz • +60% STOCK`

seen in CPU OC panel. super senior TL;DR:

- `SVS AUTO` — there is **no CPU volt slider** and that's intentional. GPU has `volt/vsram` because it patches `working_table[0]` directly. CPU patches only `LUT freq` (`rock_oc_mt6789.c:639` `patch_cluster_idx0()`), voltage is owned by MediaTek SVS (Smart Voltage Scaling) — hardware picks the volt for that freq from its own calibrated table. you touch freq, SVS touches volt. if you want manual volt, go write your own PMIC driver.
- `HARD CAP 3.2 GHz` — compile-time backstop `MAX_OC_HARD_CEILING_KHZ=3200000` `rock_oc_mt6789.c:569`. even if you `echo 4000000 > cpu_oc_ceiling_khz` it returns `-ERANGE`. i put it there so you can't typo yourself into a bootloop. it's not a target, it's a seatbelt.
- `+60% STOCK` — runtime guard `MAX_OC_PERCENT_OVER_STOCK=60` `rock_oc_mt6789.c:652`. `cap = stock + 60%` then `cap = min(cap, cpu_oc_ceiling_khz)`. stock 2200 → max 3520, but ceiling is 2600 so you get 2600. try beyond that → `FAIL: exceeds 60%`. keeps you from being creative with numbers you don't understand.

yeah it's just a label. it does nothing except tell you why your `echo 3000000` failed. read it once, then ignore it.

---

### don't be stupid

- POCO M5 / ROCK MT6789 only. It will refuse on other SoCs for a reason.
- Every MHz above stock is on stock voltage. SVS handles it until it doesn't. If it crashes, it crashes.
- Raise ceiling in 50–100MHz steps. Stress test between each. Don't jump 2.2 → 3.2 and cry.
- Thermal throttle is not a suggestion. `oc_thermal_limit_mc` exists for a reason.
- `oc_auto_revert_ms=60000` is your friend for testing. Use it.
- If you set `oc_force_soc=1` on a non-MT6789 device, you own the brick.

---

### debug

```sh
cat /sys/module/rock_oc_mt6789/parameters/oc_safety_status
cat /sys/module/rock_oc_mt6789/parameters/gpu_oc_result
cat /sys/module/rock_oc_mt6789/parameters/cpu_oc_result
cat /sys/kernel/debug/rock_oc_mt6789/safety
dmesg | grep rock_oc
```

---

### license

GPL-2.0. Original `overclock_mt6789.c` by Anomali1304. This rewrite by Rock OC Team.  
Do whatever, but don't sell it as yours. That's just lame.

---

*yeah i know the code needs comments. it has comments. read them.*
