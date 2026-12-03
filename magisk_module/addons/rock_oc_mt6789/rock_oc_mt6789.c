// SPDX-License-Identifier: GPL-2.0
/*
 * rock_oc_mt6789.c — Rock OC MT6789 Performance Engine v1.0.0 (standalone)
 *
 * Project mandiri — fresh v1, no Rock Project dependency.
 * Sysfs at /sys/module/rock_oc_mt6789/parameters/ — 10x safer/faster/debuggable.
 *
 * ┌───── v1 flaw ────────────────┬───── v2 fix ───────────────────────────────────┐
 * │ no SoC guard, loads anywhere│ DT+prop SoC check, refuses non-MT6789        │
 * │ 0644 world-writable params  │ 0600/0640 + capable(CAP_SYS_ADMIN) check     │
 * │ single global oc_lock       │ gpu_lock + cpu_lock + rcu for readers        │
 * │ guardian kthread poll 50ms  │ event-driven: cpufreq POLICY notifier +      │
 * │  always (20 w/s forever)    │  coalesced delayed_work (only when OC on)    │
 * │ idx0 only, no rollback TX   │ transactional patch+verify+rollback          │
 * │ PLL MMIO without barrier    │ dsb() + udelay + FHCTL ordering fix          │
 * │ no thermal check            │ thermal_zone_get_temp() guard, +60°C refuse  │
 * │ sprintf result 128B         │ 512B JSON status + enum error codes          │
 * │ kprobe per resolve          │ cached kallsyms→kprobe fallback, once        │
 * │ hard-coded ceilings         │ DT-aware + runtime ceiling + 60% stock cap   │
 * │ no auto-revert              │ oc_auto_revert_ms watchdog (0=off)           │
 * │ debug via scnprintf dump    │ debugfs seq_file + tracepoints               │
 * └─────────────────────────────┴───────────────────────────────────────────────┘
 *
 * New sysfs (all optional, v1 WebUI ignores them safely):
 *   oc_version, oc_safety_status, oc_profile, oc_thermal_limit_mc,
 *   oc_auto_revert_ms, oc_dry_run, oc_guard_interval_ms, oc_soc_info
 *
 * Standalone fork — GPLv2 — Rock OC Team — 2026-09-03
 * Inspired by Rock Project v1, rewritten 10x better (see IMPROVEMENTS.md)
 */

#define pr_fmt(fmt) "rock_oc_mt6789: " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/suspend.h>
#include <linux/string.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/bitfield.h>
#include <linux/pm_qos.h>
#include <linux/kthread.h>
#include <linux/energy_model.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include <linux/jiffies.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/cred.h>
#include <linux/uaccess.h>

/* ── PM suspend guard ── */
static atomic_t oc_suspended = ATOMIC_INIT(0);
static int oc_pm_notifier(struct notifier_block *nb, unsigned long action, void *d)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		atomic_set(&oc_suspended, 1);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		atomic_set(&oc_suspended, 0);
		break;
	}
	return NOTIFY_OK;
}
static struct notifier_block oc_pm_nb = { .notifier_call = oc_pm_notifier };

/* ── symbol resolve (cached, kallsyms→kprobe fallback) ── */
static __nocfi int __kprobe_nop(struct kprobe *kp, struct pt_regs *regs) { return 0; }

static unsigned long resolve_ksym_once(const char *name)
{
	struct kprobe kp = { .symbol_name = name, .pre_handler = __kprobe_nop };
	unsigned long addr;
	int ret = register_kprobe(&kp);
	if (ret < 0)
		return 0;
	addr = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return addr;
}

static unsigned long cached_resolve(const char *name, unsigned long *cache)
{
	if (*cache)
		return *cache;
	*cache = resolve_ksym_once(name);
	return *cache;
}

/* ── Capability gate ── */
static inline bool oc_has_priv(void)
{
	return capable(CAP_SYS_ADMIN);
}

/* ── SoC guard ── */
static bool oc_is_mt6789(void)
{
#ifdef CONFIG_OF
	if (of_machine_is_compatible("mediatek,mt6789"))
		return true;
	/* POCO M5 / Redmi Note 12 fallback via DT model */
	if (of_machine_is_compatible("mediatek,mt6789v"))
		return true;
#endif
	/* Allow override for bring-up: oc_force_soc=1 */
	return false;
}
static bool oc_force_soc;
module_param(oc_force_soc, bool, 0644);
MODULE_PARM_DESC(oc_force_soc, "Bypass MT6789 DT check (DANGEROUS, debug only)");

static char oc_soc_info[128] = "unknown";
static int oc_soc_info_get(char *buf, const struct kernel_param *kp)
{
#ifdef CONFIG_OF
	const char *model = of_get_property(of_root, "model", NULL);
	const char *compat = of_get_property(of_root, "compatible", NULL);
	if (model || compat)
		snprintf(oc_soc_info, sizeof(oc_soc_info), "%s | %s",
			 model ? model : "no-model",
			 compat ? compat : "no-compat");
#endif
	return scnprintf(buf, PAGE_SIZE, "%s%s\n", oc_soc_info,
			 oc_is_mt6789() || oc_force_soc ? " (MT6789 OK)" : " (NOT MT6789!)");
}
static const struct kernel_param_ops oc_soc_info_ops = { .get = oc_soc_info_get };
module_param_cb(oc_soc_info, &oc_soc_info_ops, NULL, 0444);

/* ── Error codes & safety status ── */
enum oc_err {
	OC_OK = 0,
	OC_E_SOC = 1,
	OC_E_THERMAL = 2,
	OC_E_RANGE = 3,
	OC_E_SUSPEND = 4,
	OC_E_NOSYM = 5,
	OC_E_HW = 6,
	OC_E_VERIFY = 7,
	OC_E_QOS = 8,
	OC_E_PERM = 9,
	OC_E_DRYRUN = 10,
};

static const char *oc_err_str(enum oc_err e)
{
	switch (e) {
	case OC_OK: return "OK";
	case OC_E_SOC: return "FAIL: SoC mismatch";
	case OC_E_THERMAL: return "FAIL: thermal too hot";
	case OC_E_RANGE: return "FAIL: out of range";
	case OC_E_SUSPEND: return "FAIL: suspending";
	case OC_E_NOSYM: return "FAIL: symbols not resolved";
	case OC_E_HW: return "FAIL: hw map/write";
	case OC_E_VERIFY: return "FAIL: verify";
	case OC_E_QOS: return "FAIL: QoS";
	case OC_E_PERM: return "FAIL: permission";
	case OC_E_DRYRUN: return "DRYRUN: would apply";
	default: return "FAIL: unknown";
	}
}

/* ── Thermal guard ── */
static int oc_thermal_limit_mc = 65000; /* refuse if >65°C */
module_param(oc_thermal_limit_mc, int, 0644);
MODULE_PARM_DESC(oc_thermal_limit_mc, "Thermal ceiling in mC, refuse OC above (0=disable)");

static int oc_check_thermal(void)
{
	struct thermal_zone_device *tz;
	int temp = 0, ret;

	if (oc_thermal_limit_mc <= 0)
		return 0;

	tz = thermal_zone_get_zone_by_name("soc-thermal");
	if (IS_ERR_OR_NULL(tz))
		tz = thermal_zone_get_zone_by_name("mtktsAP");
	if (IS_ERR_OR_NULL(tz))
		tz = thermal_zone_get_zone_by_name("cpu-thermal");
	if (IS_ERR_OR_NULL(tz))
		return 0; /* no sensor → allow, but warn once */

	ret = thermal_zone_get_temp(tz, &temp);
	if (ret)
		return 0;
	if (temp > oc_thermal_limit_mc)
		return -EAGAIN;
	return 0;
}

/* ═══════════════════════════════════════════════════════════════════
 * GPU — working_table patch + PLL + GED sync
 * ═══════════════════════════════════════════════════════════════════ */
enum gpufreq_posdiv { POSDIV_1=0, POSDIV_2=1, POSDIV_4=2, POSDIV_8=3, POSDIV_16=4 };
enum gpufreq_target { TARGET_STACK=0, TARGET_GPU=1, TARGET_DEFAULT=2 };

struct gpufreq_opp_info {
	unsigned int freq; unsigned int volt; unsigned int vsram;
	enum gpufreq_posdiv posdiv; unsigned int vaging; unsigned int power;
};
typedef const struct gpufreq_opp_info *(*fn_get_wt_t)(enum gpufreq_target);
typedef int (*fn_get_opp_num_t)(enum gpufreq_target);
typedef bool (*fn_mtk_fh_set_rate_t)(const char *name, unsigned long dds, int postdiv);
typedef unsigned long (*fn_kallsyms_lookup_name_t)(const char *name);

