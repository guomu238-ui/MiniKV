(() => {
  "use strict";

  const SVG_NS = "http://www.w3.org/2000/svg";
  const state = {
    report: null,
    history: [],
    latencyScale: "linear",
    sourceLabel: "等待数据",
  };

  const els = {
    engineName: document.getElementById("engineName"),
    dataSourceBadge: document.getElementById("dataSourceBadge"),
    gateBadge: document.getElementById("gateBadge"),
    gateLabel: document.getElementById("gateLabel"),
    themeToggle: document.getElementById("themeToggle"),
    themeToggleLabel: document.getElementById("themeToggleLabel"),
    metaRunId: document.getElementById("metaRunId"),
    metaPlatform: document.getElementById("metaPlatform"),
    metaStartedAt: document.getElementById("metaStartedAt"),
    metaDuration: document.getElementById("metaDuration"),
    metaMemtable: document.getElementById("metaMemtable"),
    metaBloomBits: document.getElementById("metaBloomBits"),
    emptyState: document.getElementById("emptyState"),
    emptyMessage: document.getElementById("emptyMessage"),
    dashboardMain: document.getElementById("dashboardMain"),
    kpiSeqWrite: document.getElementById("kpiSeqWrite"),
    kpiSeqWriteSub: document.getElementById("kpiSeqWriteSub"),
    kpiRandRead: document.getElementById("kpiRandRead"),
    kpiRandReadSub: document.getElementById("kpiRandReadSub"),
    kpiBloomReduction: document.getElementById("kpiBloomReduction"),
    kpiBloomSub: document.getElementById("kpiBloomSub"),
    kpiCompaction: document.getElementById("kpiCompaction"),
    kpiCompactionSub: document.getElementById("kpiCompactionSub"),
    throughputChartWrap: document.getElementById("throughputChartWrap"),
    latencyChartWrap: document.getElementById("latencyChartWrap"),
    scaleLinearBtn: document.getElementById("scaleLinearBtn"),
    scaleLogBtn: document.getElementById("scaleLogBtn"),
    benchmarkTableBody: document.getElementById("benchmarkTableBody"),
    bloomSummaryDesc: document.getElementById("bloomSummaryDesc"),
    bloomSpeedupPill: document.getElementById("bloomSpeedupPill"),
    bloomCompareChart: document.getElementById("bloomCompareChart"),
    bloomOffReads: document.getElementById("bloomOffReads"),
    bloomOffOps: document.getElementById("bloomOffOps"),
    bloomOffAvg: document.getElementById("bloomOffAvg"),
    bloomOnReads: document.getElementById("bloomOnReads"),
    bloomOnOps: document.getElementById("bloomOnOps"),
    bloomOnAvg: document.getElementById("bloomOnAvg"),
    bloomFpr: document.getElementById("bloomFpr"),
    compactionPctPill: document.getElementById("compactionPctPill"),
    compactionVisual: document.getElementById("compactionVisual"),
    compKeysWritten: document.getElementById("compKeysWritten"),
    compLiveKeys: document.getElementById("compLiveKeys"),
    compDeletedKeys: document.getElementById("compDeletedKeys"),
    compFileDelta: document.getElementById("compFileDelta"),
    crashSealPill: document.getElementById("crashSealPill"),
    crashRingWrap: document.getElementById("crashRingWrap"),
    crashChecklist: document.getElementById("crashChecklist"),
    historyCountPill: document.getElementById("historyCountPill"),
    historyChartWrap: document.getElementById("historyChartWrap"),
    historyTableBody: document.getElementById("historyTableBody"),
    tooltip: document.getElementById("svgTooltip"),
  };

  function safeNumber(v, fallback = 0) {
    const n = Number(v);
    return Number.isFinite(n) ? n : fallback;
  }

  function formatInt(n) {
    return Math.round(safeNumber(n)).toLocaleString("en-US");
  }

  function formatOps(n) {
    const val = safeNumber(n);
    if (val >= 1_000_000) return `${(val / 1_000_000).toFixed(2)}M ops/s`;
    if (val >= 10_000) return `${(val / 1_000).toFixed(1)}k ops/s`;
    return `${val.toFixed(1)} ops/s`;
  }

  function formatOpsShort(n) {
    const val = safeNumber(n);
    if (val >= 1_000_000) return `${(val / 1_000_000).toFixed(2)}M`;
    if (val >= 1_000) return `${(val / 1_000).toFixed(1)}k`;
    return `${Math.round(val)}`;
  }

  function formatBytes(bytes) {
    const b = safeNumber(bytes);
    if (b >= 1024 * 1024) return `${(b / (1024 * 1024)).toFixed(2)} MB`;
    if (b >= 1024) return `${(b / 1024).toFixed(1)} KB`;
    return `${Math.round(b)} B`;
  }

  function formatUs(us) {
    const val = safeNumber(us);
    return val >= 100 ? `${val.toFixed(1)} μs` : `${val.toFixed(2)} μs`;
  }

  function formatTime(iso) {
    if (typeof iso !== "string" || !iso) return "--";
    return iso.replace("T", " ").replace(/\+08:00$/, " +08");
  }

  function clearEl(node) {
    while (node.firstChild) {
      node.removeChild(node.firstChild);
    }
  }

  function svgEl(tag, attrs = {}, text = null) {
    const el = document.createElementNS(SVG_NS, tag);
    for (const [k, v] of Object.entries(attrs)) {
      el.setAttribute(k, String(v));
    }
    if (text !== null) {
      el.textContent = String(text);
    }
    return el;
  }

  function bindTooltip(el, text) {
    el.classList.add("svg-interactive");
    el.addEventListener("mouseenter", (ev) => {
      els.tooltip.textContent = text;
      els.tooltip.classList.remove("hidden");
      positionTooltip(ev);
    });
    el.addEventListener("mousemove", positionTooltip);
    el.addEventListener("mouseleave", () => {
      els.tooltip.classList.add("hidden");
    });
  }

  function positionTooltip(ev) {
    const pad = 14;
    const vw = window.innerWidth;
    const vh = window.innerHeight;
    const rect = els.tooltip.getBoundingClientRect();
    let x = ev.clientX + pad;
    let y = ev.clientY + pad;
    if (x + rect.width > vw - 10) x = ev.clientX - rect.width - pad;
    if (y + rect.height > vh - 10) y = ev.clientY - rect.height - pad;
    els.tooltip.style.left = `${Math.max(8, x)}px`;
    els.tooltip.style.top = `${Math.max(8, y)}px`;
  }

  function initTheme() {
    let saved = "dark";
    try {
      const stored = window.localStorage.getItem("minikv_dashboard_theme");
      if (stored === "light" || stored === "dark") saved = stored;
    } catch (_) {
      // Ignore storage restrictions under file://
    }
    applyTheme(saved);
    els.themeToggle.addEventListener("click", () => {
      const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
      applyTheme(next);
      try {
        window.localStorage.setItem("minikv_dashboard_theme", next);
      } catch (_) {}
      if (state.report) {
        renderAll();
      }
    });
  }

  function applyTheme(theme) {
    document.documentElement.setAttribute("data-theme", theme);
    els.themeToggleLabel.textContent = theme === "dark" ? "浅色模式" : "深色模式";
  }

  function cssVar(name) {
    return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  }

  async function loadBenchmarkData() {
    const isFileProtocol = window.location.protocol === "file:";
    if (!isFileProtocol) {
      try {
        const [repRes, histRes] = await Promise.all([
          fetch("./data/report.json", { cache: "no-store" }),
          fetch("./data/history.json", { cache: "no-store" }).catch(() => null),
        ]);
        if (repRes && repRes.ok) {
          const report = await repRes.json();
          let history = [];
          if (histRes && histRes.ok) {
            const parsedHist = await histRes.json();
            if (Array.isArray(parsedHist)) history = parsedHist;
          }
          state.report = report;
          state.history = history;
          state.sourceLabel = "Live JSON";
          return true;
        }
      } catch (_) {
        // Fallback to offline bundle.js below
      }
    }

    if (window.__MINIKV_DATA__ && window.__MINIKV_DATA__.report) {
      state.report = window.__MINIKV_DATA__.report;
      state.history = Array.isArray(window.__MINIKV_DATA__.history)
        ? window.__MINIKV_DATA__.history
        : [];
      state.sourceLabel = isFileProtocol ? "Offline Bundle" : "Bundle Fallback";
      return true;
    }

    return false;
  }

  function renderHeaderAndMeta(report) {
    const meta = report.meta || {};
    const gatePassed = Boolean(report.gate && report.gate.all_checks_passed);

    els.engineName.textContent = meta.engine || "MiniKV C++20 (LSM-Tree)";
    els.dataSourceBadge.textContent = state.sourceLabel;

    els.gateBadge.setAttribute("data-state", gatePassed ? "pass" : "fail");
    els.gateLabel.textContent = gatePassed ? "ALL CHECKS PASSED" : "GATE FAILED";

    els.metaRunId.textContent = meta.run_id || "--";
    els.metaPlatform.textContent = meta.platform || "--";
    els.metaStartedAt.textContent = formatTime(meta.started_at);
    els.metaDuration.textContent = `${safeNumber(meta.duration_sec).toFixed(2)} s`;
    els.metaMemtable.textContent = `${safeNumber(meta.memtable_limit_mb, 4)} MB`;
    els.metaBloomBits.textContent = `${safeNumber(meta.bloom_bits_per_key, 10)} bits/key`;
  }

  function renderKpis(report) {
    const benches = Array.isArray(report.benchmarks) ? report.benchmarks : [];
    const byName = new Map(benches.map((b) => [b.name, b]));
    const seq = byName.get("seq_write");
    const rread = byName.get("rand_read_hit");
    const bloom = report.bloom_comparison || {};
    const comp = report.compaction_effect || {};

    if (seq) {
      els.kpiSeqWrite.textContent = formatOps(seq.ops_per_sec);
      els.kpiSeqWriteSub.textContent = `Avg ${formatUs(seq.avg_us)} · P99 ${formatUs(seq.p99_us)}`;
    }
    if (rread) {
      els.kpiRandRead.textContent = formatOps(rread.ops_per_sec);
      els.kpiRandReadSub.textContent = `Avg ${formatUs(rread.avg_us)} · P99 ${formatUs(rread.p99_us)}`;
    }

    const offReads = safeNumber(bloom.without_bloom && bloom.without_bloom.disk_block_reads);
    const onReads = safeNumber(bloom.with_bloom && bloom.with_bloom.disk_block_reads);
    const offOps = safeNumber(bloom.without_bloom && bloom.without_bloom.ops_per_sec);
    const onOps = safeNumber(bloom.with_bloom && bloom.with_bloom.ops_per_sec);
    const reductionPct = offReads > 0 ? ((offReads - onReads) / offReads) * 100 : 0;
    const speedup = offOps > 0 ? onOps / offOps : 0;

    els.kpiBloomReduction.textContent = `${reductionPct.toFixed(2)}%`;
    els.kpiBloomSub.textContent = `磁盘块读 ${formatInt(offReads)} → ${formatInt(onReads)} · 吞吐 ${speedup.toFixed(1)}×`;

    const pct = safeNumber(comp.space_reclaimed_pct);
    els.kpiCompaction.textContent = `${pct.toFixed(2)}%`;
    els.kpiCompactionSub.textContent = `SSTable ${formatInt(comp.before_sst_files)} → ${formatInt(comp.after_sst_files)} 个 · ${formatBytes(comp.before_bytes)} → ${formatBytes(comp.after_bytes)}`;
  }

  function renderThroughputChart(benchmarks) {
    clearEl(els.throughputChartWrap);
    const W = 560;
    const H = 264;
    const pad = { top: 24, right: 20, bottom: 52, left: 56 };
    const plotW = W - pad.left - pad.right;
    const plotH = H - pad.top - pad.bottom;

    const maxOps = Math.max(1, ...benchmarks.map((b) => safeNumber(b.ops_per_sec))) * 1.15;
    const colors = [
      cssVar("--accent-cyan"),
      cssVar("--accent-blue"),
      cssVar("--accent-emerald"),
      cssVar("--accent-indigo"),
    ];
    const gridColor = cssVar("--chart-grid");
    const axisColor = cssVar("--chart-axis");
    const textSec = cssVar("--text-secondary");
    const textMain = cssVar("--text");

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "核心读写吞吐柱状图" });

    // Gridlines
    const ticks = 4;
    for (let i = 0; i <= ticks; i++) {
      const ratio = i / ticks;
      const y = pad.top + plotH * (1 - ratio);
      svg.appendChild(svgEl("line", {
        x1: pad.left,
        x2: pad.left + plotW,
        y1: y,
        y2: y,
        stroke: i === 0 ? axisColor : gridColor,
        "stroke-width": 1,
      }));
      svg.appendChild(svgEl("text", {
        x: pad.left - 8,
        y: y + 4,
        "text-anchor": "end",
        fill: textSec,
        "font-size": 11,
        "font-family": "var(--font-mono)",
      }, formatOpsShort(maxOps * ratio)));
    }

    const slotW = plotW / Math.max(1, benchmarks.length);
    const barW = Math.min(62, slotW * 0.56);

    benchmarks.forEach((b, idx) => {
      const ops = safeNumber(b.ops_per_sec);
      const h = Math.max(2, (ops / maxOps) * plotH);
      const x = pad.left + idx * slotW + (slotW - barW) / 2;
      const y = pad.top + plotH - h;
      const color = colors[idx % colors.length];

      const rect = svgEl("rect", {
        x,
        y,
        width: barW,
        height: h,
        rx: 6,
        fill: color,
        opacity: 0.9,
      });
      bindTooltip(
        rect,
        `${b.label || b.name}\n吞吐: ${formatInt(ops)} ops/s\n总操作: ${formatInt(b.ops)}\nAvg: ${formatUs(b.avg_us)} | P99: ${formatUs(b.p99_us)}`
      );
      svg.appendChild(rect);

      svg.appendChild(svgEl("text", {
        x: x + barW / 2,
        y: y - 7,
        "text-anchor": "middle",
        fill: textMain,
        "font-size": 11,
        "font-weight": 700,
        "font-family": "var(--font-mono)",
      }, formatOpsShort(ops)));

      svg.appendChild(svgEl("text", {
        x: x + barW / 2,
        y: pad.top + plotH + 20,
        "text-anchor": "middle",
        fill: textSec,
        "font-size": 11,
      }, b.label || b.name));

      svg.appendChild(svgEl("text", {
        x: x + barW / 2,
        y: pad.top + plotH + 36,
        "text-anchor": "middle",
        fill: cssVar("--text-muted"),
        "font-size": 10,
        "font-family": "var(--font-mono)",
      }, `${formatInt(b.ops)} ops`));
    });

    els.throughputChartWrap.appendChild(svg);
  }

  function renderLatencyChart(benchmarks) {
    clearEl(els.latencyChartWrap);
    const W = 560;
    const H = 264;
    const pad = { top: 30, right: 16, bottom: 52, left: 54 };
    const plotW = W - pad.left - pad.right;
    const plotH = H - pad.top - pad.bottom;

    const series = [
      { key: "p50_us", label: "P50", color: cssVar("--accent-emerald") },
      { key: "p95_us", label: "P95", color: cssVar("--accent-amber") },
      { key: "p99_us", label: "P99", color: cssVar("--accent-rose") },
    ];

    const allVals = benchmarks.flatMap((b) => series.map((s) => Math.max(0.1, safeNumber(b[s.key], 0.1))));
    const maxRaw = Math.max(1, ...allVals) * 1.18;
    const isLog = state.latencyScale === "log";
    const logCeiling = maxRaw <= 10 ? 10 : maxRaw <= 50 ? 50 : maxRaw <= 200 ? 200 : maxRaw <= 500 ? 500 : maxRaw <= 2000 ? 2000 : maxRaw * 1.3;
    const logMax = Math.log10(logCeiling);
    const logMin = Math.log10(0.5);

    const mapY = (val) => {
      if (isLog) {
        const clamped = Math.max(0.5, val);
        const ratio = (Math.log10(clamped) - logMin) / Math.max(0.1, logMax - logMin);
        return pad.top + plotH * (1 - Math.max(0, Math.min(1, ratio)));
      }
      return pad.top + plotH * (1 - Math.max(0, Math.min(1, val / maxRaw)));
    };

    const gridColor = cssVar("--chart-grid");
    const axisColor = cssVar("--chart-axis");
    const textSec = cssVar("--text-secondary");

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "尾延迟分组柱状图" });

    // Legend
    series.forEach((s, i) => {
      const lx = pad.left + i * 74;
      svg.appendChild(svgEl("rect", { x: lx, y: 8, width: 10, height: 10, rx: 3, fill: s.color }));
      svg.appendChild(svgEl("text", {
        x: lx + 15,
        y: 17,
        fill: textSec,
        "font-size": 11,
        "font-family": "var(--font-mono)",
      }, s.label));
    });

    // Gridlines
    const tickValues = isLog
      ? [1, 5, 20, 100, 500, 2000, 10000].filter((v) => v <= logCeiling)
      : [0, 0.25, 0.5, 0.75, 1].map((r) => maxRaw * r);

    svg.appendChild(svgEl("line", {
      x1: pad.left,
      x2: pad.left + plotW,
      y1: pad.top + plotH,
      y2: pad.top + plotH,
      stroke: axisColor,
      "stroke-width": 1,
    }));

    tickValues.forEach((val) => {
      const y = mapY(val);
      if (y < pad.top - 2 || y > pad.top + plotH + 2) return;
      svg.appendChild(svgEl("line", {
        x1: pad.left,
        x2: pad.left + plotW,
        y1: y,
        y2: y,
        stroke: gridColor,
        "stroke-width": 1,
      }));
      svg.appendChild(svgEl("text", {
        x: pad.left - 8,
        y: y + 4,
        "text-anchor": "end",
        fill: textSec,
        "font-size": 10.5,
        "font-family": "var(--font-mono)",
      }, val >= 10 ? `${Math.round(val)}μs` : `${val.toFixed(1)}μs`));
    });

    const groupW = plotW / Math.max(1, benchmarks.length);
    const barGap = 4;
    const barW = Math.min(20, (groupW * 0.68 - barGap * 2) / 3);
    const totalGroupBarW = barW * 3 + barGap * 2;

    benchmarks.forEach((b, idx) => {
      const gx = pad.left + idx * groupW + (groupW - totalGroupBarW) / 2;
      series.forEach((s, si) => {
        const val = safeNumber(b[s.key]);
        const y = mapY(val);
        const h = Math.max(2, pad.top + plotH - y);
        const x = gx + si * (barW + barGap);
        const rect = svgEl("rect", {
          x,
          y,
          width: barW,
          height: h,
          rx: 4,
          fill: s.color,
          opacity: 0.9,
        });
        bindTooltip(
          rect,
          `${b.label || b.name} · ${s.label}\n延迟: ${formatUs(val)}\nAvg: ${formatUs(b.avg_us)}`
        );
        svg.appendChild(rect);
      });

      svg.appendChild(svgEl("text", {
        x: gx + totalGroupBarW / 2,
        y: pad.top + plotH + 20,
        "text-anchor": "middle",
        fill: textSec,
        "font-size": 11,
      }, b.label || b.name));

      svg.appendChild(svgEl("text", {
        x: gx + totalGroupBarW / 2,
        y: pad.top + plotH + 36,
        "text-anchor": "middle",
        fill: cssVar("--text-muted"),
        "font-size": 10,
        "font-family": "var(--font-mono)",
      }, `P99 ${formatUs(b.p99_us)}`));
    });

    els.latencyChartWrap.appendChild(svg);
  }

  function renderBenchmarkTable(benchmarks) {
    clearEl(els.benchmarkTableBody);
    benchmarks.forEach((b) => {
      const tr = document.createElement("tr");
      const cells = [
        { text: b.label || b.name, cls: "" },
        { text: b.name || "--", cls: "code-cell" },
        { text: formatInt(b.ops), cls: "num" },
        { text: formatInt(b.ops_per_sec), cls: "num" },
        { text: safeNumber(b.avg_us).toFixed(2), cls: "num" },
        { text: safeNumber(b.p50_us).toFixed(2), cls: "num" },
        { text: safeNumber(b.p95_us).toFixed(2), cls: "num" },
        { text: safeNumber(b.p99_us).toFixed(2), cls: "num" },
      ];
      cells.forEach((c) => {
        const td = document.createElement("td");
        if (c.cls) td.className = c.cls;
        td.textContent = c.text;
        tr.appendChild(td);
      });
      els.benchmarkTableBody.appendChild(tr);
    });
  }

  function renderBloomComparison(bloom) {
    const lookupCount = safeNumber(bloom.lookup_count);
    const off = bloom.without_bloom || {};
    const on = bloom.with_bloom || {};

    const offReads = safeNumber(off.disk_block_reads);
    const onReads = safeNumber(on.disk_block_reads);
    const offOps = safeNumber(off.ops_per_sec);
    const onOps = safeNumber(on.ops_per_sec);
    const fpr = safeNumber(on.false_positive_rate);

    const speedup = offOps > 0 ? onOps / offOps : 0;
    const ioDrop = offReads > 0 ? ((offReads - onReads) / offReads) * 100 : 0;

    els.bloomSummaryDesc.textContent = `对同一批 ${formatInt(lookupCount)} 个位于表键区间内且不存在的 Key 执行对照查空实验`;
    els.bloomSpeedupPill.textContent = `${speedup.toFixed(1)}× 吞吐加速 · IO -${ioDrop.toFixed(2)}%`;

    els.bloomOffReads.textContent = `${formatInt(offReads)} blocks`;
    els.bloomOffOps.textContent = formatOps(offOps);
    els.bloomOffAvg.textContent = formatUs(off.avg_us);

    els.bloomOnReads.textContent = `${formatInt(onReads)} blocks`;
    els.bloomOnOps.textContent = formatOps(onOps);
    els.bloomOnAvg.textContent = formatUs(on.avg_us);
    els.bloomFpr.textContent = `${(fpr * 100).toFixed(2)}%`;

    clearEl(els.bloomCompareChart);
    const W = 600;
    const H = 190;
    const barLeft = 96;
    const barMaxW = 264;
    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "Bloom Filter 磁盘块读取与吞吐对比图" });

    const textMain = cssVar("--text");
    const textSec = cssVar("--text-secondary");
    const subtle = cssVar("--bg-subtle");
    const rose = cssVar("--accent-rose");
    const emerald = cssVar("--accent-emerald");
    const cyan = cssVar("--accent-cyan");

    const maxReads = Math.max(1, offReads, onReads);
    const maxOpsVal = Math.max(1, offOps, onOps);

    const rows = [
      { section: "无效磁盘块读取（越低越好）", yTitle: 18, items: [
        { label: "关闭 Bloom", val: offReads, max: maxReads, color: rose, text: `${formatInt(offReads)} 次` },
        { label: "开启 Bloom", val: onReads, max: maxReads, color: emerald, text: `${formatInt(onReads)} 次 (-${ioDrop.toFixed(1)}%)` },
      ]},
      { section: "查空吞吐对比（越高越好）", yTitle: 112, items: [
        { label: "关闭 Bloom", val: offOps, max: maxOpsVal, color: cssVar("--text-muted"), text: formatOps(offOps) },
        { label: "开启 Bloom", val: onOps, max: maxOpsVal, color: cyan, text: `${formatOps(onOps)} (${speedup.toFixed(1)}×)` },
      ]},
    ];

    rows.forEach((group) => {
      svg.appendChild(svgEl("text", {
        x: 0,
        y: group.yTitle,
        fill: textSec,
        "font-size": 12,
        "font-weight": 600,
      }, group.section));

      group.items.forEach((item, idx) => {
        const y = group.yTitle + 14 + idx * 32;
        svg.appendChild(svgEl("text", {
          x: 0,
          y: y + 15,
          fill: textMain,
          "font-size": 12,
        }, item.label));

        svg.appendChild(svgEl("rect", {
          x: barLeft,
          y,
          width: barMaxW,
          height: 20,
          rx: 6,
          fill: subtle,
        }));

        const fillW = Math.max(4, (item.val / item.max) * barMaxW);
        const bar = svgEl("rect", {
          x: barLeft,
          y,
          width: fillW,
          height: 20,
          rx: 6,
          fill: item.color,
        });
        bindTooltip(bar, `${group.section}\n${item.label}: ${item.text}`);
        svg.appendChild(bar);

        svg.appendChild(svgEl("text", {
          x: barLeft + barMaxW + 10,
          y: y + 14,
          fill: textMain,
          "font-size": 11.5,
          "font-weight": 700,
          "font-family": "var(--font-mono)",
        }, item.text));
      });
    });

    els.bloomCompareChart.appendChild(svg);
  }

  function renderCompaction(comp) {
    const beforeBytes = safeNumber(comp.before_bytes);
    const afterBytes = safeNumber(comp.after_bytes);
    const pct = safeNumber(comp.space_reclaimed_pct);
    const beforeFiles = safeNumber(comp.before_sst_files);
    const afterFiles = safeNumber(comp.after_sst_files);

    els.compactionPctPill.textContent = `-${pct.toFixed(2)}% 空间回收`;
    els.compKeysWritten.textContent = `${formatInt(comp.keys_written)} ops`;
    els.compLiveKeys.textContent = `${formatInt(comp.unique_live_keys)} keys`;
    els.compDeletedKeys.textContent = `${formatInt(comp.deleted_keys)} tombstones`;
    els.compFileDelta.textContent = `${formatInt(beforeFiles)} → ${formatInt(afterFiles)} SSTables`;

    clearEl(els.compactionVisual);
    const W = 500;
    const H = 136;
    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "Compaction 前后磁盘空间对比" });
    const barLeft = 92;
    const barMaxW = 310;
    const maxB = Math.max(1, beforeBytes, afterBytes);

    const bars = [
      { label: "压缩前 L0", bytes: beforeBytes, files: beforeFiles, color: cssVar("--accent-amber"), y: 14 },
      { label: "压缩后 L1", bytes: afterBytes, files: afterFiles, color: cssVar("--accent-emerald"), y: 74 },
    ];

    bars.forEach((row) => {
      svg.appendChild(svgEl("text", {
        x: 2,
        y: row.y + 18,
        fill: cssVar("--text"),
        "font-size": 12.5,
        "font-weight": 600,
      }, row.label));

      svg.appendChild(svgEl("rect", {
        x: barLeft,
        y: row.y,
        width: barMaxW,
        height: 28,
        rx: 7,
        fill: cssVar("--bg-subtle"),
      }));

      const w = Math.max(6, (row.bytes / maxB) * barMaxW);
      const fill = svgEl("rect", {
        x: barLeft,
        y: row.y,
        width: w,
        height: 28,
        rx: 7,
        fill: row.color,
      });
      bindTooltip(fill, `${row.label}\n磁盘占用: ${formatBytes(row.bytes)} (${formatInt(row.bytes)} B)\nSSTable 数量: ${formatInt(row.files)}`);
      svg.appendChild(fill);

      svg.appendChild(svgEl("text", {
        x: barLeft + barMaxW + 10,
        y: row.y + 19,
        fill: cssVar("--text"),
        "font-size": 12,
        "font-weight": 700,
        "font-family": "var(--font-mono)",
      }, formatBytes(row.bytes)));

      // Small SSTable file squares preview (capped at 16 visual tiles)
      const tiles = Math.min(16, Math.max(0, Math.round(row.files)));
      for (let i = 0; i < tiles; i++) {
        svg.appendChild(svgEl("rect", {
          x: barLeft + i * 14,
          y: row.y + 34,
          width: 10,
          height: 8,
          rx: 2,
          fill: row.color,
          opacity: 0.72,
        }));
      }
      if (row.files > 16) {
        svg.appendChild(svgEl("text", {
          x: barLeft + 16 * 14 + 4,
          y: row.y + 42,
          fill: cssVar("--text-muted"),
          "font-size": 10,
          "font-family": "var(--font-mono)",
        }, `+${Math.round(row.files - 16)} files`));
      }
    });

    els.compactionVisual.appendChild(svg);
  }

  function renderCrashRecovery(crash) {
    const committed = safeNumber(crash.committed_keys);
    const recovered = safeNumber(crash.recovered_keys);
    const tailOk = Boolean(crash.corrupted_tail_handled);
    const zeroLoss = Boolean(crash.zero_data_loss) && committed > 0 && recovered === committed;
    const ratio = committed > 0 ? Math.min(1, recovered / committed) : 0;

    els.crashSealPill.textContent = zeroLoss ? "ZERO DATA LOSS" : "DATA LOSS DETECTED";
    els.crashSealPill.className = `highlight-pill ${zeroLoss ? "pill-emerald" : "pill-rose"}`;

    clearEl(els.crashRingWrap);
    const size = 152;
    const cx = size / 2;
    const cy = size / 2;
    const r = 58;
    const circ = 2 * Math.PI * r;
    const svg = svgEl("svg", { viewBox: `0 0 ${size} ${size}`, width: size, height: size, role: "img", "aria-label": "崩溃恢复完整性环形图" });

    svg.appendChild(svgEl("circle", {
      cx,
      cy,
      r,
      fill: "none",
      stroke: cssVar("--bg-subtle"),
      "stroke-width": 12,
    }));

    svg.appendChild(svgEl("circle", {
      cx,
      cy,
      r,
      fill: "none",
      stroke: zeroLoss ? cssVar("--accent-emerald") : cssVar("--accent-rose"),
      "stroke-width": 12,
      "stroke-linecap": "round",
      "stroke-dasharray": `${circ * ratio} ${circ}`,
      transform: `rotate(-90 ${cx} ${cy})`,
    }));

    svg.appendChild(svgEl("text", {
      x: cx,
      y: cy - 2,
      "text-anchor": "middle",
      fill: cssVar("--text"),
      "font-size": 21,
      "font-weight": 700,
      "font-family": "var(--font-mono)",
    }, `${(ratio * 100).toFixed(1)}%`));

    svg.appendChild(svgEl("text", {
      x: cx,
      y: cy + 18,
      "text-anchor": "middle",
      fill: cssVar("--text-secondary"),
      "font-size": 11,
      "font-family": "var(--font-mono)",
    }, `${formatInt(recovered)} / ${formatInt(committed)}`));

    els.crashRingWrap.appendChild(svg);

    clearEl(els.crashChecklist);
    const items = [
      { label: "已提交 Key 强杀恢复", value: `${formatInt(recovered)} / ${formatInt(committed)}`, ok: zeroLoss },
      { label: "WAL 尾部半写损坏截断", value: tailOk ? "HANDLED (CRC32)" : "NOT VERIFIED", ok: tailOk },
      { label: "数据一致性门禁结论", value: zeroLoss ? "100% PASS" : "FAIL", ok: zeroLoss },
    ];

    items.forEach((it) => {
      const row = document.createElement("div");
      row.className = "check-row";
      const lbl = document.createElement("span");
      lbl.className = "check-label";
      lbl.textContent = it.label;
      const val = document.createElement("span");
      val.className = `check-status ${it.ok ? "status-ok" : "status-fail"}`;
      val.textContent = it.value;
      row.appendChild(lbl);
      row.appendChild(val);
      els.crashChecklist.appendChild(row);
    });
  }

  function renderHistory(history) {
    els.historyCountPill.textContent = `${history.length} 次记录`;
    clearEl(els.historyChartWrap);
    clearEl(els.historyTableBody);

    if (!history.length) {
      const emptyNote = document.createElement("p");
      emptyNote.className = "panel-desc";
      emptyNote.textContent = "暂无历史趋势记录（执行多次 minikv_bench 后自动累积曲线）。";
      els.historyChartWrap.appendChild(emptyNote);
      return;
    }

    const W = 1100;
    const H = 210;
    const pad = { top: 28, right: 24, bottom: 38, left: 60 };
    const plotW = W - pad.left - pad.right;
    const plotH = H - pad.top - pad.bottom;

    const maxOps = Math.max(
      1,
      ...history.flatMap((h) => [safeNumber(h.seq_write_ops_sec), safeNumber(h.rand_read_ops_sec)])
    ) * 1.15;

    const svg = svgEl("svg", { viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": "历史吞吐趋势图" });
    const cyan = cssVar("--accent-cyan");
    const emerald = cssVar("--accent-emerald");
    const textSec = cssVar("--text-secondary");

    // Legend
    [
      { label: "顺序写 (ops/s)", color: cyan, x: pad.left },
      { label: "随机点查 (ops/s)", color: emerald, x: pad.left + 130 },
    ].forEach((lg) => {
      svg.appendChild(svgEl("rect", { x: lg.x, y: 7, width: 12, height: 4, rx: 2, fill: lg.color }));
      svg.appendChild(svgEl("text", { x: lg.x + 17, y: 13, fill: textSec, "font-size": 11 }, lg.label));
    });

    for (let i = 0; i <= 3; i++) {
      const r = i / 3;
      const y = pad.top + plotH * (1 - r);
      svg.appendChild(svgEl("line", {
        x1: pad.left,
        x2: pad.left + plotW,
        y1: y,
        y2: y,
        stroke: i === 0 ? cssVar("--chart-axis") : cssVar("--chart-grid"),
        "stroke-width": 1,
      }));
      svg.appendChild(svgEl("text", {
        x: pad.left - 8,
        y: y + 4,
        "text-anchor": "end",
        fill: textSec,
        "font-size": 10.5,
        "font-family": "var(--font-mono)",
      }, formatOpsShort(maxOps * r)));
    }

    const xAt = (i) => {
      if (history.length === 1) return pad.left + plotW / 2;
      return pad.left + (i / (history.length - 1)) * plotW;
    };
    const yAt = (v) => pad.top + plotH * (1 - safeNumber(v) / maxOps);

    const drawLine = (key, color, label) => {
      if (history.length > 1) {
        const pts = history.map((h, i) => `${xAt(i).toFixed(1)},${yAt(h[key]).toFixed(1)}`).join(" ");
        svg.appendChild(svgEl("polyline", {
          points: pts,
          fill: "none",
          stroke: color,
          "stroke-width": 2.4,
          "stroke-linejoin": "round",
          "stroke-linecap": "round",
        }));
      }
      history.forEach((h, i) => {
        const dot = svgEl("circle", {
          cx: xAt(i),
          cy: yAt(h[key]),
          r: 4.5,
          fill: color,
          stroke: cssVar("--bg-card"),
          "stroke-width": 2,
        });
        bindTooltip(dot, `${h.run_id || "--"}\n${label}: ${formatInt(h[key])} ops/s\n平台: ${h.platform || "--"}`);
        svg.appendChild(dot);
      });
    };

    drawLine("seq_write_ops_sec", cyan, "顺序写");
    drawLine("rand_read_ops_sec", emerald, "随机点查");

    const step = Math.max(1, Math.ceil(history.length / 8));
    history.forEach((h, i) => {
      if (i % step !== 0 && i !== history.length - 1) return;
      svg.appendChild(svgEl("text", {
        x: xAt(i),
        y: pad.top + plotH + 22,
        "text-anchor": "middle",
        fill: textSec,
        "font-size": 10,
        "font-family": "var(--font-mono)",
      }, (h.run_id || `#${i + 1}`).slice(0, 15)));
    });

    els.historyChartWrap.appendChild(svg);

    // Table newest first
    [...history].reverse().forEach((h) => {
      const tr = document.createElement("tr");
      const cols = [
        { text: h.run_id || "--", cls: "code-cell" },
        { text: h.platform || "--", cls: "" },
        { text: formatTime(h.started_at), cls: "" },
        { text: formatInt(h.seq_write_ops_sec), cls: "num" },
        { text: formatInt(h.rand_read_ops_sec), cls: "num" },
        { text: `${safeNumber(h.bloom_speedup_x).toFixed(2)}×`, cls: "num" },
        { text: `${safeNumber(h.space_reclaimed_pct).toFixed(2)}%`, cls: "num" },
        { text: h.zero_data_loss ? "PASS" : "FAIL", cls: `num ${h.zero_data_loss ? "status-ok" : "status-fail"}` },
      ];
      cols.forEach((c) => {
        const td = document.createElement("td");
        if (c.cls) td.className = c.cls;
        td.textContent = c.text;
        tr.appendChild(td);
      });
      els.historyTableBody.appendChild(tr);
    });
  }

  function renderAll() {
    const report = state.report;
    if (!report) return;
    els.emptyState.classList.add("hidden");
    els.dashboardMain.classList.remove("hidden");

    const benchmarks = Array.isArray(report.benchmarks) ? report.benchmarks : [];
    renderHeaderAndMeta(report);
    renderKpis(report);
    renderThroughputChart(benchmarks);
    renderLatencyChart(benchmarks);
    renderBenchmarkTable(benchmarks);
    renderBloomComparison(report.bloom_comparison || {});
    renderCompaction(report.compaction_effect || {});
    renderCrashRecovery(report.crash_recovery || {});
    renderHistory(state.history);
  }

  function bindControls() {
    const switchScale = (scale) => {
      state.latencyScale = scale;
      els.scaleLinearBtn.classList.toggle("active", scale === "linear");
      els.scaleLogBtn.classList.toggle("active", scale === "log");
      if (state.report && Array.isArray(state.report.benchmarks)) {
        renderLatencyChart(state.report.benchmarks);
      }
    };
    els.scaleLinearBtn.addEventListener("click", () => switchScale("linear"));
    els.scaleLogBtn.addEventListener("click", () => switchScale("log"));
  }

  async function bootstrap() {
    initTheme();
    bindControls();
    const loaded = await loadBenchmarkData();
    if (!loaded) {
      els.emptyState.classList.remove("hidden");
      els.dashboardMain.classList.add("hidden");
      return;
    }
    renderAll();
  }

  bootstrap();
})();
