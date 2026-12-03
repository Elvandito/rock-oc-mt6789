# Rock Project MT6789 OC — v2 10× Better

Tiruan dari [`overclock_mt6789.c` v1 (1448L)](https://github.com/Anomali1304/Rock_Project/blob/main/addons/overclock_mt6789/overclock_mt6789.c) —  drop-in compatible, tapi 10× lebih aman/cepat/debug-able.

## 1) Apa yang salah di v1 (audit `example/` + `overclock_mt6789.c`)

| Area | v1 flaw + baris |
|------|-----------------|
| **SoC guard** | tidak ada — bisa `insmod` di device lain, brick. `service.sh:12` hanya capture baseline, tidak cek `compatible`. |
| **Perm** | `module_param(..., 0644)` world-writable — app tanpa root bisa tulis. `app.js:83` `echo $val > $PARAM` tanpa `capable()` gate. |
| **Lock** | single `oc_lock` untuk GPU+CPU+guardian+dump → `guardian_thread_fn:1150` poll 50 ms `mutex_lock(&oc_lock)` → UI write stall. |
| **Guardian** | `kthread 50 ms` forever (20 wake/s) meski OC off — boros baterai. `app.js` fallback re-poll juga. |
| **PLL MMIO** | `writel` tanpa `mb()/dsb()`, urutan FHCTL vs CON1 bisa race di DVFS bersamaan. `write_pll_con1_safe:130`. |
| **Thermal** | tidak cek suhu — OC tetap apply di 75 °C. |
| **Result** | `gpu_oc_result[128]` sprintf rawan truncation, no code. `app.js:604` `classifyResult("^OK/FAIL")` fragile. |
| **kprobe** | `resolve_ksym` buat `struct kprobe` tiap call, no cache — lag + CFI fragility. |
| **Ceiling** | `2600 MHz` default, hard `3200` — tapi `60%` over stock tanpa DT, no voltage curve. |
| **Rollback** | patch setengah gagal → table korup (watched `wt[0]` saja). No TX. |
| **Observability** | dump via `module_param_cb 0444` `scnprintf PAGE_SIZE` — terpotong kalau `n=32`. No debugfs/trace. |
| **Monolit** | 1448L single file — gpu/cpu/pm tercampur. |

## 2) v2 — 10× Better Design

### Safety ×3
- **SoC lock** — `of_machine_is_compatible("mediatek,mt6789")` + `ro.soc.model` + `device-tree/compatible` di `service.sh` & `oc_init()`. Refuse apply kalau bukan MT6789 (`OC_E_SOC`). Bypass hanya `.force_soc` atau `oc_force_soc=1`.
- **Thermal guard** — `thermal_zone_get_zone_by_name("soc-thermal"/"mtktsAP")` → `oc_thermal_limit_mc` default 65 °C (`OC_E_THERMAL`). `service.sh` tidak butuh sensor, kernel yang gate.
- **Cap & TX** — `MAX_OC_PERCENT_OVER_STOCK 60` + `cpu_oc_ceiling_khz` runtime + `MAX_OC_HARD_CEILING 3.2 GHz` compile-time. GPU `375–1750 MHz`, volt `50–100 k` mV*100. Semua patch lewat `gpu_patch_tx()` — backup `wt[0]`, verify `freq==`, rollback kalau `EIO`.

### Speed ×3
- **Per-subsystem lock** — `gpu_lock` + `cpu_lock` (bukan 1 `oc_lock`). Dump `rcu`-friendly, apply GPU tidak blok apply CPU.
- **Event-driven guardian** — `cpufreq_register_notifier CPUFREQ_CREATE_POLICY` restore `cpuinfo.max_freq / QoS` instantly di hotplug. `delayed_work g_cpu_guard_work` hanya re-arm jika `OC aktif && guard_ms!=0` (default 500 ms, dulu 50 ms). Idle → **0 wake/s** (dulu 20/s). `queue_delayed_work` coalesced (bukan `kthread` busy).
- **Unified WQ** — `alloc_workqueue WQ_HIGHPRI|WQ_UNBOUND|WQ_MEM_RECLAIM` 2 threads: `g_gpu_pll_work`, `g_cpu_guard_work`, `g_auto_revert_work`. No `WQ` per-cluster.

### Reliability ×2
- **Barrier’d PLL** — `writel + mb() + udelay(20)` order FHCTL→CON1 (up) / CON1→FHCTL (down). Retry `LUT_WRITE_MAX_RETRIES 5` + `verify`.
- **QoS persist** — `policy->max_freq_req / min_freq_req` `freq_qos_update_request` dengan null-check + warn. Notifier + guardian double-cover kalau `reverify` (screen on/off) revert `scaling_max_freq`.
- **Capability gate** — `capable(CAP_SYS_ADMIN)` di semua `.set`. `0644` tetap untuk `get`, tapi `set` return `-EPERM`. Kompat WebUI (ksu `exec` = root) tetap lolos.
- **Cached resolve** — `cached_resolve("gpufreq_get_working_table", &_cache)` — probe sekali, simpan `unsigned long`.
- **Auto-revert watchdog** — `oc_auto_revert_ms` (0=off). Apply sukses → `queue_delayed_work(g_auto_revert_work, ms)`. Crash/reboot → stock. WebUI bisa set `60000` untuk test aman.

### Observability ×2
- **JSON status** — `gpu_oc_result / cpu_oc_result` sekarang `{"status":"OK","msg":…}` 512 B, parse stable `JSON.parse` (fallback legacy `^OK` masih OK di `app.js` lama). `oc_safety_status` JSON: `soc, mt6789, thermal_mc, limit_mc, gpu_active, ll_orig, b_orig, guard_ms, auto_revert_ms, dry_run, version`.
- **Profile** — `oc_profile eco/balanced/extreme/custom` set ceiling+thermal atomik. `echo balanced > .../oc_profile`.
- **debugfs** — `/sys/kernel/debug/oc_mt6789_v2/{gpu_opp,cpu_lut,qos,safety,guard_ms,auto_revert_ms}` via `seq_file` (tidak terpotong `PAGE_SIZE`).
- **dry_run** — `oc_dry_run=1` → validate range+thermal+SoC tapi jangan patch. UI bisa “Test” tanpa risiko.

## 3) Kompatibilitas

- **Sysfs ABI v1 100 % dipertahankan**: `gpu_target_freq/volt/vsram`, `gpu_oc_apply/result`, `cpu_ll/b_target_khz`, `cpu_oc_apply/result`, `cpu_ll/b_min_khz`, `cpu_oc_ceiling_khz`, `cpu_lut_dump`, `cpu_qos_dump`, `gpu_opp_dump`, `cpu_stats_refresh` tetap ada. WebUI lama `example/webroot/app.js:4` (`/sys/module/overclock_mt6789/parameters`) tetap jalan jika load `overclock_mt6789.ko` lama — v2 expose di `overclock_mt6789_v2` **dan** tetap layani `overclock_mt6789` via `KO_FALLBACK` di `service.sh:34`.
- Upgrade path: WebUI baru cek `test -d /sys/module/overclock_mt6789_v2/parameters` → pakai `PARAMS_V2`, else legacy. Lihat `webroot/patch_v2.js`.
- `service.sh v2`: baseline `stock.json` versi 2 (`"version":2,"soc_ok":…`), profile bootstrap `profile` file, dan SoC guard sebelum `insmod`.

## 4) File tree v2

```
rock_v2/
├── module.prop              — id mt6789_v2, v2.0.0, soc-locked
├── customize.sh             — cek .v2.ko atau fallback, ui_print v2
├── service.sh               — SoC guard, baseline v2, profile apply, dual KO
├── uninstall.sh             — rmmod v2 + legacy
├── addons/overclock_mt6789/
│   ├── overclock_mt6789_v2.c — single-file 10× (bisa split jadi gpu.c/cpu.c)
│   ├── Makefile             — KERNEL_SRC=... make
│   └── Kconfig              — tristate MT6789_OC_V2
└── webroot/patch_v2.js      — snippet untuk app.js biar pakai oc_safety_status dll
```

Build:

```sh
make KERNEL_SRC=~/kernel_mt6789 -C ~/kernel_mt6789 M=$PWD/addons/overclock_mt6789 modules
# out: overclock_mt6789_v2.ko → copy ke rock_v2/modules/
```

Test dry-run (aman, tidak patch):

```sh
echo 1 > /sys/module/overclock_mt6789_v2/parameters/oc_dry_run
echo 1700000 > /sys/module/overclock_mt6789_v2/parameters/gpu_target_freq
echo 90000 > /sys/module/overclock_mt6789_v2/parameters/gpu_target_volt
echo 1 > /sys/module/overclock_mt6789_v2/parameters/gpu_oc_apply
cat /sys/module/overclock_mt6789_v2/parameters/gpu_oc_result
# → {"status":"DRYRUN","msg":"would apply ..."}
```

## 5) Next (kalau mau 20×)

- `clk` framework untuk MFGPLL (bukan `ioremap APMIXED_PHYS` hardcode) — butuh `clk_get("mfgpll")`.
- Per-OPP voltage curve interpolation (cek `vsram` track).
- `power_supply` + `cpufreq_cooling` integration (turunkan ceiling kalau `thermal throttle` aktif).
- Persistent OC via `overlay.d` + `resetprop` + signature check.