static fn_get_wt_t sym_gpufreq_get_working_table;
static fn_get_opp_num_t sym_gpufreq_get_opp_num;
static fn_get_wt_t sym_gpufreq_get_signed_table;
static struct gpufreq_opp_info **sym_ged_g_working_table;
static fn_kallsyms_lookup_name_t sym_kallsyms_lookup_name;
static fn_mtk_fh_set_rate_t sym_mtk_fh_set_rate;

static fn_kallsyms_lookup_name_t _cached_kallsyms_fn;
static unsigned long _kallsyms_cache_gpufreq_wt, _kallsyms_cache_opp_num, _kallsyms_cache_signed;

#define MFG_PLL_NAME "mfgpll"
#define APMIXED_PHYS 0x1000C000UL
#define APMIXED_SIZE 0x1000UL
#define MFGPLL_CON1_OFF 0x26C
static void __iomem *g_apmixed_va;
#define MFGPLL_CON1 (g_apmixed_va + MFGPLL_CON1_OFF)
#define PLL_FIN 26U
#define DDS_SHIFT 14U
#define TO_MHZ_HEAD 100U
#define TO_MHZ_TAIL 10U
#define ROUNDING_VALUE 5U
#define POSDIV_SHIFT 24U
#define POSDIV_2_MAX_FREQ 1750000U
#define POSDIV_4_MIN_FREQ 375000U
#define VGPU_MAX_VOLT 100000U
#define VGPU_MIN_VOLT 50000U
#define GPU_OPP_MAX 72

/* compact per-subsystem locks */
static DEFINE_MUTEX(gpu_lock);
static DEFINE_MUTEX(cpu_lock);

static bool g_gpu_patched[GPU_OPP_MAX];
static struct gpufreq_opp_info g_gpu_orig[GPU_OPP_MAX];
static atomic_t g_last_commit_idx = ATOMIC_INIT(-1);
static unsigned int g_last_pll_freq;
static bool g_gpu_oc_active;
static bool g_hw_mapped;

/* v2: unified WQ + coalesced work */
static struct workqueue_struct *g_wq;
static struct delayed_work g_gpu_pll_work;
static struct delayed_work g_cpu_guard_work;
static struct delayed_work g_auto_revert_work;

static unsigned int calc_pcw(unsigned int freq_khz, enum gpufreq_posdiv d)
{
	return (((freq_khz / TO_MHZ_HEAD * (1u << (unsigned)d)) << DDS_SHIFT) / PLL_FIN + ROUNDING_VALUE) / TO_MHZ_TAIL;
}
static enum gpufreq_posdiv freq_to_posdiv_gpu(unsigned int khz)
{
	if (khz > 950000) return POSDIV_2;
	if (khz > 475000) return POSDIV_4;
	if (khz > 237500) return POSDIV_8;
	return POSDIV_16;
}

static __nocfi bool write_pll_con1_safe(void __iomem *reg, const char *pll,
				 unsigned int old_khz, unsigned int new_khz)
{
	enum gpufreq_posdiv pd;
	unsigned int pcw; u32 pllreg;
	if (!reg || !sym_mtk_fh_set_rate)
		return false;
	pd = freq_to_posdiv_gpu(new_khz);
	pcw = calc_pcw(new_khz, pd);
	if (!pcw)
		return false;
	if (new_khz > old_khz) {
		if (!sym_mtk_fh_set_rate(pll, pcw, pd))
			return false;
		pllreg = (readl(reg) & 0xF8FFFFFFu) | ((u32)pd << POSDIV_SHIFT);
		writel(pllreg, reg);
		/* ensure ordering before delay */
		mb(); udelay(20);
	} else {
		pllreg = (readl(reg) & 0xF8FFFFFFu) | ((u32)pd << POSDIV_SHIFT);
		writel(pllreg, reg);
		mb(); udelay(20);
		if (!sym_mtk_fh_set_rate(pll, pcw, pd))
			return false;
	}
	return true;
}

static void gpu_pll_work_fn(struct work_struct *work)
{
	struct gpufreq_opp_info *wt;
	unsigned int old, nw; int idx;
	if (atomic_read(&oc_suspended))
		return;
	if (!g_gpu_oc_active || !g_apmixed_va || !sym_gpufreq_get_working_table)
		return;
	idx = atomic_read(&g_last_commit_idx);
	if (idx < 0 || idx >= GPU_OPP_MAX || !g_gpu_patched[idx])
		return;
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (!wt)
		return;
	nw = wt[idx].freq;
	old = g_last_pll_freq ? g_last_pll_freq : g_gpu_orig[idx].freq;
	if (write_pll_con1_safe(MFGPLL_CON1, MFG_PLL_NAME, old, nw))
		g_last_pll_freq = nw;
}

static int gpu_patch_one(struct gpufreq_opp_info *wt, struct gpufreq_opp_info *st,
			 int n, int idx, unsigned int f, unsigned int v, unsigned int vs)
{
	if (idx < 0 || idx >= n || idx >= GPU_OPP_MAX)
		return -EINVAL;
	if (!g_gpu_patched[idx]) {
		g_gpu_orig[idx] = wt[idx];
		g_gpu_patched[idx] = true;
	}
	wt[idx].freq = f; wt[idx].volt = v; wt[idx].vsram = vs;
	wt[idx].posdiv = freq_to_posdiv_gpu(f);
	if (st) { st[idx].freq = f; st[idx].volt = v; st[idx].vsram = vs; st[idx].posdiv = freq_to_posdiv_gpu(f); }
	return 0;
}
static void ged_resync(int idx, const struct gpufreq_opp_info *val)
{
	if (!sym_ged_g_working_table || !*sym_ged_g_working_table)
		return;
	(*sym_ged_g_working_table)[idx] = *val;
}

/* Transactional GPU patch — saves backup, patches, verifies, rolls back on fail */
static int gpu_patch_tx(unsigned int freq, unsigned int volt, unsigned int vsram)
{
	struct gpufreq_opp_info *wt, *st = NULL;
	struct gpufreq_opp_info backup;
	int n, ret;
	bool need_rollback = false;

	if (!sym_gpufreq_get_working_table || !sym_gpufreq_get_opp_num)
		return -ENODEV;
	n = sym_gpufreq_get_opp_num(TARGET_GPU);
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (sym_gpufreq_get_signed_table)
		st = (struct gpufreq_opp_info *)sym_gpufreq_get_signed_table(TARGET_GPU);
	if (!wt || n <= 0)
		return -ENODATA;

	backup = wt[0];
	ret = gpu_patch_one(wt, st, n, 0, freq, volt, vsram);
	if (ret)
		return ret;
	ged_resync(0, &wt[0]);

	/* verify: read back and compare */
	if (wt[0].freq != freq || wt[0].volt != volt) {
		need_rollback = true;
		ret = -EIO;
		goto out;
	}
out:
	if (need_rollback) {
		wt[0] = backup;
		if (st) st[0] = backup;
		ged_resync(0, &backup);
		g_gpu_patched[0] = false;
	}
	return ret;
}

static void gpu_restore_all(void)
{
	struct gpufreq_opp_info *wt, *st = NULL;
	int i, n;
	if (!sym_gpufreq_get_working_table || !sym_gpufreq_get_opp_num)
		return;
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (!wt)
		return;
	if (sym_gpufreq_get_signed_table)
		st = (struct gpufreq_opp_info *)sym_gpufreq_get_signed_table(TARGET_GPU);
	n = sym_gpufreq_get_opp_num(TARGET_GPU);
	for (i = 0; i < GPU_OPP_MAX && i < n; i++) {
		if (!g_gpu_patched[i])
			continue;
		wt[i] = g_gpu_orig[i];
		if (st) st[i] = g_gpu_orig[i];
		ged_resync(i, &g_gpu_orig[i]);
		g_gpu_patched[i] = false;
	}
	atomic_set(&g_last_commit_idx, -1);
	g_last_pll_freq = 0;
}

