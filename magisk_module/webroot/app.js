(() => {
  'use strict';

  const PARAMS_V2 = '/sys/module/rock_oc_mt6789/parameters';
  const PARAMS_LEGACY = '/sys/module/overclock_mt6789/parameters';
  let PARAMS = PARAMS_V2;
  let cbSeq = 0;

  function findBridge() {
    if (window.ksu && typeof window.ksu.exec === 'function') return window.ksu.exec.bind(window.ksu);
    if (typeof window.exec === 'function') return window.exec;
    return null;
  }

  function normalize(raw) {
    if (raw === undefined || raw === null) return null;
    let obj = raw;
    if (typeof raw === 'string') {
      try { obj = JSON.parse(raw); } catch (e) { return { errno: -1, stdout: '', stderr: raw }; }
    }
    if (typeof obj !== 'object') return null;
    const errno = 'errno' in obj ? obj.errno : ('code' in obj ? obj.code : undefined);
    return {
      errno: errno === undefined ? -1 : Number(errno),
      stdout: obj.stdout ?? '',
      stderr: obj.stderr ?? '',
    };
  }

  function interpretCallbackArgs(args) {
    if (args.length === 0) return { errno: -1, stdout: '', stderr: 'empty callback' };
    if (args.length === 1) return normalize(args[0]) || { errno: -1, stdout: '', stderr: 'empty callback payload' };
    const errno = Number(args[0]);
    return {
      errno: Number.isFinite(errno) ? errno : -1,
      stdout: args[1] != null ? String(args[1]) : '',
      stderr: args[2] != null ? String(args[2]) : '',
    };
  }

  function ksuExec(cmd) {
    return new Promise((resolve) => {
      const bridgeCall = findBridge();
      if (!bridgeCall) {
        resolve({ errno: -1, stdout: '', stderr: 'no exec bridge found on window' });
        return;
      }
      const cb = `__ksu_cb_${cbSeq++}`;
      let settled = false;
      window[cb] = (...args) => {
        if (settled) return;
        settled = true;
        delete window[cb];
        resolve(interpretCallbackArgs(args));
      };
      let syncResult, threeArgThrew = false;
      try { syncResult = bridgeCall(cmd, '{}', cb); } catch (e) { threeArgThrew = true; }
      if (threeArgThrew) {
        try { syncResult = bridgeCall(cmd, cb); } catch (e) {
          delete window[cb];
          resolve({ errno: -1, stdout: '', stderr: String(e) });
          return;
        }
      }
      const normalizedSync = normalize(syncResult);
      if (normalizedSync && !settled) {
        settled = true;
        delete window[cb];
        resolve(normalizedSync);
        return;
      }
      setTimeout(() => {
        if (settled) return;
        settled = true;
        delete window[cb];
        resolve({ errno: -1, stdout: '', stderr: 'timed out waiting for exec callback' });
      }, 8000);
    });
  }

  async function readParam(name) {
    const r = await ksuExec(`cat ${PARAMS}/${name} 2>/dev/null`);
    return r.errno === 0 ? r.stdout.trim() : null;
  }
  async function writeParam(name, value) {
    const r = await ksuExec(`echo ${value} > ${PARAMS}/${name} 2>&1`);
    return r.errno === 0;
  }
  async function readFile(path) {
    const r = await ksuExec(`cat ${path} 2>/dev/null`);
    return r.errno === 0 ? r.stdout.trim() : null;
  }
  async function writeFile(path, value) {
    const r = await ksuExec(`echo ${value} > ${path} 2>&1`);
    return r.errno === 0;
  }
  async function readBatch(paths) {
    if (!paths.length) return [];
    const sep = '<<<ROCK_SEP>>>';
    const cmd = paths.map(p => `cat '${p}' 2>/dev/null; printf '\\n${sep}\\n'`).join('; ');
    const r = await ksuExec(cmd);
    if (r.errno !== 0 && !r.stdout) return paths.map(() => null);
    const parts = r.stdout.split(sep);
    return paths.map((_, i) => {
      const s = parts[i] != null ? parts[i].trim() : '';
      return s.length ? s : null;
    });
  }
  async function moduleLoaded() {
    const r = await ksuExec(`if [ -d ${PARAMS_V2} ]; then echo v2; elif [ -d ${PARAMS_LEGACY} ]; then echo v1; else echo no; fi`);
    const out = r.errno === 0 ? r.stdout.trim() : 'no';
    if (out === 'v2') { PARAMS = PARAMS_V2; return true; }
    if (out === 'v1') { PARAMS = PARAMS_LEGACY; return true; }
    return false;
  }




  async function detectCpuInfo() {
    if (!els.cpuBrandName || !els.cpuBrandModel) return;

    const r = await ksuExec(`
      printf 'PROPS=\\n';
      for k in ro.soc.model ro.soc.manufacturer ro.mediatek.platform ro.vendor.mediatek.platform ro.board.platform ro.product.board ro.hardware; do
        v=$(getprop "$k" 2>/dev/null); [ -n "$v" ] && printf '[%s]: [%s]\\n' "$k" "$v";
      done;
      printf '\\nDT_MODEL='; tr '\\0' '\\n' < /proc/device-tree/model 2>/dev/null;
      printf '\\nDT_COMPATIBLE='; tr '\\0' '\\n' < /proc/device-tree/compatible 2>/dev/null;
      printf '\\nCPUINFO=\\n'; cat /proc/cpuinfo 2>/dev/null;
      printf '\\nARCH=\\n'; uname -m 2>/dev/null
    `);
    if (r.errno !== 0 || !r.stdout) return;

    const raw = r.stdout;
    const prop = (name) => {
      const escaped = name.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
      const m = raw.match(new RegExp('^\\s*\\[' + escaped + '\\]: \\[(.*?)\\]$', 'm'));
      return m ? m[1].trim() : '';
    };
    const clean = (v) => String(v || '').replace(/\s+/g, ' ').replace(/[\0]/g, '').trim();
    const socModel = clean(prop('ro.soc.model'));
    const socManufacturer = clean(prop('ro.soc.manufacturer'));
    const platform = clean(prop('ro.mediatek.platform') || prop('ro.vendor.mediatek.platform') || prop('ro.board.platform'));
    const productBoard = clean(prop('ro.product.board'));
    const hardware = clean(prop('ro.hardware'));
    const dtModel = clean((raw.match(/^DT_MODEL=(.*)$/m) || [, ''])[1]);
    const dtCompatible = clean((raw.match(/^DT_COMPATIBLE=(.*)$/m) || [, ''])[1]);
    const cpuText = raw.split('CPUINFO=')[1] || '';
    const archText = (raw.split('ARCH=')[1] || '').trim();
    const haystack = [socModel, socManufacturer, platform, productBoard, hardware, dtModel, dtCompatible, cpuText, archText, raw].join(' ');

    const modelMatch = haystack.match(/\bMT[0-9]{4,6}(?:V\/[A-Z0-9]+|\/[A-Z0-9]+|[A-Z]+)?\b/i);
    const model = modelMatch ? modelMatch[0].toUpperCase() : (socModel || platform || productBoard || hardware || '—');

    const marketingMatches = haystack.match(/\b(?:MediaTek\s+)?(?:Helio|Dimensity)\s+[A-Za-z0-9][A-Za-z0-9.+_-]*/ig) || [];
    let family = marketingMatches.map(v => clean(v).replace(/^MediaTek\s+/i, '')).sort((a,b) => b.length - a.length)[0] || '';
    if (!family && socModel && /^(Helio|Dimensity)\b/i.test(socModel)) family = socModel;
    if (!family) family = model;

    const cpuParts = [...cpuText.matchAll(/^CPU part\s*:\s*(0x[0-9a-f]+)/gim)].map(m => m[1].toLowerCase());
    const partName = { '0xd05': 'Cortex-A55', '0xd0b': 'Cortex-A76', '0xd0a': 'Cortex-A75', '0xd08': 'Cortex-A72', '0xd03': 'Cortex-A53' };
    const counts = new Map();
    for (const part of cpuParts) {
      const name = partName[part];
      if (name) counts.set(name, (counts.get(name) || 0) + 1);
    }
    const archParts = [...counts.entries()].map(([name, count]) => `${count}× ${name}`);
    const cpuCount = (cpuText.match(/^processor\s*:/gim) || []).length;
    if (!archParts.length && cpuCount) archParts.push(`${cpuCount}× CPU cores`);
    const arch = /aarch64|arm64|armv[5-9]|\bARM\b/i.test(archText) ||
                 /aarch64|arm64|armv[5-9]|\bARM\b/i.test(cpuText) ? 'ARM' : '';
    const footer = [archParts.join(' + '), arch].filter(Boolean).join(' · ');

    els.cpuBrandName.textContent = family || model;
    els.cpuBrandModel.textContent = model;
    if (els.cpuInfoFoot) els.cpuInfoFoot.textContent = footer;
  }

  async function detectGpuInfo() {
    if (!els.gpuInfoFoot || !els.gpuBrandName) return;
    let gpuName = '';
    let vendor = '';
    let glVersion = '';
    try {
      const c = document.createElement('canvas');
      const gl = c.getContext('webgl') || c.getContext('experimental-webgl');
      if (gl) {
        const dbg = gl.getExtension('WEBGL_debug_renderer_info');
        if (dbg) {
          gpuName = String(gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL) || '').trim();
          vendor = String(gl.getParameter(dbg.UNMASKED_VENDOR_WEBGL) || '').trim();
        }
        glVersion = String(gl.getParameter(gl.VERSION) || '').trim();
      }
    } catch (e) {}

    if (!gpuName) {
      const r = await ksuExec(`
        for f in /sys/module/mali/version /sys/class/misc/mali0/device/uevent /proc/device-tree/compatible; do
          [ -r "$f" ] && { tr '\\0' ' ' < "$f" 2>/dev/null; printf '\\n'; };
        done
      `);
      if (r.errno === 0 && r.stdout) {
        const m = r.stdout.match(/(?:Mali[-_ ]|Adreno\s+|PowerVR\s+)[^,\n]+/i);
        if (m) gpuName = m[0].trim();
      }
    }
    if (!gpuName) return;

    const archMatch = (gpuName + ' ' + glVersion).match(/\b(Valhall|Bifrost|Utgard)\b/i);
    const gpuArch = archMatch ? archMatch[1][0].toUpperCase() + archMatch[1].slice(1).toLowerCase() : '';

    els.gpuBrandName.textContent = gpuName;
    if (els.gpuBrandArch) {
      els.gpuBrandArch.textContent = gpuArch || 'GPU';
      els.gpuBrandArch.hidden = !gpuArch;
    }
    const footer = [gpuName, vendor, glVersion].filter((v, i, a) => v && a.indexOf(v) === i).join(' · ');
    els.gpuInfoFoot.textContent = footer;
  }

  const toastEl = document.getElementById('toast');
  let toastTimer = null;
  function toast(msg) {
    if (window.ksu && typeof window.ksu.toast === 'function') {
      try { window.ksu.toast(msg); return; } catch (e) {  }
    }
    toastEl.textContent = msg;
    toastEl.classList.add('show');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => toastEl.classList.remove('show'), 2600);
  }


  const els = {
    statusDot: document.getElementById('statusDot'),
    statusText: document.getElementById('statusText'),
    gpuInfoFoot: document.getElementById('gpuInfoFoot'),
    gpuBrandName: document.getElementById('gpuBrandName'),
    gpuBrandArch: document.getElementById('gpuBrandArch'),
    cpuBrandName: document.getElementById('cpuBrandName'),
    cpuBrandModel: document.getElementById('cpuBrandModel'),
    cpuInfoFoot: document.getElementById('cpuInfoFoot'),
    gpuFreqSlider: document.getElementById('gpuFreqSlider'),
    gpuFreq: document.getElementById('gpuFreq'),
    gpuFreqOut: document.getElementById('gpuFreqOut'),
    gpuFreqRange: document.getElementById('gpuFreqRange'),
    gpuVoltSlider: document.getElementById('gpuVoltSlider'),
    gpuVolt: document.getElementById('gpuVolt'),
    gpuVoltOut: document.getElementById('gpuVoltOut'),
    gpuVoltRange: document.getElementById('gpuVoltRange'),
    gpuVsram: document.getElementById('gpuVsram'),
    gpuVsramOut: document.getElementById('gpuVsramOut'),
    gpuApplyBtn: document.getElementById('gpuApplyBtn'),
    gpuRestoreBtn: document.getElementById('gpuRestoreBtn'),
    cpuLLSlider: document.getElementById('cpuLLSlider'),
    cpuLL: document.getElementById('cpuLL'),
    cpuLLOut: document.getElementById('cpuLLOut'),
    cpuLLRange: document.getElementById('cpuLLRange'),
    cpuBSlider: document.getElementById('cpuBSlider'),
    cpuB: document.getElementById('cpuB'),
    cpuBOut: document.getElementById('cpuBOut'),
    cpuBRange: document.getElementById('cpuBRange'),
    cpuApplyBtn: document.getElementById('cpuApplyBtn'),
    cpuRestoreBtn: document.getElementById('cpuRestoreBtn'),
  };

  const homeEls = {
    cpuLL: document.getElementById('homeCpuLL'),
    cpuB: document.getElementById('homeCpuB'),
    cpuStatus: document.getElementById('homeCpuStatus'),
    gpuFreq: document.getElementById('homeGpuFreq'),
    gpuVolt: document.getElementById('homeGpuVolt'),
    gpuStatus: document.getElementById('homeGpuStatus'),
  };
  let cpuOcActive = false;
  let gpuOcActive = false;




  function updateHomeStatus() {
    homeEls.cpuStatus.textContent = cpuOcActive ? 'OC active' : 'Stock';
    homeEls.cpuStatus.classList.toggle('stat-active', cpuOcActive);
    homeEls.gpuStatus.textContent = gpuOcActive ? 'OC active' : 'Stock';
    homeEls.gpuStatus.classList.toggle('stat-active', gpuOcActive);
  }




  let homeRefreshing = false;
  async function refreshHomeLive() {
    if (homeRefreshing) return;
    homeRefreshing = true;
    try {
      const needOpp = Object.keys(gpuOppMap).length === 0;
      const paths = [
        CPU_POLICY0 + '/scaling_cur_freq',
        CPU_POLICY6 + '/scaling_cur_freq',
        GPU_CUR_FREQ,
      ];
      if (needOpp) paths.push(GPU_WORKING_OPP);
      const [cllRaw, cbRaw, gedRaw, oppRaw] = await readBatch(paths);
      if (needOpp && oppRaw) gpuOppMap = parseGpuOppTable(oppRaw);

      const cllText = (cllRaw && Number(cllRaw) > 0) ? Math.round(khzToMhz(Number(cllRaw))) + ' MHz' : '—';
      const cbText = (cbRaw && Number(cbRaw) > 0) ? Math.round(khzToMhz(Number(cbRaw))) + ' MHz' : '—';
      if (homeEls.cpuLL.textContent !== cllText) homeEls.cpuLL.textContent = cllText;
      if (homeEls.cpuB.textContent !== cbText) homeEls.cpuB.textContent = cbText;

      let gpuFreqText = '—';
      let gpuVoltText = '—';
      if (gedRaw) {
        const parts = gedRaw.trim().split(/\s+/);
        if (parts.length >= 2) {
          const idx = parseInt(parts[0]);
          const freqKhz = parseInt(parts[1]);
          if (!isNaN(freqKhz) && freqKhz > 0) gpuFreqText = Math.round(khzToMhz(freqKhz)) + ' MHz';
          if (!isNaN(idx)) {
            const opp = gpuOppMap[idx];
            if (opp) gpuVoltText = opp.volt.toFixed(2) + ' mV';
          }
        }
      }
      if (homeEls.gpuFreq.textContent !== gpuFreqText) homeEls.gpuFreq.textContent = gpuFreqText;
      if (homeEls.gpuVolt.textContent !== gpuVoltText) homeEls.gpuVolt.textContent = gpuVoltText;
    } finally {
      homeRefreshing = false;
    }
  }

  let homeRefreshTimer = null;
  const HOME_REFRESH_MS = 3500;
  function startHomeRefresh() {
    refreshHomeLive();
    if (homeRefreshTimer) return;
    homeRefreshTimer = setInterval(refreshHomeLive, HOME_REFRESH_MS);
  }
  function stopHomeRefresh() {
    if (homeRefreshTimer) {
      clearInterval(homeRefreshTimer);
      homeRefreshTimer = null;
    }
  }
  window.homeRefresh = { start: startHomeRefresh, stop: stopHomeRefresh };

  document.addEventListener('visibilitychange', () => {
    if (document.hidden) {
      stopHomeRefresh();
    } else {
      const home = document.getElementById('screen-home');
      if (home && !home.hidden) startHomeRefresh();
    }
  });

  const ctrl = {
    gpuGov: document.getElementById('gpuGov'),
    gpuGovCurrent: document.getElementById('gpuGovCurrent'),
    gpuMinFreq: document.getElementById('gpuMinFreq'),
    gpuMinFreqCurrent: document.getElementById('gpuMinFreqCurrent'),
    gpuMaxFreq: document.getElementById('gpuMaxFreq'),
    gpuMaxFreqCurrent: document.getElementById('gpuMaxFreqCurrent'),
    cpuLittleGov: document.getElementById('cpuLittleGov'),
    cpuLittleGovCurrent: document.getElementById('cpuLittleGovCurrent'),
    cpuLittleMin: document.getElementById('cpuLittleMin'),
    cpuLittleMinCurrent: document.getElementById('cpuLittleMinCurrent'),
    cpuLittleMax: document.getElementById('cpuLittleMax'),
    cpuLittleMaxCurrent: document.getElementById('cpuLittleMaxCurrent'),
    cpuBigGov: document.getElementById('cpuBigGov'),
    cpuBigGovCurrent: document.getElementById('cpuBigGovCurrent'),
    cpuBigMin: document.getElementById('cpuBigMin'),
    cpuBigMinCurrent: document.getElementById('cpuBigMinCurrent'),
    cpuBigMax: document.getElementById('cpuBigMax'),
    cpuBigMaxCurrent: document.getElementById('cpuBigMaxCurrent'),
  };

  // NOTE: min is intentionally null until deriveStockFloors() determines a
  // real stock floor from the device (baseline JSON or a live read). We
  // never fall back to a made-up number -- if detection fails, the
  // corresponding OC section gets disabled with an explicit error instead
  // of silently trusting a guess that might not match this specific unit.
  const CPU_WARN_MHZ = 2600;
  const CAPS = {
    gpuFreq: { min: null, max: 1750 },
    gpuVolt: { min: null, max: 1000 },
    cpuLL:   { min: null, max: 3200 },
    cpuB:    { min: null, max: 3200 },
  };




  function updateSliderFill(key, sliderEl) {
    const cap = CAPS[key];
    const min = cap ? cap.min : Number(sliderEl.min) || 0;
    const max = cap ? cap.max : Number(sliderEl.max) || 100;
    const v = Number(sliderEl.value) || 0;
    const pct = max > min ? Math.min(100, Math.max(0, ((v - min) / (max - min)) * 100)) : 0;
    sliderEl.style.setProperty('--fill', pct + '%');
    sliderEl.classList.remove('zone-mid', 'zone-cap');
    if (pct >= 92) sliderEl.classList.add('zone-cap');
    else if (pct >= 70) sliderEl.classList.add('zone-mid');
  }








  // Minimum headroom that must remain between a dynamically-detected "stock"
  // floor and the configured OC ceiling. If the detected value doesn't leave
  // this much room, it means the source we read from (cpuinfo_max_freq /
  // the live GPU OPP table) has already been patched to report an OC value
  // instead of the real stock value -- in that case we ignore it and keep
  // the hardcoded default floor, instead of letting min collapse onto max
  // (which locks the slider at a single point and breaks OC-active detection).
  const CPU_FLOOR_MARGIN_MHZ = 100;
  const GPU_FLOOR_MARGIN_FREQ = 100;
  const GPU_FLOOR_MARGIN_VOLT = 30;

  const STOCK_BASELINE_JSON = '/data/adb/modules/rock_oc_mt6789/baseline/stock.json';

  async function deriveStockFloors() {
    // Preferred source: baseline captured by service.sh at boot, before the
    // module was ever inserted / before any OC could have been applied this
    // session. This is immune to idx0 getting overwritten by OC applies or
    // to cpuinfo_max_freq being patched for app-visible detection.
    const baselineRaw = await readFile(STOCK_BASELINE_JSON);
    let baseline = null;
    if (baselineRaw) {
      try { baseline = JSON.parse(baselineRaw); } catch (e) { baseline = null; }
    }

    let gpuFloorSet = false;
    if (baseline && baseline.gpu) {
      const freqKhz = Number(baseline.gpu.freq_khz);
      const voltRaw = Number(baseline.gpu.volt_raw);
      if (freqKhz > 0) {
        const stockFreq = Math.round(khzToMhz(freqKhz) / 5) * 5;
        if (stockFreq <= CAPS.gpuFreq.max) { CAPS.gpuFreq.min = stockFreq; gpuFloorSet = true; }
      }
      if (voltRaw > 0) {
        const stockVolt = Math.round(voltRaw / 100);
        if (stockVolt <= CAPS.gpuVolt.max) { CAPS.gpuVolt.min = stockVolt; gpuFloorSet = true; }
      }
    }

    let cpuFloorSet = { ll: false, b: false };
    if (baseline && baseline.cpu) {
      const llKhz = Number(baseline.cpu.ll_khz);
      const bKhz = Number(baseline.cpu.b_khz);
      if (llKhz > 0) {
        const stock = Math.round(khzToMhz(llKhz) / 10) * 10;
        if (stock <= CAPS.cpuLL.max) { CAPS.cpuLL.min = stock; cpuFloorSet.ll = true; }
      }
      if (bKhz > 0) {
        const stock = Math.round(khzToMhz(bKhz) / 10) * 10;
        if (stock <= CAPS.cpuB.max) { CAPS.cpuB.min = stock; cpuFloorSet.b = true; }
      }
    }

    // Fallback for installs without a baseline file yet (module updated but
    // service.sh hasn't run since), or if the file is unreadable. Same
    // margin-guard as before: don't trust a live-read "stock" value that
    // sits too close to the ceiling, since that likely means the source
    // itself has already been patched/overwritten by an OC apply.
    const [cllMaxRaw, cbMaxRaw, oppContent] = await Promise.all([
      cpuFloorSet.ll ? Promise.resolve(null) : readFile(CPU_POLICY0 + '/cpuinfo_max_freq'),
      cpuFloorSet.b ? Promise.resolve(null) : readFile(CPU_POLICY6 + '/cpuinfo_max_freq'),
      gpuFloorSet ? Promise.resolve(null) : readFile(GPU_WORKING_OPP),
    ]);

    if (cllMaxRaw != null && Number(cllMaxRaw) > 0) {
      const stock = Math.round(khzToMhz(Number(cllMaxRaw)) / 10) * 10;
      if (stock <= CAPS.cpuLL.max - CPU_FLOOR_MARGIN_MHZ) CAPS.cpuLL.min = stock;
    }
    if (cbMaxRaw != null && Number(cbMaxRaw) > 0) {
      const stock = Math.round(khzToMhz(Number(cbMaxRaw)) / 10) * 10;
      if (stock <= CAPS.cpuB.max - CPU_FLOOR_MARGIN_MHZ) CAPS.cpuB.min = stock;
    }

    if (oppContent != null) {
      gpuOppMap = parseGpuOppTable(oppContent);
      const stockGpu = getGpuStockMax(gpuOppMap);
      if (stockGpu) {
        const stockFreq = Math.round(stockGpu.freq / 5) * 5;
        const stockVolt = Math.round(stockGpu.volt);
        if (stockFreq <= CAPS.gpuFreq.max - GPU_FLOOR_MARGIN_FREQ) CAPS.gpuFreq.min = stockFreq;
        if (stockVolt <= CAPS.gpuVolt.max - GPU_FLOOR_MARGIN_VOLT) CAPS.gpuVolt.min = stockVolt;
      }
    } else if (!gpuFloorSet) {
      // baseline missing AND live read failed too -- CAPS.gpuFreq.min /
      // CAPS.gpuVolt.min stay null; still populate gpuOppMap best-effort so
      // other UI bits (freq dropdown, home readouts) keep working.
      gpuOppMap = parseGpuOppTable(await readFile(GPU_WORKING_OPP));
    }

    // If we genuinely could not determine a real stock floor from this
    // device (no baseline file, no live read either), do NOT fall back to
    // a guessed number. Disable the affected section instead so the person
    // knows OC bounds are unverified rather than silently trusting a value
    // that might not match their unit.
    const gpuUnknown = CAPS.gpuFreq.min == null || CAPS.gpuVolt.min == null;
    const cpuLLUnknown = CAPS.cpuLL.min == null;
    const cpuBUnknown = CAPS.cpuB.min == null;

    if (gpuUnknown) {
      els.gpuApplyBtn.disabled = true;
      els.gpuRestoreBtn.disabled = true;
      if (els.gpuFreqRange) els.gpuFreqRange.textContent = 'stock unknown -- OC disabled';
      if (els.gpuVoltRange) els.gpuVoltRange.textContent = 'stock unknown -- OC disabled';
      toast('GPU stock baseline unknown, OC disabled for safety');
    }
    if (cpuLLUnknown || cpuBUnknown) {
      els.cpuApplyBtn.disabled = true;
      els.cpuRestoreBtn.disabled = true;
      if (cpuLLUnknown && els.cpuLLRange) els.cpuLLRange.textContent = 'stock unknown -- OC disabled';
      if (cpuBUnknown && els.cpuBRange) els.cpuBRange.textContent = 'stock unknown -- OC disabled';
      toast('CPU stock baseline unknown, OC disabled for safety');
    }

    // From here on, only touch slider DOM bounds for sections where we
    // actually have a real floor -- an unknown section keeps whatever the
    // static HTML min= is, but stays disabled so it can't be applied.



    if (!cpuLLUnknown) {
      els.cpuLLSlider.min = els.cpuLL.min = CAPS.cpuLL.min;
      if (els.cpuLLRange) els.cpuLLRange.textContent = `${CAPS.cpuLL.min}–${CAPS.cpuLL.max} MHz`;
    }
    if (!cpuBUnknown) {
      els.cpuBSlider.min = els.cpuB.min = CAPS.cpuB.min;
      if (els.cpuBRange) els.cpuBRange.textContent = `${CAPS.cpuB.min}–${CAPS.cpuB.max} MHz`;
    }
    if (!gpuUnknown) {
      els.gpuFreqSlider.min = els.gpuFreq.min = CAPS.gpuFreq.min;
      els.gpuVoltSlider.min = els.gpuVolt.min = CAPS.gpuVolt.min;
      if (els.gpuFreqRange) els.gpuFreqRange.textContent = `${CAPS.gpuFreq.min}–${CAPS.gpuFreq.max} MHz`;
      if (els.gpuVoltRange) els.gpuVoltRange.textContent = `${CAPS.gpuVolt.min}–${CAPS.gpuVolt.max} mV`;
    }
  }

  function wirePair(key, sliderEl, numberEl, outEl, decimals = 0) {
    const render = (v) => {
      const num = Number(v) || 0;
      outEl.textContent = decimals ? num.toFixed(decimals) : String(num);
      updateSliderFill(key, sliderEl);
    };
    sliderEl.addEventListener('input', () => {
      numberEl.value = sliderEl.value;
      render(sliderEl.value);
    });
    numberEl.addEventListener('input', () => {
      const val = Number(numberEl.value);
      const min = Number(numberEl.min);
      const max = Number(numberEl.max);
      const clamped = Math.min(max, Math.max(min, isNaN(val) ? min : val));
      sliderEl.value = clamped;
      render(clamped);
    });
    render(numberEl.value);
  }

  wirePair('gpuFreq', els.gpuFreqSlider, els.gpuFreq, els.gpuFreqOut);
  wirePair('gpuVolt', els.gpuVoltSlider, els.gpuVolt, els.gpuVoltOut, 2);

  // GPU rail guard (v1.1.0). Panic cause: Vgpu target below the active rail
  // voltage + VSRAM mirrored down under its floor -> __gpufreq_abort BUG().
  // - VSRAM floor = vsram of lowest OPP (750 mV on mt6789), never below it.
  // - Vgpu floor  = max(stock OPP0 volt, live OPP1 volt): idx0 must never be
  //   lower than the next-slower OPP (keeps volt monotonic with freq).
  const GPU_VSRAM_FLOOR_FALLBACK_MV = 750;
  function gpuVsramFloor() {
    const idxs = Object.keys(gpuOppMap).map(Number).sort((a, b) => a - b);
    const last = idxs.length ? gpuOppMap[idxs[idxs.length - 1]] : null;
    return (last && last.vsram) ? last.vsram : GPU_VSRAM_FLOOR_FALLBACK_MV;
  }
  function gpuVoltFloor() {
    let f = CAPS.gpuVolt.min;
    const o1 = gpuOppMap[1];
    if (o1 && Number.isFinite(o1.volt)) f = Math.max(f == null ? 0 : f, o1.volt);
    return f;
  }
  function gpuVsramFor(voltMv) {
    return Math.max(gpuVsramFloor(), voltMv);
  }

  function syncGpuVsram() {
    const voltage = Number(els.gpuVolt.value);
    if (!Number.isFinite(voltage)) return;
    const vsram = gpuVsramFor(voltage);
    els.gpuVsram.value = vsram;
    els.gpuVsramOut.textContent = vsram.toFixed(2);
  }

  els.gpuVoltSlider.addEventListener('input', syncGpuVsram);
  els.gpuVolt.addEventListener('input', syncGpuVsram);
  els.gpuVsram.addEventListener('input', syncGpuVsram);
  wirePair('cpuLL', els.cpuLLSlider, els.cpuLL, els.cpuLLOut);
  wirePair('cpuB', els.cpuBSlider, els.cpuB, els.cpuBOut);

  let highFreqWarnAck = false;
  let highFreqWarnOpen = false;
  function showHighFreqWarning({ title, msg, cancelLabel, confirmLabel }) {
    const overlay = document.getElementById('ocWarnOverlay');
    const backdrop = document.getElementById('ocWarnBackdrop');
    const titleEl = document.getElementById('ocWarnTitle');
    const msgEl = document.getElementById('ocWarnMsg');
    const cancelBtn = document.getElementById('ocWarnCancel');
    const confirmBtn = document.getElementById('ocWarnConfirm');
    if (!overlay || !cancelBtn || !confirmBtn) return Promise.resolve(true);
    if (highFreqWarnOpen) return Promise.resolve(false);
    highFreqWarnOpen = true;
    titleEl.textContent = title || 'FREQUENCY > 2.6 GHz';
    msgEl.textContent = msg;
    cancelBtn.textContent = cancelLabel || 'CLAMP 2600 MHz';
    confirmBtn.textContent = confirmLabel || 'CONTINUE';
    overlay.hidden = false;
    return new Promise((resolve) => {
      const finish = (ok) => {
        overlay.hidden = true;
        highFreqWarnOpen = false;
        cancelBtn.removeEventListener('click', onCancel);
        backdrop.removeEventListener('click', onCancel);
        confirmBtn.removeEventListener('click', onConfirm);
        resolve(ok);
      };
      const onCancel = () => finish(false);
      const onConfirm = () => finish(true);
      cancelBtn.addEventListener('click', onCancel);
      backdrop.addEventListener('click', onCancel);
      confirmBtn.addEventListener('click', onConfirm);
    });
  }

  function wireHighFreqGuard(key, label, sliderEl, numberEl, outEl) {
    const check = async () => {
      const v = Number(numberEl.value);
      if (v <= CPU_WARN_MHZ) {
        if (Number(els.cpuLL.value) <= CPU_WARN_MHZ && Number(els.cpuB.value) <= CPU_WARN_MHZ) {
          highFreqWarnAck = false;
        }
        return;
      }
      if (highFreqWarnAck) return;
      const ok = await showHighFreqWarning({
        title: `${label} > 2.6 GHz (${v} MHz)`,
        msg: `You set ${label} to ${v} MHz (above 2600 MHz safe threshold).\n\nHigh clocks increase heat, power draw, and risk random reboot/instability depending on silicon bin.\nKernel thermal guard, +60% stock cap, and 3.2 GHz hard cap remain active.`,
        cancelLabel: 'CLAMP 2600 MHz',
        confirmLabel: 'I UNDERSTAND',
      });
      if (ok) {
        highFreqWarnAck = true;
      } else {
        sliderEl.value = CPU_WARN_MHZ;
        numberEl.value = CPU_WARN_MHZ;
        outEl.textContent = String(CPU_WARN_MHZ);
        updateSliderFill(key, sliderEl);
      }
    };
    sliderEl.addEventListener('change', check);
    numberEl.addEventListener('change', check);
  }
  wireHighFreqGuard('cpuLL', 'LITTLE CLUSTER', els.cpuLLSlider, els.cpuLL, els.cpuLLOut);
  wireHighFreqGuard('cpuB', 'BIG CLUSTER', els.cpuBSlider, els.cpuB, els.cpuBOut);

  const mhzToKhz = (mhz) => Math.round(Number(mhz) * 1000);
  const khzToMhz = (khz) => Number(khz) / 1000;
  const mvToRaw = (mv) => Math.round(Number(mv) * 100);
  const rawToMv = (raw) => Number(raw) / 100;

  function classifyResult(text) {
    if (!text) return null;
    if (/^OK\b|"status"\s*:\s*"OK"/i.test(text)) return 'ok';
    if (/^FAIL\b|"status"\s*:\s*"FAIL"/i.test(text)) return 'fail';
    return null;
  }

  function parseCpuResult(text) {
    if (!text) return null;
    const llMatch = text.match(/LL(?:_idx\d+)?=(\d+)(?:KHz)?/i);
    const bMatch = text.match(/\bb(?:_idx\d+)?=(\d+)(?:KHz)?/i);
    if (llMatch && bMatch) {
      return { ll: khzToMhz(parseInt(llMatch[1])), b: khzToMhz(parseInt(bMatch[1])) };
    }
    return null;
  }

  function parseGpuResult(text) {
    if (!text) return null;
    const disabled = /disabled/i.test(text);
    const freqMatch = text.match(/freq=(\d+)/i);
    const voltMatch = text.match(/volt=(\d+)/i);
    if (disabled) return { enabled: false };
    if (freqMatch) {
      const freq = khzToMhz(parseInt(freqMatch[1]));
      const volt = voltMatch ? rawToMv(parseInt(voltMatch[1])) : null;
      return { enabled: true, freq, volt };
    }
    return null;
  }


  async function applyGpu() {
    els.gpuApplyBtn.disabled = true;
    try {
      // refresh live OPP table so guard uses real idx1/last-OPP values
      const liveOpp = await readFile(GPU_WORKING_OPP);
      if (liveOpp) gpuOppMap = parseGpuOppTable(liveOpp);
      const voltMv = Number(els.gpuVolt.value);
      const voltFloor = gpuVoltFloor();
      if (voltFloor == null || voltFloor <= 0) {
        toast('GPU stock volt unknown, apply blocked');
        return;
      }
      if (!Number.isFinite(voltMv) || voltMv < voltFloor) {
        toast('Vgpu < ' + voltFloor.toFixed(2) + ' mV, apply blocked');
        return;
      }
      const freqKhz = mhzToKhz(els.gpuFreq.value);
      const voltRaw = mvToRaw(voltMv);
      const vsramRaw = mvToRaw(gpuVsramFor(voltMv));
      await writeParam('gpu_target_freq', freqKhz);
      await writeParam('gpu_target_volt', voltRaw);
      await writeParam('gpu_target_vsram', vsramRaw);
      await writeParam('gpu_oc_apply', 1);
      const result = await readParam('gpu_oc_result');
      const failed = classifyResult(result) === 'fail';
      toast(failed ? 'GPU apply failed' : 'GPU OC applied');
      if (!failed) { gpuOcActive = true; updateHomeStatus(); refreshHomeLive(); }
    } finally {
      els.gpuApplyBtn.disabled = false;
    }
  }

  async function restoreGpu() {
    if (CAPS.gpuFreq.min == null || CAPS.gpuVolt.min == null) {
      toast('GPU stock baseline unknown, refusing to restore blind');
      return;
    }
    els.gpuRestoreBtn.disabled = true;
    try {
      const minFreq = CAPS.gpuFreq.min;
      const minVolt = CAPS.gpuVolt.min;
      els.gpuFreq.value = minFreq; els.gpuFreqSlider.value = minFreq;
      els.gpuVolt.value = minVolt; els.gpuVoltSlider.value = minVolt;
      els.gpuVsram.value = minVolt;
      wirePair('gpuFreq', els.gpuFreqSlider, els.gpuFreq, els.gpuFreqOut);
      wirePair('gpuVolt', els.gpuVoltSlider, els.gpuVolt, els.gpuVoltOut, 2);
      syncGpuVsram();
      await writeParam('gpu_target_freq', 0);
      await writeParam('gpu_target_volt', 0);
      await writeParam('gpu_target_vsram', 0);
      await writeParam('gpu_oc_apply', 1);
      await readParam('gpu_oc_result');
      toast('GPU restored to minimum');
      gpuOcActive = false;
      updateHomeStatus();
      refreshHomeLive();
    } finally {
      els.gpuRestoreBtn.disabled = false;
    }
  }


  async function refreshCpuStats() {
    await writeParam('cpu_stats_refresh', 1);
    await writeParam('cpu_stats_refresh', 2);
  }

  async function applyCpu() {
    const llMhz = Number(els.cpuLL.value);
    const bMhz = Number(els.cpuB.value);
    if (llMhz > CPU_WARN_MHZ || bMhz > CPU_WARN_MHZ) {
      const ok = await showHighFreqWarning({
        title: 'CONFIRM APPLY > 2.6 GHz',
        msg: `Applying extreme CPU clocks:\n• LITTLE: ${llMhz} MHz\n• BIG: ${bMhz} MHz\n\nRuntime ceiling will be raised up to 3.2 GHz (thermal guard + +60% stock cap stay active). Proceed?`,
        cancelLabel: 'CANCEL',
        confirmLabel: 'APPLY OC',
      });
      if (!ok) return;
      highFreqWarnAck = true;
    }
    els.cpuApplyBtn.disabled = true;
    try {
      const llKhz = mhzToKhz(llMhz);
      const bKhz = mhzToKhz(bMhz);
      const reqCeiling = Math.min(3200000, Math.max(2600000, llKhz, bKhz));
      await writeParam('cpu_oc_ceiling_khz', reqCeiling);
      await writeParam('cpu_ll_target_khz', llKhz);
      await writeParam('cpu_b_target_khz', bKhz);
      await writeParam('cpu_oc_apply', 1);
      await refreshCpuStats();
      const result = await readParam('cpu_oc_result');
      const failed = classifyResult(result) === 'fail';
      toast(failed ? 'CPU apply failed' : 'CPU OC applied');
      if (!failed) { cpuOcActive = true; updateHomeStatus(); refreshHomeLive(); }
    } finally {
      els.cpuApplyBtn.disabled = false;
    }
  }

  async function restoreCpu() {
    if (CAPS.cpuLL.min == null || CAPS.cpuB.min == null) {
      toast('CPU stock baseline unknown, refusing to restore blind');
      return;
    }
    els.cpuRestoreBtn.disabled = true;
    try {
      const minLL = CAPS.cpuLL.min;
      const minB = CAPS.cpuB.min;
      els.cpuLL.value = minLL; els.cpuLLSlider.value = minLL;
      els.cpuB.value = minB; els.cpuBSlider.value = minB;
      wirePair('cpuLL', els.cpuLLSlider, els.cpuLL, els.cpuLLOut);
      wirePair('cpuB', els.cpuBSlider, els.cpuB, els.cpuBOut);
      await writeParam('cpu_ll_target_khz', 0);
      await writeParam('cpu_b_target_khz', 0);
      await writeParam('cpu_oc_apply', 1);
      await refreshCpuStats();
      await readParam('cpu_oc_result');
      toast('CPU restored to minimum');
      cpuOcActive = false;
      updateHomeStatus();
      refreshHomeLive();
    } finally {
      els.cpuRestoreBtn.disabled = false;
    }
  }

  els.gpuApplyBtn.addEventListener('click', applyGpu);
  els.gpuRestoreBtn.addEventListener('click', restoreGpu);
  els.cpuApplyBtn.addEventListener('click', applyCpu);
  els.cpuRestoreBtn.addEventListener('click', restoreCpu);





  const GPU_WORKING_OPP = '/proc/gpufreqv2/gpu_working_opp_table';
  const GPU_POWER_POLICY = '/sys/devices/platform/soc/13000000.mali/power_policy';
  const GPU_UPBOUND = '/sys/kernel/ged/hal/custom_upbound_gpu_freq';
  const GPU_BOOST = '/sys/kernel/ged/hal/custom_boost_gpu_freq';
  const GPU_CUR_FREQ = '/sys/kernel/ged/hal/current_freqency';

  const CPU_POLICY0 = '/sys/devices/system/cpu/cpufreq/policy0';
  const CPU_POLICY6 = '/sys/devices/system/cpu/cpufreq/policy6';

  let gpuOppMap = {};
  let controlsReady = false;
  let controlsLoading = false;













  function parseGpuOppTable(content) {
    const map = {};
    if (!content) return map;
    for (const line of content.split('\n')) {
      const match = line.match(/\[(\d+)\]\s*freq:\s*(\d+),\s*volt:\s*(\d+)(?:,\s*vsram:\s*(\d+))?/);
      if (match) {
        map[parseInt(match[1])] = {
          freq: parseInt(match[2]) / 1000,
          volt: parseInt(match[3]) / 100,
          vsram: match[4] ? parseInt(match[4]) / 100 : null,
        };
      }
    }
    return map;
  }




  function getGpuStockMax(oppMap) {
    let best = null;
    for (const idx of Object.keys(oppMap)) {
      const entry = oppMap[idx];
      if (!best || entry.freq > best.freq) best = entry;
    }
    return best;
  }

  function buildGpuFreqOptions(selectEl, oppMap) {
    selectEl.innerHTML = '';
    const idxList = Object.keys(oppMap).sort((a, b) => a - b);
    if (idxList.length === 0) {
      const opt = document.createElement('option');
      opt.value = '';
      opt.textContent = 'No freq table';
      selectEl.appendChild(opt);
      return;
    }
    for (const idx of idxList) {
      const opt = document.createElement('option');
      opt.value = idx;
      opt.textContent = oppMap[idx].freq.toString();
      selectEl.appendChild(opt);
    }
  }

  function selectGpuFreqIdx(selectEl, currentEl, idxRaw, oppMap) {
    _selectGpuFreqIdxImpl(selectEl, currentEl, idxRaw, oppMap);
    syncSelectTrigger(selectEl);
  }
  function _selectGpuFreqIdxImpl(selectEl, currentEl, idxRaw, oppMap) {
    if (idxRaw != null && idxRaw.trim() !== '') {
      const idx = parseInt(idxRaw.trim());
      if (!isNaN(idx) && oppMap[idx] !== undefined) {
        currentEl.textContent = oppMap[idx].freq + ' MHz';
        const opts = selectEl.options;
        for (let i = 0; i < opts.length; i++) {
          if (parseInt(opts[i].value) === idx) { opts[i].selected = true; return; }
        }
        return;
      }
    }
    currentEl.textContent = '—';
  }

  function parseActiveGov(content) {
    if (!content) return null;
    const match = content.match(/[\[\(](\w+)[\]\)]/);
    if (match) return match[1];
    const words = content.trim().split(/\s+/);
    return words.length === 1 ? words[0] : null;
  }





  function buildGovOptions(selectEl, content, fallback) {
    selectEl.innerHTML = '';
    const list = content ? content.trim().split(/\s+/).filter(Boolean) : [];
    const cleaned = (list.length ? list : fallback).map(g => g.replace(/^\[|\]$/g, ''));
    const unique = [...new Set(cleaned)];
    for (const g of unique) {
      const opt = document.createElement('option');
      opt.value = g;
      opt.textContent = g;
      selectEl.appendChild(opt);
    }
  }

  function selectGovValue(selectEl, currentEl, activeGov, rawContent) {
    _selectGovValueImpl(selectEl, currentEl, activeGov, rawContent);
    syncSelectTrigger(selectEl);
  }
  function _selectGovValueImpl(selectEl, currentEl, activeGov, rawContent) {
    const label = activeGov || (rawContent ? rawContent.trim() : null);
    currentEl.textContent = label || '—';
    if (!label) return;
    const opts = selectEl.options;
    for (let i = 0; i < opts.length; i++) {
      if (opts[i].value === label) { opts[i].selected = true; return; }
    }
  }

  function buildCpuFreqOptions(selectEl, content, ocKhz) {
    selectEl.innerHTML = '';
    let freqs = content ? content.trim().split(/\s+/).filter(Boolean) : [];
    if (ocKhz && Number(ocKhz) > 0) {
      const ocStr = String(Number(ocKhz));
      if (!freqs.includes(ocStr)) freqs.push(ocStr);
      freqs.sort((a,b)=>Number(a)-Number(b));
    }
    for (const f of freqs) {
      const opt = document.createElement('option');
      opt.value = f;
      opt.textContent = (parseInt(f) / 1000) + '';
      selectEl.appendChild(opt);
    }
  }

  function selectCpuFreqValue(selectEl, currentEl, value) {
    _selectCpuFreqValueImpl(selectEl, currentEl, value);
    syncSelectTrigger(selectEl);
  }
  function _selectCpuFreqValueImpl(selectEl, currentEl, value) {
    if (!value) { currentEl.textContent = '—'; return; }
    const targetStr = value.trim();
    currentEl.textContent = (parseInt(targetStr) / 1000) + ' MHz';
    const opts = selectEl.options;
    for (let i = 0; i < opts.length; i++) {
      if (opts[i].value === targetStr) { opts[i].selected = true; return; }
    }


    const opt = document.createElement('option');
    opt.value = targetStr;
    opt.textContent = (parseInt(targetStr) / 1000) + '';
    selectEl.appendChild(opt);
    opt.selected = true;
  }


  async function refreshAllControls(refreshToken) {
    if (controlsLoading) return;
    controlsLoading = true;
    try {
      const [
        gpuOppContent, gpuGovContent, gpuMinIdx, gpuMaxIdx,
        cpuLittleGovList, cpuBigGovList, cpuLittleGovVal, cpuBigGovVal,
        cpuLittleFreqList, cpuBigFreqList,
        cpuLittleMinVal, cpuLittleMaxVal, cpuBigMinVal, cpuBigMaxVal,
        ocLL, ocB,
      ] = await readBatch([
        GPU_WORKING_OPP,
        GPU_POWER_POLICY,
        GPU_BOOST,
        GPU_UPBOUND,
        CPU_POLICY0 + '/scaling_available_governors',
        CPU_POLICY6 + '/scaling_available_governors',
        CPU_POLICY0 + '/scaling_governor',
        CPU_POLICY6 + '/scaling_governor',
        CPU_POLICY0 + '/scaling_available_frequencies',
        CPU_POLICY6 + '/scaling_available_frequencies',
        CPU_POLICY0 + '/scaling_min_freq',
        CPU_POLICY0 + '/scaling_max_freq',
        CPU_POLICY6 + '/scaling_min_freq',
        CPU_POLICY6 + '/scaling_max_freq',
        `${PARAMS}/cpu_ll_target_khz`,
        `${PARAMS}/cpu_b_target_khz`,
      ]);

      if (refreshToken !== undefined && refreshToken !== controlsRefreshToken) return;

      gpuOppMap = parseGpuOppTable(gpuOppContent);


      buildGpuFreqOptions(ctrl.gpuMinFreq, gpuOppMap);
      buildGpuFreqOptions(ctrl.gpuMaxFreq, gpuOppMap);
      buildGovOptions(ctrl.gpuGov, gpuGovContent, ['coarse_demand', 'always_on']);
      selectGovValue(ctrl.gpuGov, ctrl.gpuGovCurrent, parseActiveGov(gpuGovContent), gpuGovContent);
      selectGpuFreqIdx(ctrl.gpuMinFreq, ctrl.gpuMinFreqCurrent, gpuMinIdx, gpuOppMap);
      selectGpuFreqIdx(ctrl.gpuMaxFreq, ctrl.gpuMaxFreqCurrent, gpuMaxIdx, gpuOppMap);


      buildGovOptions(ctrl.cpuLittleGov, cpuLittleGovList, []);
      selectGovValue(ctrl.cpuLittleGov, ctrl.cpuLittleGovCurrent, cpuLittleGovVal ? cpuLittleGovVal.trim() : null, cpuLittleGovVal);
      buildCpuFreqOptions(ctrl.cpuLittleMin, cpuLittleFreqList, ocLL);
      buildCpuFreqOptions(ctrl.cpuLittleMax, cpuLittleFreqList, ocLL);
      selectCpuFreqValue(ctrl.cpuLittleMin, ctrl.cpuLittleMinCurrent, cpuLittleMinVal);
      selectCpuFreqValue(ctrl.cpuLittleMax, ctrl.cpuLittleMaxCurrent, cpuLittleMaxVal);


      buildGovOptions(ctrl.cpuBigGov, cpuBigGovList, []);
      selectGovValue(ctrl.cpuBigGov, ctrl.cpuBigGovCurrent, cpuBigGovVal ? cpuBigGovVal.trim() : null, cpuBigGovVal);
      buildCpuFreqOptions(ctrl.cpuBigMin, cpuBigFreqList, ocB);
      buildCpuFreqOptions(ctrl.cpuBigMax, cpuBigFreqList, ocB);
      selectCpuFreqValue(ctrl.cpuBigMin, ctrl.cpuBigMinCurrent, cpuBigMinVal);
      selectCpuFreqValue(ctrl.cpuBigMax, ctrl.cpuBigMaxCurrent, cpuBigMaxVal);

      if (!controlsReady) setupDirectControls();
    } finally {
      controlsLoading = false;
    }
  }


  function setupDirectControls() {
    ctrl.gpuGov.addEventListener('change', async () => {
      const val = ctrl.gpuGov.value;
      if (!val) return;
      const ok = await writeFile(GPU_POWER_POLICY, val);
      if (ok) {
        toast('GPU governor: ' + val);
        const content = await readFile(GPU_POWER_POLICY);
        selectGovValue(ctrl.gpuGov, ctrl.gpuGovCurrent, parseActiveGov(content), content);
      } else toast('Failed');
    });

    ctrl.gpuMinFreq.addEventListener('change', async () => {
      const val = ctrl.gpuMinFreq.value;
      if (!val) return;
      const ok = await writeFile(GPU_BOOST, val);
      if (ok) {
        toast('GPU min: ' + val);
        const idxRaw = await readFile(GPU_BOOST);
        selectGpuFreqIdx(ctrl.gpuMinFreq, ctrl.gpuMinFreqCurrent, idxRaw, gpuOppMap);
      } else toast('Failed');
    });

    ctrl.gpuMaxFreq.addEventListener('change', async () => {
      const val = ctrl.gpuMaxFreq.value;
      if (!val) return;
      const ok = await writeFile(GPU_UPBOUND, val);
      if (ok) {
        toast('GPU max: ' + val);
        const idxRaw = await readFile(GPU_UPBOUND);
        selectGpuFreqIdx(ctrl.gpuMaxFreq, ctrl.gpuMaxFreqCurrent, idxRaw, gpuOppMap);
      } else toast('Failed');
    });

    ctrl.cpuLittleGov.addEventListener('change', async () => {
      const val = ctrl.cpuLittleGov.value;
      if (!val) return;
      const ok = await writeFile(CPU_POLICY0 + '/scaling_governor', val);
      if (ok) {
        toast('Little gov: ' + val);
        const content = await readFile(CPU_POLICY0 + '/scaling_governor');
        selectGovValue(ctrl.cpuLittleGov, ctrl.cpuLittleGovCurrent, content ? content.trim() : null, content);
      } else toast('Failed');
    });

    ctrl.cpuLittleMin.addEventListener('change', async () => {
      const val = ctrl.cpuLittleMin.value;
      if (!val) return;
      // persist via module param so guardian doesn't revert (fix: min always stock otherwise)
      const okP = await writeParam('cpu_ll_min_khz', val);
      const ok = await writeFile(CPU_POLICY0 + '/scaling_min_freq', val);
      if (ok || okP) {
        toast('Little min: ' + val);
        const v = await readFile(CPU_POLICY0 + '/scaling_min_freq');
        selectCpuFreqValue(ctrl.cpuLittleMin, ctrl.cpuLittleMinCurrent, v || val);
      } else toast('Failed');
    });

    ctrl.cpuLittleMax.addEventListener('change', async () => {
      const val = ctrl.cpuLittleMax.value;
      if (!val) return;
      const ok = await writeFile(CPU_POLICY0 + '/scaling_max_freq', val);
      if (ok) {
        toast('Little max: ' + val);
        const v = await readFile(CPU_POLICY0 + '/scaling_max_freq');
        selectCpuFreqValue(ctrl.cpuLittleMax, ctrl.cpuLittleMaxCurrent, v);
      } else toast('Failed');
    });

    ctrl.cpuBigGov.addEventListener('change', async () => {
      const val = ctrl.cpuBigGov.value;
      if (!val) return;
      const ok = await writeFile(CPU_POLICY6 + '/scaling_governor', val);
      if (ok) {
        toast('Big gov: ' + val);
        const content = await readFile(CPU_POLICY6 + '/scaling_governor');
        selectGovValue(ctrl.cpuBigGov, ctrl.cpuBigGovCurrent, content ? content.trim() : null, content);
      } else toast('Failed');
    });

    ctrl.cpuBigMin.addEventListener('change', async () => {
      const val = ctrl.cpuBigMin.value;
      if (!val) return;
      const okP = await writeParam('cpu_b_min_khz', val);
      const ok = await writeFile(CPU_POLICY6 + '/scaling_min_freq', val);
      if (ok || okP) {
        toast('Big min: ' + val);
        const v = await readFile(CPU_POLICY6 + '/scaling_min_freq');
        selectCpuFreqValue(ctrl.cpuBigMin, ctrl.cpuBigMinCurrent, v || val);
      } else toast('Failed');
    });

    ctrl.cpuBigMax.addEventListener('change', async () => {
      const val = ctrl.cpuBigMax.value;
      if (!val) return;
      const ok = await writeFile(CPU_POLICY6 + '/scaling_max_freq', val);
      if (ok) {
        toast('Big max: ' + val);
        const v = await readFile(CPU_POLICY6 + '/scaling_max_freq');
        selectCpuFreqValue(ctrl.cpuBigMax, ctrl.cpuBigMaxCurrent, v);
      } else toast('Failed');
    });

    controlsReady = true;
  }


  let controlsRefreshToken = 0;
  let controlsRefreshTimer = null;

  function startControls() {
    const token = ++controlsRefreshToken;
    clearTimeout(controlsRefreshTimer);
    controlsRefreshTimer = setTimeout(() => {
      if (token !== controlsRefreshToken || document.hidden) return;
      refreshAllControls(token);
    }, 90);
  }

  function stopControls() {
    ++controlsRefreshToken;
    clearTimeout(controlsRefreshTimer);
    controlsRefreshTimer = null;
  }

  window.controlsRefresh = { start: startControls, stop: stopControls };


  async function init() {
    if (!findBridge()) {
      els.statusDot.className = 'status-dot bad';
      els.statusText.textContent = 'no root bridge';
      [els.gpuApplyBtn, els.gpuRestoreBtn, els.cpuApplyBtn, els.cpuRestoreBtn].forEach(b => b.disabled = true);
      return;
    }



    detectCpuInfo();
    detectGpuInfo();

    const loaded = await moduleLoaded();
    if (!loaded) {
      els.statusDot.className = 'status-dot bad';
      els.statusText.textContent = 'rock_oc_mt6789 not loaded';
      [els.gpuApplyBtn, els.gpuRestoreBtn, els.cpuApplyBtn, els.cpuRestoreBtn].forEach(b => b.disabled = true);
      return;
    }

    els.statusDot.className = 'status-dot ok';
    els.statusText.textContent = 'module: loaded';

    await deriveStockFloors();

    const [gFreq, gVolt, gVsram, gResult, cLL, cB, cResult] = await readBatch([
      `${PARAMS}/gpu_target_freq`,
      `${PARAMS}/gpu_target_volt`,
      `${PARAMS}/gpu_target_vsram`,
      `${PARAMS}/gpu_oc_result`,
      `${PARAMS}/cpu_ll_target_khz`,
      `${PARAMS}/cpu_b_target_khz`,
      `${PARAMS}/cpu_oc_result`,
    ]);


    let appliedCpu = null;
    if (cResult) {
      const parsed = parseCpuResult(cResult);
      if (parsed) appliedCpu = parsed;
    }
    // If we couldn't determine a real stock floor, don't touch these
    // sliders at all -- deriveStockFloors() already disabled the Apply/
    // Restore buttons and set the range labels to "stock unknown".
    const cpuLLKnown = CAPS.cpuLL.min != null;
    const cpuBKnown = CAPS.cpuB.min != null;
    const gpuKnown = CAPS.gpuFreq.min != null && CAPS.gpuVolt.min != null;

    if (cpuLLKnown || cpuBKnown) {
      let cpuLLVal = cpuLLKnown ? CAPS.cpuLL.min : 0;
      let cpuBVal = cpuBKnown ? CAPS.cpuB.min : 0;
      if (appliedCpu) {
        cpuLLVal = appliedCpu.ll;
        cpuBVal = appliedCpu.b;
      } else {
        if (cLL != null && Number(cLL) > 0) cpuLLVal = khzToMhz(Number(cLL));
        if (cB != null && Number(cB) > 0) cpuBVal = khzToMhz(Number(cB));
      }
      if (cpuLLKnown) {
        cpuLLVal = Math.max(CAPS.cpuLL.min, Math.min(CAPS.cpuLL.max, cpuLLVal));
        els.cpuLL.value = cpuLLVal; els.cpuLLSlider.value = cpuLLVal;
        wirePair('cpuLL', els.cpuLLSlider, els.cpuLL, els.cpuLLOut);
      }
      if (cpuBKnown) {
        cpuBVal = Math.max(CAPS.cpuB.min, Math.min(CAPS.cpuB.max, cpuBVal));
        els.cpuB.value = cpuBVal; els.cpuBSlider.value = cpuBVal;
        wirePair('cpuB', els.cpuBSlider, els.cpuB, els.cpuBOut);
      }
    }


    let appliedGpu = null;
    if (gResult) {
      const parsed = parseGpuResult(gResult);
      if (parsed) appliedGpu = parsed;
    }
    if (gpuKnown) {
      let gpuFreqVal = CAPS.gpuFreq.min;
      let gpuVoltVal = CAPS.gpuVolt.min;
      let gpuVsramVal = CAPS.gpuVolt.min;
      if (appliedGpu && appliedGpu.enabled) {
        if (appliedGpu.freq) gpuFreqVal = appliedGpu.freq;
        if (appliedGpu.volt) gpuVoltVal = appliedGpu.volt;
        gpuVsramVal = gpuVoltVal;
      } else if (appliedGpu && !appliedGpu.enabled) {
        gpuFreqVal = 0;
        gpuVoltVal = 0;
        gpuVsramVal = 0;
      } else {
        if (gFreq != null && Number(gFreq) > 0) gpuFreqVal = khzToMhz(Number(gFreq));
        if (gVolt != null && Number(gVolt) > 0) gpuVoltVal = rawToMv(Number(gVolt));
        gpuVsramVal = gpuVoltVal;
      }
      gpuFreqVal = Math.max(CAPS.gpuFreq.min, Math.min(CAPS.gpuFreq.max, gpuFreqVal));
      gpuVoltVal = Math.max(CAPS.gpuVolt.min, Math.min(CAPS.gpuVolt.max, gpuVoltVal));
      gpuVsramVal = Math.max(CAPS.gpuVolt.min, Math.min(CAPS.gpuVolt.max, gpuVsramVal));
      els.gpuFreq.value = gpuFreqVal; els.gpuFreqSlider.value = gpuFreqVal;
      els.gpuVolt.value = gpuVoltVal; els.gpuVoltSlider.value = gpuVoltVal;
      gpuVsramVal = gpuVoltVal;
      els.gpuVsram.value = gpuVsramVal;
      wirePair('gpuFreq', els.gpuFreqSlider, els.gpuFreq, els.gpuFreqOut);
      wirePair('gpuVolt', els.gpuVoltSlider, els.gpuVolt, els.gpuVoltOut, 2);
      syncGpuVsram();
    }

    // Ground-truth activity check: use the module's own raw target params
    // (and gpu_oc_result's enabled flag) instead of comparing scaled values
    // against CAPS.min. CAPS.min can be wrong/collapsed if the detection
    // source was already patched to report an OC value as "stock" -- that
    // must never be able to flip the status badge to the wrong state.
    cpuOcActive = (cLL != null && Number(cLL) > 0) || (cB != null && Number(cB) > 0);
    gpuOcActive = !!(appliedGpu && appliedGpu.enabled) ||
      ((gFreq != null && Number(gFreq) > 0) || (gVolt != null && Number(gVolt) > 0));
    if (cpuOcActive || gpuOcActive) {
      els.statusDot.className = 'status-dot warn';
      els.statusText.textContent = 'module: loaded · OC active';
    }
    updateHomeStatus();
    refreshHomeLive();
  }








  function syncSelectTrigger(selectEl) {
    const trig = document.querySelector(`.select-trigger[data-for="${selectEl.id}"]`);
    if (!trig) return;
    const valEl = trig.querySelector('.select-trigger-value');
    const opt = selectEl.options[selectEl.selectedIndex];
    if (valEl) valEl.textContent = opt ? opt.textContent : '—';
  }

  function initPickerSheets() {
    const overlay = document.getElementById('pickerOverlay');
    const backdrop = document.getElementById('pickerBackdrop');
    const titleEl = document.getElementById('pickerTitle');
    const listEl = document.getElementById('pickerList');
    const cancelBtn = document.getElementById('pickerCancel');
    if (!overlay) return;

    let closeTimer = null;

    function labelFor(selectEl) {
      const lbl = document.querySelector(`label[for="${selectEl.id}"]`);
      return lbl ? lbl.textContent : '';
    }

    function buildList(selectEl) {
      const frag = document.createDocumentFragment();
      const opts = selectEl.options;

      for (let i = 0; i < opts.length; i++) {
        const opt = opts[i];
        const row = document.createElement('button');
        row.type = 'button';
        row.className = 'picker-row' + (opt.selected ? ' is-selected' : '');
        row.setAttribute('role', 'option');
        row.setAttribute('aria-selected', opt.selected ? 'true' : 'false');

        const label = document.createElement('span');
        label.textContent = opt.textContent;
        row.appendChild(label);

        if (opt.selected) {
          row.insertAdjacentHTML('beforeend',
            '<svg class="picker-check" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.6" stroke-linecap="round" stroke-linejoin="round"><polyline points="20 6 9 17 4 12"/></svg>');
        }

        row.addEventListener('click', () => {
          if (selectEl.selectedIndex !== i) {
            selectEl.selectedIndex = i;
            selectEl.dispatchEvent(new Event('change', { bubbles: true }));
          }
          closeSheet();
        });
        frag.appendChild(row);
      }

      listEl.replaceChildren(frag);
    }

    function openSheet(selectEl) {
      if (!selectEl.options.length) return;
      clearTimeout(closeTimer);
      titleEl.textContent = labelFor(selectEl);
      buildList(selectEl);
      overlay.hidden = false;
      requestAnimationFrame(() => overlay.classList.add('open'));
    }

    function closeSheet() {
      overlay.classList.remove('open');
      closeTimer = setTimeout(() => { overlay.hidden = true; }, 320);
    }

    document.querySelectorAll('.select-trigger').forEach(trig => {
      trig.addEventListener('click', () => {
        const sel = document.getElementById(trig.dataset.for);
        if (sel) openSheet(sel);
      });
    });

    backdrop.addEventListener('click', closeSheet);
    cancelBtn.addEventListener('click', closeSheet);
  }
  initPickerSheets();

  init();
})();
