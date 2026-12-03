// patch_v2.js — drop into existing webroot/app.js: read new v2 nodes if present
// Compatible: if /sys/module/overclock_mt6789_v2 not found, falls back to v1 path automatically
// Add near PARAMS in app.js:
//
// const PARAMS_V2 = '/sys/module/overclock_mt6789_v2/parameters';
// const PARAMS_LEGACY = '/sys/module/overclock_mt6789/parameters';
// async function activeParams() {
//   const v2 = await ksuExec(`test -d ${PARAMS_V2} && echo v2 || echo v1`);
//   return v2.stdout.trim()==='v2' ? PARAMS_V2 : PARAMS_LEGACY;
// }
//
// New cards (optional, no breaking change):
// - Safety badge: read oc_safety_status (JSON) → show SoC/thermal/guard
// - Profile selector: oc_profile eco/balanced/extreme/custom
// - Auto-revert: oc_auto_revert_ms (0=off, 60000=60s)
// - Dry-run toggle: oc_dry_run (1=validate only)
//
// Example wiring (pseudo):
//   const safety = JSON.parse(await readParam('oc_safety_status'));
//   els.socBadge.textContent = safety.soc;
//   if (!safety.mt6789) toast('Bukan MT6789! OC diblok');
//
// Guard interval live via debugfs: /sys/kernel/debug/oc_mt6789_v2/guard_ms