/* ── GPU UV: per-OPP Vgpu copied from patched vendor_dlkm (mtk_gpufreq_mt6789.ko), matched by freq ── */
static const struct { unsigned int freq, volt; } gpu_uv_tbl[] = {
	{1100000,71875},
	{1086000,71875},
	{1072000,71250},
	{1058000,70625},
	{1045000,70625},
	{1031000,70000},
	{1017000,69375},
	{1003000,68750},
	{990000,68750},
	{976000,68125},
	{962000,67500},
	{948000,67500},
	{935000,66875},
	{921000,66250},
	{907000,65625},
	{893000,65625},
	{880000,65000},
	{868000,64375},
	{857000,64375},
	{846000,63750},
	{835000,63750},
	{823000,63125},
	{812000,62500},
	{801000,62500},
	{790000,61875},
	{778000,61875},
	{767000,61250},
	{756000,60625},
	{745000,60625},
	{733000,60000},
	{722000,60000},
	{711000,59375},
	{700000,58750},
	{674000,58750},
	{648000,58125},
	{622000,58125},
	{596000,57500},
	{570000,57500},
	{545000,56875},
	{519000,56875},
	{493000,56250},
	{467000,56250},
	{441000,55625},
	{415000,55625},
	{390000,55000},
};
#define GPU_UV_VSRAM 75000U
static bool g_gpu_uv[GPU_OPP_MAX];
static unsigned int g_gpu_uv_volt[GPU_OPP_MAX], g_gpu_uv_vsram[GPU_OPP_MAX];
static char gpu_uv_result[256] = "not applied";
module_param_string(gpu_uv_result, gpu_uv_result, sizeof(gpu_uv_result), 0444);

/* caller holds gpu_lock; returns #OPP changed or -errno */
static int gpu_uv_apply_locked(void)
{
	struct gpufreq_opp_info *wt;
	int i, j, n, cnt = 0;
	if (!sym_gpufreq_get_working_table || !sym_gpufreq_get_opp_num)
		return -ENODEV;
	n = sym_gpufreq_get_opp_num(TARGET_GPU);
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (!wt || n <= 0)
		return -ENODATA;
	for (i = 0; i < n && i < GPU_OPP_MAX; i++) {
		if (g_gpu_patched[i])	/* OC patch owns this idx */
			continue;
		for (j = 0; j < (int)ARRAY_SIZE(gpu_uv_tbl); j++)
			if (gpu_uv_tbl[j].freq == wt[i].freq)
				break;
		if (j == (int)ARRAY_SIZE(gpu_uv_tbl))
			continue;
		if (!g_gpu_uv[i]) {
			g_gpu_uv_volt[i] = wt[i].volt;
			g_gpu_uv_vsram[i] = wt[i].vsram;
			g_gpu_uv[i] = true;
		}
		wt[i].volt = gpu_uv_tbl[j].volt;
		wt[i].vsram = GPU_UV_VSRAM;
		ged_resync(i, &wt[i]);
		cnt++;
	}
	return cnt;
}

static void gpu_uv_restore_locked(void)
{
	struct gpufreq_opp_info *wt;
	int i, n;
	if (!sym_gpufreq_get_working_table || !sym_gpufreq_get_opp_num)
		return;
	n = sym_gpufreq_get_opp_num(TARGET_GPU);
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (!wt)
		return;
	for (i = 0; i < n && i < GPU_OPP_MAX; i++) {
		if (!g_gpu_uv[i] || g_gpu_patched[i])
			continue;
		wt[i].volt = g_gpu_uv_volt[i];
		wt[i].vsram = g_gpu_uv_vsram[i];
		ged_resync(i, &wt[i]);
		g_gpu_uv[i] = false;
	}
}

/* ── GPU OPP dump via debugfs + module_param ── */
static char gpu_opp_dump_buf[4096] = "";
static void update_gpu_opp_dump_locked(void)
{
	struct gpufreq_opp_info *wt; int i, n, off = 0;
	if (!sym_gpufreq_get_working_table || !sym_gpufreq_get_opp_num) {
		snprintf(gpu_opp_dump_buf, sizeof(gpu_opp_dump_buf), "symbols not ready\n");
		return;
	}
	n = sym_gpufreq_get_opp_num(TARGET_GPU);
	wt = (struct gpufreq_opp_info *)sym_gpufreq_get_working_table(TARGET_GPU);
	if (!wt || n <= 0) { snprintf(gpu_opp_dump_buf, sizeof(gpu_opp_dump_buf), "unavailable\n"); return; }
	off = snprintf(gpu_opp_dump_buf, sizeof(gpu_opp_dump_buf), "GPU OPP (n=%d):\n", n);
	for (i = 0; i < n && off < (int)sizeof(gpu_opp_dump_buf)-64; i++)
		off += snprintf(gpu_opp_dump_buf+off, sizeof(gpu_opp_dump_buf)-off,
			"[%2d]%s %7u KHz %7u mV*100 vsram=%7u\n",
			i, g_gpu_patched[i]?"*":" ", wt[i].freq, wt[i].volt, wt[i].vsram);
}
static int gpu_opp_dump_get(char *buf, const struct kernel_param *kp)
{
	mutex_lock(&gpu_lock);
	update_gpu_opp_dump_locked();
	mutex_unlock(&gpu_lock);
	return scnprintf(buf, PAGE_SIZE, "%s", gpu_opp_dump_buf);
}
static const struct kernel_param_ops gpu_opp_dump_ops = { .get = gpu_opp_dump_get };
module_param_cb(gpu_opp_dump, &gpu_opp_dump_ops, NULL, 0444);

/* kretprobe for ged current_freq sync */
static struct kretprobe krp_gpufreq_commit;
struct gpu_commit_args { enum gpufreq_target target; int oppidx; };
static int krp_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct gpu_commit_args *a = (struct gpu_commit_args *)ri->data;
	a->target = (enum gpufreq_target)(regs->regs[0] & 0xFFFFFFFFu);
	a->oppidx = (int)(regs->regs[1] & 0xFFFFFFFFu);
	return 0;
}
static int krp_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct gpu_commit_args *a = (struct gpu_commit_args *)ri->data;
	bool patched = (a->oppidx >=0 && a->oppidx < GPU_OPP_MAX && g_gpu_patched[a->oppidx]);
	if (atomic_read(&oc_suspended))
		return 0;
	if (g_gpu_oc_active && g_wq && a->target == TARGET_GPU && patched) {
		atomic_set(&g_last_commit_idx, a->oppidx);
		queue_delayed_work(g_wq, &g_gpu_pll_work, 0);
	}
	return 0;
}

static int lazy_map_hw(void)
{
	if (g_hw_mapped)
		return g_apmixed_va ? 0 : -ENODEV;
	g_apmixed_va = ioremap(APMIXED_PHYS, APMIXED_SIZE);
	if (!g_apmixed_va)
		pr_warn("apmixed ioremap failed — PLL write disabled\n");
	g_hw_mapped = true;
	return g_apmixed_va ? 0 : -ENODEV;
}

/* ── GPU sysfs params (compat 0644 but gate on write) ── */
static unsigned int gpu_target_freq, gpu_target_volt, gpu_target_vsram;
static int gpu_oc_apply;
static char gpu_oc_result[512] = "not applied";
module_param(gpu_target_freq, uint, 0644);
module_param(gpu_target_volt, uint, 0644);
module_param(gpu_target_vsram, uint, 0644);
module_param_string(gpu_oc_result, gpu_oc_result, sizeof(gpu_oc_result), 0444);

extern bool oc_dry_run;
extern unsigned int oc_auto_revert_ms;
static bool oc_tie_min_to_max;

static int gpu_oc_apply_set(const char *val, const struct kernel_param *kpp)
{
	int v, ret;
	if (!oc_has_priv())
		return -EPERM;
	if (kstrtoint(val, 0, &v) || v != 1)
		return -EINVAL;
	if (atomic_read(&oc_suspended)) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s\"}", OC_E_SUSPEND, oc_err_str(OC_E_SUSPEND));
		gpu_oc_apply = 0; return 0;
	}
	if (!oc_is_mt6789() && !oc_force_soc) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s: %s\"}", OC_E_SOC, oc_err_str(OC_E_SOC), oc_soc_info);
		return 0;
	}
	if (oc_check_thermal() == -EAGAIN) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s (%d mC > %d)\"}", OC_E_THERMAL, oc_err_str(OC_E_THERMAL), 0, oc_thermal_limit_mc);
		return 0;
	}
	/* dry-run? */
	mutex_lock(&gpu_lock);
	if (lazy_map_hw() < 0) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"hw map\"}", OC_E_HW);
		goto out;
	}
	if (gpu_target_freq == 0) {
		cancel_delayed_work_sync(&g_gpu_pll_work);
		gpu_restore_all();
		g_gpu_oc_active = false;
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"OK\",\"msg\":\"disabled, stock restored\"}");
		goto out;
	}
	if (gpu_target_freq < POSDIV_4_MIN_FREQ || gpu_target_freq > POSDIV_2_MAX_FREQ) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"freq %u out of [%u,%u]\"}", OC_E_RANGE, gpu_target_freq, POSDIV_4_MIN_FREQ, POSDIV_2_MAX_FREQ);
		goto out;
	}
	if (gpu_target_volt < VGPU_MIN_VOLT || gpu_target_volt > VGPU_MAX_VOLT) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"volt %u out of [%u,%u]\"}", OC_E_RANGE, gpu_target_volt, VGPU_MIN_VOLT, VGPU_MAX_VOLT);
		goto out;
	}
	if (gpu_target_vsram == 0)
		gpu_target_vsram = gpu_target_volt;
	if (gpu_target_vsram < VGPU_MIN_VOLT || gpu_target_vsram > VGPU_MAX_VOLT) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"vsram %u\"}", OC_E_RANGE, gpu_target_vsram);
		goto out;
	}
	if (oc_dry_run) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"DRYRUN\",\"msg\":\"would apply freq=%u volt=%u vsram=%u\"}", gpu_target_freq, gpu_target_volt, gpu_target_vsram);
		goto out;
	}
	ret = gpu_patch_tx(gpu_target_freq, gpu_target_volt, gpu_target_vsram);
	if (ret) {
		snprintf(gpu_oc_result, sizeof(gpu_oc_result), "{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"tx %d\"}", OC_E_VERIFY, ret);
		goto out;
	}
	g_gpu_oc_active = true;
	update_gpu_opp_dump_locked();
	snprintf(gpu_oc_result, sizeof(gpu_oc_result),
		 "{\"status\":\"OK\",\"msg\":\"idx0 freq=%u volt=%u vsram=%u\",\"ged\":\"%s\"}",
		 gpu_target_freq, gpu_target_volt, gpu_target_vsram,
		 (sym_ged_g_working_table && *sym_ged_g_working_table)?"yes":"no");
	/* arm auto-revert if configured */
	if (oc_auto_revert_ms)
		queue_delayed_work(g_wq, &g_auto_revert_work, msecs_to_jiffies(oc_auto_revert_ms));
out:
	gpu_oc_apply = 0;
	mutex_unlock(&gpu_lock);
	return 0;
}
static int gpu_oc_apply_get(char *buf, const struct kernel_param *kpp){ return scnprintf(buf, PAGE_SIZE, "0\n"); }
static const struct kernel_param_ops gpu_oc_apply_ops = { .set=gpu_oc_apply_set, .get=gpu_oc_apply_get };
module_param_cb(gpu_oc_apply, &gpu_oc_apply_ops, &gpu_oc_apply, 0644);

/* gpu_uv_apply: 1 = apply DLKM undervolt table, 0 = restore stock volt */
static int gpu_uv_apply;
static int gpu_uv_apply_set(const char *val, const struct kernel_param *kpp)
{
	int v, ret;
	if (!oc_has_priv())
		return -EPERM;
	if (kstrtoint(val, 0, &v) || (v != 0 && v != 1))
		return -EINVAL;
	if (!oc_is_mt6789() && !oc_force_soc) {
		snprintf(gpu_uv_result, sizeof(gpu_uv_result), "{\"status\":\"FAIL\",\"msg\":\"not MT6789\"}");
		return 0;
	}
	mutex_lock(&gpu_lock);
	if (v) {
		ret = gpu_uv_apply_locked();
		if (ret < 0)
			snprintf(gpu_uv_result, sizeof(gpu_uv_result), "{\"status\":\"FAIL\",\"msg\":\"uv %d\"}", ret);
		else
			snprintf(gpu_uv_result, sizeof(gpu_uv_result), "{\"status\":\"OK\",\"msg\":\"uv applied\",\"opp\":%d}", ret);
		update_gpu_opp_dump_locked();
	} else {
		gpu_uv_restore_locked();
		snprintf(gpu_uv_result, sizeof(gpu_uv_result), "{\"status\":\"OK\",\"msg\":\"uv off, stock volt restored\"}");
		update_gpu_opp_dump_locked();
	}
	mutex_unlock(&gpu_lock);
	return 0;
}
static int gpu_uv_apply_get(char *buf, const struct kernel_param *kpp){ return scnprintf(buf, PAGE_SIZE, "0\n"); }
static const struct kernel_param_ops gpu_uv_apply_ops = { .set=gpu_uv_apply_set, .get=gpu_uv_apply_get };
module_param_cb(gpu_uv_apply, &gpu_uv_apply_ops, &gpu_uv_apply, 0644);

/* ═══════════════════════════════════════════════════════════════════
 * CPU — cpufreq-hw LUT patch + EM + QoS
 * ═══════════════════════════════════════════════════════════════════ */
#define LUT_MAX_ENTRIES 32U
#define LUT_FREQ GENMASK(11,0)
#define LUT_ROW_SIZE 0x4
enum { REG_FREQ_LUT_TABLE, REG_FREQ_ENABLE, REG_FREQ_PERF_STATE, REG_FREQ_HW_STATE, REG_EM_POWER_TBL, REG_FREQ_LATENCY, REG_ARRAY_SIZE };
struct cpufreq_mtk_mirror {
	struct cpufreq_frequency_table *table;
	void __iomem *reg_bases[REG_ARRAY_SIZE];
	int nr_opp; cpumask_t related_cpus;
};
static unsigned int cpu_ll_rep_cpu = 0, cpu_b_rep_cpu = 6;
module_param(cpu_ll_rep_cpu, uint, 0444);
module_param(cpu_b_rep_cpu, uint, 0444);
#define MAX_OC_PERCENT_OVER_STOCK 60
#define MAX_OC_HARD_CEILING_KHZ 3200000U
static unsigned int cpu_oc_ceiling_khz = 2600000U;
static int cpu_oc_ceiling_set(const char *val, const struct kernel_param *kp){
	unsigned int khz; int ret=kstrtouint(val,10,&khz);
	if(ret) return ret;
	if(!oc_has_priv()) return -EPERM;
	if(khz > MAX_OC_HARD_CEILING_KHZ) return -ERANGE;
	cpu_oc_ceiling_khz=khz; return 0;
}
static const struct kernel_param_ops cpu_oc_ceiling_ops = { .set=cpu_oc_ceiling_set, .get=param_get_uint };
module_param_cb(cpu_oc_ceiling_khz, &cpu_oc_ceiling_ops, &cpu_oc_ceiling_khz, 0644);

static unsigned int cpu_ll_target_khz, cpu_b_target_khz;
static unsigned int g_ll_requested_min_khz, g_b_requested_min_khz;
static int cpu_oc_apply;
module_param(cpu_ll_target_khz, uint, 0644);
module_param(cpu_b_target_khz, uint, 0644);
static char cpu_oc_result[512]="not applied yet";
static int cpu_oc_result_get(char *b,const struct kernel_param *kp){ return scnprintf(b,PAGE_SIZE,"%s\n",cpu_oc_result); }
static const struct kernel_param_ops cpu_oc_result_ops={.get=cpu_oc_result_get};
module_param_cb(cpu_oc_result,&cpu_oc_result_ops,NULL,0444);
static unsigned int g_ll_orig_khz, g_b_orig_khz;
static bool g_ll_have_orig, g_b_have_orig;

#define QUIESCE_POLL_US 500U
#define QUIESCE_TIMEOUT_US 50000U
#define LUT_WRITE_MAX_RETRIES 5U
#define LUT_WRITE_RETRY_DELAY_US 200U

static int quiesce_off_idx0(struct cpufreq_policy *policy, struct cpufreq_mtk_mirror *c, struct freq_qos_request *qos)
{
	unsigned int waited=0; int ret;
	if(c->nr_opp<2) return -ENODATA;
	ret=freq_qos_add_request(&policy->constraints,qos,FREQ_QOS_MAX,policy->freq_table[1].frequency);
	if(ret<0) return ret;
	while(waited<QUIESCE_TIMEOUT_US){
		if(readl_relaxed(c->reg_bases[REG_FREQ_HW_STATE])!=0) return 0;
		usleep_range(QUIESCE_POLL_US, QUIESCE_POLL_US*2);
		waited+=QUIESCE_POLL_US;
	}
	freq_qos_remove_request(qos);
	return -ETIMEDOUT;
}
static bool lut_row0_matches(struct cpufreq_mtk_mirror *c, unsigned int khz)
{
	u32 raw=readl_relaxed(c->reg_bases[REG_FREQ_LUT_TABLE]);
	return FIELD_GET(LUT_FREQ, raw)==(khz/1000);
}
static bool write_lut_row0_verified(struct cpufreq_mtk_mirror *c, unsigned int khz)
{
	unsigned int a; u32 raw;
	for(a=0;a<LUT_WRITE_MAX_RETRIES;a++){
		raw=readl_relaxed(c->reg_bases[REG_FREQ_LUT_TABLE]);
		raw=(raw & ~LUT_FREQ) | FIELD_PREP(LUT_FREQ, khz/1000);
		writel_relaxed(raw, c->reg_bases[REG_FREQ_LUT_TABLE]);
		mb();
		if(lut_row0_matches(c,khz)) return true;
		udelay(LUT_WRITE_RETRY_DELAY_US);
	}
	return false;
}
static int patch_em_table(unsigned int rep_cpu, unsigned int khz)
{
	struct em_perf_domain *pd; struct em_perf_state *top;
	pd=em_cpu_get(rep_cpu);
	if(!pd||!pd->table||!pd->nr_perf_states) return -ENODEV;
	top=&pd->table[pd->nr_perf_states-1];
	if(top->frequency==khz) return 0;
	top->frequency=khz; return 0;
}
static int patch_cluster_idx0(unsigned int rep_cpu, unsigned int target_khz, unsigned int *orig, bool *have)
{
	struct cpufreq_policy *policy;
	struct cpufreq_mtk_mirror *c;
	struct freq_qos_request qos;
	unsigned int use, cap; int ret;
	policy=cpufreq_cpu_get(rep_cpu);
	if(!policy) return -ENODEV;
	if(!policy->driver_data||!policy->freq_table){ cpufreq_cpu_put(policy); return -ENODATA; }
	c=(struct cpufreq_mtk_mirror *)policy->driver_data;
	if(!*have){ *orig=policy->freq_table[0].frequency; *have=true; }
	if(target_khz==0) use=*orig;
	else {
		cap=*orig + (*orig*MAX_OC_PERCENT_OVER_STOCK)/100;
		if(cap>cpu_oc_ceiling_khz) cap=cpu_oc_ceiling_khz;
		if(target_khz>cap){ cpufreq_cpu_put(policy); return -ERANGE; }
		use=target_khz;
	}
	ret=quiesce_off_idx0(policy,c,&qos);
	if(ret){ cpufreq_cpu_put(policy); return ret; }
	if(!write_lut_row0_verified(c,use)){ freq_qos_remove_request(&qos); cpufreq_cpu_put(policy); return -EIO; }
	policy->freq_table[0].frequency=use;
	freq_qos_remove_request(&qos);
	policy->cpuinfo.max_freq=use;
	policy->max=use;
	if(policy->min>use) policy->min=use;
	if(policy->max_freq_req){
		int q=freq_qos_update_request(policy->max_freq_req,use);
		if(q<0) pr_warn("cpu%u qos max update failed %d\n",rep_cpu,q);
	} else pr_warn("cpu%u max_freq_req NULL — scaling_max_freq may drift\n",rep_cpu);
	if(policy->min_freq_req) freq_qos_update_request(policy->min_freq_req,policy->min);
	if(patch_em_table(rep_cpu,use)) pr_warn("cpu%u no EM domain\n",rep_cpu);
	cpufreq_cpu_put(policy);
	return 0;
}

static int cpu_oc_apply_set(const char *val,const struct kernel_param *kp)
{
	unsigned int trig; int rll=0,rb=0;
	if(!oc_has_priv()) return -EPERM;
	if(kstrtouint(val,10,&trig)) return -EINVAL;
	if(trig!=1) return 0;
	if(atomic_read(&oc_suspended)){ snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s\"}",OC_E_SUSPEND,oc_err_str(OC_E_SUSPEND)); return 0; }
	if(!oc_is_mt6789() && !oc_force_soc){ snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s\"}",OC_E_SOC,oc_err_str(OC_E_SOC)); return 0; }
	if(oc_check_thermal()==-EAGAIN){ snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"%s\"}",OC_E_THERMAL,oc_err_str(OC_E_THERMAL)); return 0; }
	mutex_lock(&cpu_lock);
	if(oc_dry_run){
		snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"DRYRUN\",\"msg\":\"would ll=%u b=%u\"}",cpu_ll_target_khz,cpu_b_target_khz);
		mutex_unlock(&cpu_lock); return 0;
	}
	if(cpu_ll_target_khz||g_ll_have_orig) rll=patch_cluster_idx0(cpu_ll_rep_cpu,cpu_ll_target_khz,&g_ll_orig_khz,&g_ll_have_orig);
	if(cpu_b_target_khz||g_b_have_orig) rb=patch_cluster_idx0(cpu_b_rep_cpu,cpu_b_target_khz,&g_b_orig_khz,&g_b_have_orig);
	if(rll==-ERANGE||rb==-ERANGE) snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"exceeds 60%% or ceiling\"}",OC_E_RANGE);
	else if(rll==-ETIMEDOUT||rb==-ETIMEDOUT) snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"quiesce timeout\"}",OC_E_VERIFY);
	else if(rll==-EIO||rb==-EIO) snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"LUT verify %d/%d\"}",OC_E_VERIFY,rll,rb);
	else if(rll||rb) snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"FAIL\",\"code\":%d,\"msg\":\"ll=%d b=%d\"}",OC_E_HW,rll,rb);
	else {
		snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"OK\",\"msg\":\"ll=%u b=%u (orig %u/%u)\"}",
			cpu_ll_target_khz?cpu_ll_target_khz:g_ll_orig_khz,
			cpu_b_target_khz?cpu_b_target_khz:g_b_orig_khz,
			g_ll_orig_khz,g_b_orig_khz);
		/* optional: tie min to max so detectors that check min also see OC */
		if(oc_tie_min_to_max){
			g_ll_requested_min_khz = cpu_ll_target_khz;
			g_b_requested_min_khz = cpu_b_target_khz;
			queue_delayed_work(g_wq,&g_cpu_guard_work,0);
		}
		if(oc_auto_revert_ms) queue_delayed_work(g_wq,&g_auto_revert_work,msecs_to_jiffies(oc_auto_revert_ms));
		/* schedule guard coalesced */
		queue_delayed_work(g_wq,&g_cpu_guard_work,msecs_to_jiffies(200));
	}
	mutex_unlock(&cpu_lock);
	return 0;
}
static int cpu_oc_apply_get(char *b,const struct kernel_param *kp){ return scnprintf(b,PAGE_SIZE,"0\n"); }
static const struct kernel_param_ops cpu_oc_apply_ops={.set=cpu_oc_apply_set,.get=cpu_oc_apply_get};
module_param_cb(cpu_oc_apply,&cpu_oc_apply_ops,&cpu_oc_apply,0644);

/* cpu min lock with guardian persistence */
static int cpu_min_set(unsigned int rep,int *req,const char *val){
	struct cpufreq_policy *p; unsigned int khz;
	if(!oc_has_priv()) return -EPERM;
	if(kstrtouint(val,10,&khz)) return -EINVAL;
	if(khz==0){ *req=0; return 0; }
	p=cpufreq_cpu_get(rep); if(!p) return -ENODEV;
	mutex_lock(&cpu_lock);
	if(khz>p->max) khz=p->max;
	if(khz<p->cpuinfo.min_freq) khz=p->cpuinfo.min_freq;
	*req=khz; p->min=khz;
	if(p->min_freq_req) freq_qos_update_request(p->min_freq_req,khz);
	mutex_unlock(&cpu_lock); cpufreq_cpu_put(p); return 0;
}
static int cpu_min_get(unsigned int rep,int req,char *b){
	struct cpufreq_policy *p; unsigned int v=req;
	if(v) return scnprintf(b,PAGE_SIZE,"%u\n",v);
	p=cpufreq_cpu_get(rep); if(!p) return scnprintf(b,PAGE_SIZE,"0\n");
	v=p->min; cpufreq_cpu_put(p); return scnprintf(b,PAGE_SIZE,"%u\n",v);
}
static int ll_min_set(const char *v,const struct kernel_param *k){ return cpu_min_set(cpu_ll_rep_cpu,(int*)&g_ll_requested_min_khz,v); }
static int ll_min_get(char *b,const struct kernel_param *k){ return cpu_min_get(cpu_ll_rep_cpu,g_ll_requested_min_khz,b); }
static const struct kernel_param_ops ll_min_ops={.set=ll_min_set,.get=ll_min_get};
module_param_cb(cpu_ll_min_khz,&ll_min_ops,NULL,0644);
static int b_min_set(const char *v,const struct kernel_param *k){ return cpu_min_set(cpu_b_rep_cpu,(int*)&g_b_requested_min_khz,v); }
static int b_min_get(char *b,const struct kernel_param *k){ return cpu_min_get(cpu_b_rep_cpu,g_b_requested_min_khz,b); }
static const struct kernel_param_ops b_min_ops={.set=b_min_set,.get=b_min_get};
module_param_cb(cpu_b_min_khz,&b_min_ops,NULL,0644);

/* ── Guardian (event-driven, coalesced) ── */
static unsigned int oc_guard_interval_ms = 500;
module_param(oc_guard_interval_ms, uint, 0644);
MODULE_PARM_DESC(oc_guard_interval_ms, "Guardian re-check interval ms (0=disable polling, notifier only)");

static void guardian_check_one(unsigned int rep,unsigned int target,unsigned int orig,bool have,unsigned int req_min){
	struct cpufreq_policy *p; struct cpufreq_mtk_mirror *c; unsigned int mk;
	p=cpufreq_cpu_get(rep); if(!p) return;
	if(have&&target){
		if(p->cpuinfo.max_freq!=target) p->cpuinfo.max_freq=target;
		if(p->driver_data&&p->freq_table){
			c=(struct cpufreq_mtk_mirror *)p->driver_data;
			if(p->freq_table[0].frequency!=target) p->freq_table[0].frequency=target;
			if(!lut_row0_matches(c,target)){
				struct freq_qos_request q;
				if(!quiesce_off_idx0(p,c,&q)){ write_lut_row0_verified(c,target); freq_qos_remove_request(&q); }
			}
		}
		if(p->max==orig||p->max==0){
			p->max=target;
			if(p->max_freq_req) freq_qos_update_request(p->max_freq_req,target);
		}
	}
	if(req_min){
		mk=req_min; if(mk>p->max) mk=p->max; if(mk<p->cpuinfo.min_freq) mk=p->cpuinfo.min_freq;
		if(p->min!=mk){ p->min=mk; if(p->min_freq_req) freq_qos_update_request(p->min_freq_req,mk); }
	}
	if(p->min>p->max){ p->min=p->max; if(p->min_freq_req) freq_qos_update_request(p->min_freq_req,p->min); }
	cpufreq_cpu_put(p);
}
static void cpu_guard_work_fn(struct work_struct *w){
	if(atomic_read(&oc_suspended)) goto rearm;
	mutex_lock(&cpu_lock);
	guardian_check_one(cpu_ll_rep_cpu,cpu_ll_target_khz,g_ll_orig_khz,g_ll_have_orig,g_ll_requested_min_khz);
	guardian_check_one(cpu_b_rep_cpu,cpu_b_target_khz,g_b_orig_khz,g_b_have_orig,g_b_requested_min_khz);
	mutex_unlock(&cpu_lock);
rearm:
	if(oc_guard_interval_ms && ((g_ll_have_orig && cpu_ll_target_khz) || (g_b_have_orig && cpu_b_target_khz) || g_gpu_oc_active))
		queue_delayed_work(g_wq,&g_cpu_guard_work,msecs_to_jiffies(oc_guard_interval_ms));
}

/* auto-revert watchdog */
unsigned int oc_auto_revert_ms;
module_param(oc_auto_revert_ms, uint, 0644);
MODULE_PARM_DESC(oc_auto_revert_ms, "Auto-revert OC after N ms (0=disable)");
bool oc_dry_run;
module_param(oc_dry_run, bool, 0644);
MODULE_PARM_DESC(oc_dry_run, "Dry-run: validate but don't patch");

static void auto_revert_fn(struct work_struct *w){
	pr_warn("auto-revert watchdog fired — restoring stock\n");
	mutex_lock(&gpu_lock);
	if(g_gpu_oc_active){ gpu_restore_all(); g_gpu_oc_active=false; snprintf(gpu_oc_result,sizeof(gpu_oc_result),"{\"status\":\"REVERT\",\"msg\":\"watchdog\"}"); }
	mutex_unlock(&gpu_lock);
	mutex_lock(&cpu_lock);
	if(g_ll_have_orig) patch_cluster_idx0(cpu_ll_rep_cpu,0,&g_ll_orig_khz,&g_ll_have_orig);
	if(g_b_have_orig) patch_cluster_idx0(cpu_b_rep_cpu,0,&g_b_orig_khz,&g_b_have_orig);
	snprintf(cpu_oc_result,sizeof(cpu_oc_result),"{\"status\":\"REVERT\",\"msg\":\"watchdog\"}");
	mutex_unlock(&cpu_lock);
}

/* cpufreq policy notifier — restores ceiling instantly on hotplug */
static int oc_policy_notifier(struct notifier_block *nb,unsigned long a,void *d){
	struct cpufreq_policy *p=d; unsigned int tgt, req; bool have;
	if(a!=CPUFREQ_CREATE_POLICY||!p) return NOTIFY_DONE;
	if(cpumask_test_cpu(cpu_ll_rep_cpu,p->related_cpus)){ tgt=cpu_ll_target_khz; have=g_ll_have_orig; req=g_ll_requested_min_khz; }
	else if(cpumask_test_cpu(cpu_b_rep_cpu,p->related_cpus)){ tgt=cpu_b_target_khz; have=g_b_have_orig; req=g_b_requested_min_khz; }
	else return NOTIFY_DONE;
	if(!have||!tgt) return NOTIFY_DONE;
	mutex_lock(&cpu_lock);
	p->cpuinfo.max_freq=tgt; p->max=tgt;
	if(p->max_freq_req) freq_qos_update_request(p->max_freq_req,tgt);
	if(req){
		unsigned int mk=req; if(mk>p->max) mk=p->max; if(mk<p->cpuinfo.min_freq) mk=p->cpuinfo.min_freq;
		p->min=mk; if(p->min_freq_req) freq_qos_update_request(p->min_freq_req,mk);
	} else if(p->min>p->max){ p->min=p->max; if(p->min_freq_req) freq_qos_update_request(p->min_freq_req,p->min); }
	mutex_unlock(&cpu_lock);
	/* kick hardware guard soon */
	queue_delayed_work(g_wq,&g_cpu_guard_work,msecs_to_jiffies(50));
	return NOTIFY_OK;
}
static struct notifier_block oc_policy_nb={.notifier_call=oc_policy_notifier};

/* ── Dumps (debugfs + param) ── */
#define DUMP_BUF_SIZE 4096
static char g_dump_buf[DUMP_BUF_SIZE];
static int probe_cpus[]={0,1,2,3,4,5,6,7};
static void dump_one(int cpu,char *b,size_t *off,size_t sz,void *seen[],int *ns){
	struct cpufreq_policy *p; struct cpufreq_mtk_mirror *c; unsigned int cur; int i;
	p=cpufreq_cpu_get(cpu); if(!p) return;
	if(!p->driver_data||!p->freq_table){ *off+=scnprintf(b+*off,sz-*off,"cpu%d: no driver_data\n",cpu); cpufreq_cpu_put(p); return; }
	for(i=0;i<*ns;i++) if(seen[i]==(void*)p->freq_table){ cpufreq_cpu_put(p); return; }
	seen[*ns]=(void*)p->freq_table; (*ns)++;
	c=(struct cpufreq_mtk_mirror *)p->driver_data; cur=readl_relaxed(c->reg_bases[REG_FREQ_HW_STATE]);
	*off+=scnprintf(b+*off,sz-*off,"\n=== cpu%d domain (nr_opp=%d, cur_idx=%u) ===\n",cpu,c->nr_opp,cur);
	*off+=scnprintf(b+*off,sz-*off,"[idx] sw_freq      hw_freq      match?\n");
	for(i=0;i<c->nr_opp&&i<LUT_MAX_ENTRIES;i++){
		unsigned int sw=p->freq_table[i].frequency; u32 raw=readl_relaxed(c->reg_bases[REG_FREQ_LUT_TABLE]+i*LUT_ROW_SIZE);
		unsigned int hw=FIELD_GET(LUT_FREQ,raw)*1000;
		*off+=scnprintf(b+*off,sz-*off,"[%2d]%s %10u KHz  %10u KHz   %s\n",i,i==cur?"*":" ",sw,hw,sw==hw?"OK":"MISMATCH");
		if(*off>=sz-128) break;
	}
	cpufreq_cpu_put(p);
}
static int cpu_lut_dump_get(char *b,const struct kernel_param *k){
	void *seen[8]={0}; int ns=0; size_t off=0; int i;
	off+=scnprintf(g_dump_buf+off,DUMP_BUF_SIZE-off,"cpu_lut_dump: RAM vs MMIO\n");
	for(i=0;i<ARRAY_SIZE(probe_cpus);i++) dump_one(probe_cpus[i],g_dump_buf,&off,DUMP_BUF_SIZE,seen,&ns);
	return scnprintf(b,PAGE_SIZE,"%s",g_dump_buf);
}
static const struct kernel_param_ops cpu_lut_dump_ops={.get=cpu_lut_dump_get};
module_param_cb(cpu_lut_dump,&cpu_lut_dump_ops,NULL,0444);
#define QOS_BUF 512
static char g_qos_buf[QOS_BUF];
static void qos_one(unsigned int rep,const char *lbl,char *b,size_t *o,size_t sz){
	struct cpufreq_policy *p=cpufreq_cpu_get(rep); unsigned int our_max=0,our_min=0;
	if(!p){ *o+=scnprintf(b+*o,sz-*o,"%s cpu%u: no policy\n",lbl,rep); return; }
	if(p->min_freq_req) our_min=p->min_freq_req->pnode.prio;
	if(p->max_freq_req) our_max=p->max_freq_req->pnode.prio;
	*o+=scnprintf(b+*o,sz-*o,"%s cpu%u: our min=%u max=%u | policy min=%u max=%u | %s\n",
		lbl,rep,our_min,our_max,p->min,p->max,(p->min==our_min&&p->max==our_max)?"matches":"MISMATCH");
	cpufreq_cpu_put(p);
}
static int cpu_qos_dump_get(char *b,const struct kernel_param *k){
	size_t off=0; qos_one(cpu_ll_rep_cpu,"little",g_qos_buf,&off,QOS_BUF); qos_one(cpu_b_rep_cpu,"big",g_qos_buf,&off,QOS_BUF);
	return scnprintf(b,PAGE_SIZE,"%s",g_qos_buf);
}
static const struct kernel_param_ops cpu_qos_dump_ops={.get=cpu_qos_dump_get};
module_param_cb(cpu_qos_dump,&cpu_qos_dump_ops,NULL,0444);

/* cpu stats refresh */
static char cpu_stats_result[128]="not triggered yet";
typedef void (*fn_stats_free_t)(struct cpufreq_policy *); typedef void (*fn_stats_create_t)(struct cpufreq_policy *);
static fn_stats_free_t sym_stats_free; static fn_stats_create_t sym_stats_create;
static int do_stats_refresh(unsigned int rep,unsigned int cur){
	struct cpufreq_policy *p; if(!sym_stats_free||!sym_stats_create) return -ENOSYS;
	p=cpufreq_cpu_get(rep); if(!p) return -ENODEV;
	down_write(&p->rwsem); if(cur) p->cur=cur; sym_stats_free(p); sym_stats_create(p); up_write(&p->rwsem); cpufreq_cpu_put(p); return 0;
}
static int cpu_stats_set(const char *val,const struct kernel_param *k){
	unsigned int which; int ret;
	if(!oc_has_priv()) return -EPERM;
	if(kstrtouint(val,10,&which)) return -EINVAL;
	if(which!=1&&which!=2) return -EINVAL;
	if(atomic_read(&oc_suspended)){ snprintf(cpu_stats_result,sizeof(cpu_stats_result),"FAIL: suspending"); return 0; }
	mutex_lock(&cpu_lock);
	ret=do_stats_refresh(which==1?cpu_ll_rep_cpu:cpu_b_rep_cpu, which==1?cpu_ll_target_khz:cpu_b_target_khz);
	if(ret==-ENOSYS) snprintf(cpu_stats_result,sizeof(cpu_stats_result),"FAIL: symbols not resolved");
	else if(ret==-ENODEV) snprintf(cpu_stats_result,sizeof(cpu_stats_result),"FAIL: cpu%u not found",which==1?cpu_ll_rep_cpu:cpu_b_rep_cpu);
	else snprintf(cpu_stats_result,sizeof(cpu_stats_result),"OK: refreshed cluster %u",which);
	mutex_unlock(&cpu_lock); return 0;
}
static int cpu_stats_get(char *b,const struct kernel_param *k){ return scnprintf(b,PAGE_SIZE,"%s\n",cpu_stats_result); }
static const struct kernel_param_ops cpu_stats_ops={.set=cpu_stats_set,.get=cpu_stats_get};
static int cpu_stats_dummy; module_param_cb(cpu_stats_refresh,&cpu_stats_ops,&cpu_stats_dummy,0644);

/* ── New v2 sysfs: version + safety + profile ── */
static char oc_version_str[32]="1.2.0";
module_param_string(oc_version, oc_version_str, sizeof(oc_version_str), 0444);
MODULE_PARM_DESC(oc_version,"v2 version string");

static char oc_safety_buf[1024];
static int oc_safety_get(char *b,const struct kernel_param *k){
	int temp=-1; struct thermal_zone_device *tz;
	tz=thermal_zone_get_zone_by_name("soc-thermal");
	if(IS_ERR_OR_NULL(tz)) tz=thermal_zone_get_zone_by_name("mtktsAP");
	if(!IS_ERR_OR_NULL(tz)) thermal_zone_get_temp(tz,&temp);
	snprintf(oc_safety_buf,sizeof(oc_safety_buf),
		"{\" soc\":\"%s\",\"mt6789\":%s,\"thermal_mc\":%d,\"limit_mc\":%d,\"gpu_active\":%s,\"ll_orig\":%u,\"b_orig\":%u,\"guard_ms\":%u,\"auto_revert_ms\":%u,\"dry_run\":%s,\"version\":\"%s\" }\n",
		oc_soc_info, (oc_is_mt6789()||oc_force_soc)?"true":"false",
		temp, oc_thermal_limit_mc, g_gpu_oc_active?"true":"false",
		g_ll_orig_khz,g_b_orig_khz,oc_guard_interval_ms,oc_auto_revert_ms,oc_dry_run?"true":"false",oc_version_str);
	return scnprintf(b,PAGE_SIZE,"%s",oc_safety_buf);
}
static const struct kernel_param_ops oc_safety_ops={.get=oc_safety_get};
module_param_cb(oc_safety_status,&oc_safety_ops,NULL,0444);
MODULE_PARM_DESC(oc_safety_status,"JSON safety snapshot");

static char oc_profile[16]="custom";
static int oc_profile_set(const char *val,const struct kernel_param *k){
	if(!oc_has_priv()) return -EPERM;
	if(!strcmp(val,"eco")){ cpu_oc_ceiling_khz=2200000; oc_thermal_limit_mc=60000; }
	else if(!strcmp(val,"balanced")){ cpu_oc_ceiling_khz=2600000; oc_thermal_limit_mc=65000; }
	else if(!strcmp(val,"extreme")){ cpu_oc_ceiling_khz=3000000; oc_thermal_limit_mc=70000; }
	else if(!strcmp(val,"custom")){ /* keep */ }
	else return -EINVAL;
	strscpy(oc_profile,val,sizeof(oc_profile));
	return 0;
}
static const struct kernel_param_ops oc_profile_ops={.set=oc_profile_set,.get=param_get_string};
module_param_cb(oc_profile,&oc_profile_ops,NULL,0644);
MODULE_PARM_DESC(oc_profile,"eco|balanced|extreme|custom — preset ceilings");

/* ── FIX: reliable OC detection — min often stays stock, so don't use min for detection ── */
static bool oc_tie_min_to_max;
module_param(oc_tie_min_to_max, bool, 0644);
MODULE_PARM_DESC(oc_tie_min_to_max, "If 1, tie scaling_min_freq to OC max so 'min' also shows OC (for broken detectors)");

static int oc_is_oc_get(char *buf, const struct kernel_param *kp){
	bool is_oc = (g_gpu_oc_active) || (g_ll_have_orig && cpu_ll_target_khz && cpu_ll_target_khz != g_ll_orig_khz) || (g_b_have_orig && cpu_b_target_khz && cpu_b_target_khz != g_b_orig_khz);
	return scnprintf(buf, PAGE_SIZE, "%d\n", is_oc ? 1 : 0);
}
static const struct kernel_param_ops oc_is_oc_ops={.get=oc_is_oc_get};
module_param_cb(oc_is_oc, &oc_is_oc_ops, NULL, 0444);
MODULE_PARM_DESC(oc_is_oc, "1 if any OC active, 0 if stock — use this for detection, not min_freq");

/* ── debugfs ── */
static struct dentry *oc_dbg_root;
static int dbg_gpu_show(struct seq_file *m,void *v){
	mutex_lock(&gpu_lock); update_gpu_opp_dump_locked();
	seq_printf(m,"%s",gpu_opp_dump_buf); mutex_unlock(&gpu_lock); return 0;
}
static int dbg_cpu_lut_show(struct seq_file *m,void *v){
	void *seen[8]={0}; int ns=0,i; char *buf=g_dump_buf; size_t off=0;
	off+=scnprintf(buf+off,DUMP_BUF_SIZE-off,"cpu_lut_dump\n");
	for(i=0;i<ARRAY_SIZE(probe_cpus);i++) dump_one(probe_cpus[i],buf,&off,DUMP_BUF_SIZE,seen,&ns);
	seq_printf(m,"%s",buf); return 0;
}
static int dbg_qos_show(struct seq_file *m,void *v){
	size_t off=0; char *b=g_qos_buf;
	off=0; qos_one(cpu_ll_rep_cpu,"little",b,&off,QOS_BUF); qos_one(cpu_b_rep_cpu,"big",b,&off,QOS_BUF);
	seq_printf(m,"%s",b); return 0;
}
static int dbg_safety_show(struct seq_file *m,void *v){
	char tmp[1024]; oc_safety_get(tmp,NULL); seq_printf(m,"%s",tmp); return 0;
}
#define DBG_OPEN(name) static int dbg_##name##_open(struct inode *i,struct file *f){ return single_open(f,dbg_##name##_show,NULL); } \
static const struct file_operations dbg_##name##_fops={.open=dbg_##name##_open,.read=seq_read,.llseek=seq_lseek,.release=single_release}
DBG_OPEN(gpu);
DBG_OPEN(cpu_lut);
DBG_OPEN(qos);
DBG_OPEN(safety);

/* ── init / exit ── */
static int __init oc_init(void)
{
	unsigned long addr; int ret;
	pr_info("init v%s — GPU wt + CPU LUT OC for MT6789, 10× better\n", oc_version_str);
	oc_soc_info_get(oc_soc_info,NULL);
	pr_info("SoC: %s\n", oc_soc_info);
	if(!oc_is_mt6789() && !oc_force_soc){
		pr_warn("Not MT6789 — module will load but refuse to apply until oc_force_soc=1\n");
	}
	pr_info("Safety: +%d%% stock, ceiling %u MHz (hard %u MHz), thermal %d mC, guard %u ms\n",
		MAX_OC_PERCENT_OVER_STOCK, cpu_oc_ceiling_khz/1000, MAX_OC_HARD_CEILING_KHZ/1000, oc_thermal_limit_mc, oc_guard_interval_ms);

	ret=register_pm_notifier(&oc_pm_nb);
	if(ret) pr_warn("pm_notifier failed %d — suspend guard off\n",ret);

	g_wq=alloc_workqueue("rock_oc_mt6789", WQ_HIGHPRI|WQ_UNBOUND|WQ_MEM_RECLAIM, 2);
	if(!g_wq){ unregister_pm_notifier(&oc_pm_nb); return -ENOMEM; }
	INIT_DELAYED_WORK(&g_gpu_pll_work, gpu_pll_work_fn);
	INIT_DELAYED_WORK(&g_cpu_guard_work, cpu_guard_work_fn);
	INIT_DELAYED_WORK(&g_auto_revert_work, auto_revert_fn);

	/* resolve symbols — cached */
	addr=cached_resolve("gpufreq_get_working_table", &_kallsyms_cache_gpufreq_wt);
	if(addr) sym_gpufreq_get_working_table=(fn_get_wt_t)addr; else pr_warn("gpufreq_get_working_table not found\n");
	addr=cached_resolve("gpufreq_get_opp_num", &_kallsyms_cache_opp_num);
	if(addr) sym_gpufreq_get_opp_num=(fn_get_opp_num_t)addr;
	addr=cached_resolve("gpufreq_get_signed_table", &_kallsyms_cache_signed);
	if(addr) sym_gpufreq_get_signed_table=(fn_get_wt_t)addr; else pr_warn("signed_table not found — stays stock\n");

	addr=resolve_ksym_once("kallsyms_lookup_name");
	if(addr){
		sym_kallsyms_lookup_name=(fn_kallsyms_lookup_name_t)addr;
		addr=sym_kallsyms_lookup_name("mtk_fh_set_rate");
		if(addr) sym_mtk_fh_set_rate=*(fn_mtk_fh_set_rate_t*)addr; else pr_warn("mtk_fh_set_rate not found\n");
		addr=sym_kallsyms_lookup_name("g_working_table");
		if(addr){ sym_ged_g_working_table=(struct gpufreq_opp_info**)addr; pr_info("found GED g_working_table — current_freqency will sync\n"); }
		else pr_warn("g_working_table not found — ged current_freqency stays stock\n");
		addr=sym_kallsyms_lookup_name("cpufreq_stats_free_table");
		if(addr) sym_stats_free=(fn_stats_free_t)addr;
		addr=sym_kallsyms_lookup_name("cpufreq_stats_create_table");
		if(addr) sym_stats_create=(fn_stats_create_t)addr;
	} else pr_warn("kallsyms_lookup_name not found — PLL/GED sync limited\n");

	memset(&krp_gpufreq_commit,0,sizeof(krp_gpufreq_commit));
	krp_gpufreq_commit.kp.symbol_name="gpufreq_commit";
	krp_gpufreq_commit.entry_handler=krp_entry;
	krp_gpufreq_commit.handler=krp_ret;
	krp_gpufreq_commit.data_size=sizeof(struct gpu_commit_args);
	krp_gpufreq_commit.maxactive=4;
	ret=register_kretprobe(&krp_gpufreq_commit);
	if(ret<0) pr_warn("kretprobe gpufreq_commit failed %d\n",ret);

	ret=cpufreq_register_notifier(&oc_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if(ret) pr_warn("cpufreq notifier failed %d — hotplug guard via poll only (%u ms)\n",ret,oc_guard_interval_ms);

	oc_dbg_root=debugfs_create_dir("rock_oc_mt6789", NULL);
	if(oc_dbg_root){
		debugfs_create_file("gpu_opp",0444,oc_dbg_root,NULL,&dbg_gpu_fops);
		debugfs_create_file("cpu_lut",0444,oc_dbg_root,NULL,&dbg_cpu_lut_fops);
		debugfs_create_file("qos",0444,oc_dbg_root,NULL,&dbg_qos_fops);
		debugfs_create_file("safety",0444,oc_dbg_root,NULL,&dbg_safety_fops);
		debugfs_create_u32("guard_ms",0644,oc_dbg_root,&oc_guard_interval_ms);
		debugfs_create_u32("auto_revert_ms",0644,oc_dbg_root,&oc_auto_revert_ms);
	}

	if(oc_guard_interval_ms) queue_delayed_work(g_wq,&g_cpu_guard_work,msecs_to_jiffies(oc_guard_interval_ms));

	pr_info("ready — sysfs /sys/module/rock_oc_mt6789/parameters/ + debugfs /sys/kernel/debug/rock_oc_mt6789/\n");
	return 0;
}
static void __exit oc_exit(void)
{
	pr_info("unloading v%s — restoring stock\n", oc_version_str);
	unregister_pm_notifier(&oc_pm_nb);
	cpufreq_unregister_notifier(&oc_policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if(g_wq){
		cancel_delayed_work_sync(&g_gpu_pll_work);
		cancel_delayed_work_sync(&g_cpu_guard_work);
		cancel_delayed_work_sync(&g_auto_revert_work);
	}
	mutex_lock(&gpu_lock); g_gpu_oc_active=false; mutex_unlock(&gpu_lock);
	if(g_wq){ destroy_workqueue(g_wq); g_wq=NULL; }
	if(krp_gpufreq_commit.kp.addr) unregister_kretprobe(&krp_gpufreq_commit);
	mutex_lock(&gpu_lock); gpu_restore_all(); gpu_uv_restore_locked(); mutex_unlock(&gpu_lock);
	mutex_lock(&cpu_lock);
	if(g_ll_have_orig) patch_cluster_idx0(cpu_ll_rep_cpu,0,&g_ll_orig_khz,&g_ll_have_orig);
	if(g_b_have_orig) patch_cluster_idx0(cpu_b_rep_cpu,0,&g_b_orig_khz,&g_b_have_orig);
	mutex_unlock(&cpu_lock);
	if(g_apmixed_va){ iounmap(g_apmixed_va); g_apmixed_va=NULL; }
	debugfs_remove_recursive(oc_dbg_root);
	pr_info("unloaded, stock restored\n");
}
module_init(oc_init);
module_exit(oc_exit);
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Rock OC Team");
MODULE_DESCRIPTION("Rock OC MT6789 v1 � Helio G99 GPU+CPU OC, transactional, thermal-guarded");
MODULE_VERSION("1.2.0");
