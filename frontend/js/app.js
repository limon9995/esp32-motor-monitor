"use strict";

// ---------------------------------------------------------------------------
// ESP32 Motor Monitor — local dashboard (WebSocket + REST, no CDN).
// ---------------------------------------------------------------------------

const CONFIG = {
  MAX_POINTS: 120,
  STALE_DEFAULT_MS: 10000,
  STATUS_POLL_MS: 2000,
  AGE_TICK_MS: 500,
  RECONNECT_MIN_MS: 1000,
  RECONNECT_MAX_MS: 15000,
};

const state = {
  ws: null,
  wsConnected: false,
  reconnectDelay: CONFIG.RECONNECT_MIN_MS,
  staleAfterMs: CONFIG.STALE_DEFAULT_MS,
  lastReceivedMs: null,
  lastMeasurement: null,
  historyLoaded: false,

  voltage: [],
  current: [],
  power: [],
  energy: [],
  labels: [],
};

const charts = {};

// --- DOM helpers ------------------------------------------------------------
const $ = (id) => document.getElementById(id);

function log(message, kind = "info") {
  const box = $("errorLogEntries");
  if (!box) return;
  const row = document.createElement("div");
  row.className = `log-entry ${kind === "error" ? "error" : kind === "warn" ? "warn" : kind === "ok" ? "ok" : ""}`;
  row.textContent = `${new Date().toLocaleTimeString()} — ${message}`;
  box.insertBefore(row, box.firstChild);
  while (box.children.length > 40) box.removeChild(box.lastChild);
}

function fmt(value, decimals) {
  if (value === null || value === undefined || !Number.isFinite(value)) return "--";
  return Number(value).toFixed(decimals);
}

function fmtTime(iso) {
  if (!iso) return "—";
  const d = new Date(iso);
  return Number.isNaN(d.getTime()) ? "—" : d.toLocaleString();
}

function fmtAge(ms) {
  if (ms === null || !Number.isFinite(ms) || ms < 0) return "—";
  const s = Math.floor(ms / 1000);
  if (s < 60) return `${s}s ago`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m}m ago`;
  const h = Math.floor(m / 60);
  if (h < 24) return `${h}h ago`;
  return `${Math.floor(h / 24)}d ago`;
}

// --- Charts -----------------------------------------------------------------
function makeChart(canvasId, label, color, fill) {
  const ctx = document.getElementById(canvasId);
  if (!ctx || typeof Chart === "undefined") return null;
  return new Chart(ctx.getContext("2d"), {
    type: "line",
    data: {
      labels: [],
      datasets: [{
        label,
        data: [],
        borderColor: color,
        backgroundColor: fill,
        tension: 0.2,
        fill: true,
        pointRadius: 1.5,
        pointHoverRadius: 4,
        borderWidth: 2,
        spanGaps: false,
      }],
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: { duration: 0 },
      interaction: { mode: "index", intersect: false },
      plugins: { legend: { labels: { color: "#8b8ba3", font: { size: 10 } } } },
      scales: {
        y: {
          beginAtZero: true,  // all four quantities are non-negative by design
          grid: { color: "#26263a" },
          ticks: { color: "#8b8ba3", font: { size: 10 } },
        },
        x: {
          grid: { display: false },
          ticks: { color: "#8b8ba3", font: { size: 10 }, maxTicksLimit: 8, autoSkip: true },
        },
      },
    },
  });
}

function initCharts() {
  if (typeof Chart === "undefined") {
    log("Chart.js failed to load (local vendor file missing) — charts disabled.", "error");
    return;
  }
  charts.voltage = makeChart("voltageChart", "Voltage (V)", "#00d4aa", "#00d4aa22");
  charts.current = makeChart("currentChart", "Current (A)", "#ffa502", "#ffa50222");
  charts.power = makeChart("powerChart", "Power (W)", "#ff6b6b", "#ff6b6b22");
  charts.energy = makeChart("energyChart", "Energy per run (Wh)", "#9b59b6", "#9b59b622");
}

function pushPoint(m) {
  const label = m.received_at ? new Date(m.received_at).toLocaleTimeString() : "--";
  state.labels.push(label);
  state.voltage.push(m.voltage);
  state.current.push(m.current);
  state.power.push(m.power);
  state.energy.push(m.energy_session_wh ?? m.energy_total_wh);

  if (state.labels.length > CONFIG.MAX_POINTS) {
    state.labels.shift();
    state.voltage.shift();
    state.current.shift();
    state.power.shift();
    state.energy.shift();
  }
  renderCharts();
}

function renderCharts() {
  const sets = [
    [charts.voltage, state.voltage],
    [charts.current, state.current],
    [charts.power, state.power],
    [charts.energy, state.energy],
  ];
  for (const [chart, data] of sets) {
    if (!chart) continue;
    chart.data.labels = state.labels.slice();
    chart.data.datasets[0].data = data.slice();
    chart.update("none");
  }
}

// --- UI updates -------------------------------------------------------------
function updateCards(m) {
  $("voltageValue").textContent = fmt(m.voltage, 2);
  $("currentValue").textContent = fmt(m.current, 3);
  $("powerValue").textContent = fmt(m.power, 2);
  $("energyValue").textContent = fmt(m.energy_session_wh ?? m.energy_total_wh, 3);

  const t = fmtTime(m.received_at);
  $("voltageTime").textContent = t;
  $("currentTime").textContent = t;
  $("powerTime").textContent = t;
  $("energyTime").textContent = t;
}

function updateProvenance(m) {
  const banner = $("sourceBanner");
  const source = (m.source || "unknown").toLowerCase();
  const cal = (m.calibration_status || "unknown").toLowerCase();

  $("infoSource").textContent = source === "test" ? "TEST DATA (firmware test mode)" : "REAL SENSOR DATA";

  banner.hidden = false;
  banner.className = "banner";
  if (source === "test") {
    banner.classList.add("test");
    banner.textContent = "⚠ TEST DATA — these are simulated firmware values, not genuine sensor measurements.";
  } else if (cal === "calibrated") {
    banner.classList.add("verified");
    banner.textContent = "✓ Verified real sensor measurements (calibrated).";
  } else {
    // Personal project: no "unverified" nag banner.
    banner.hidden = true;
  }
}

function setServer(online, text) {
  const pill = $("serverPill");
  const connecting = !online && (text || "").includes("connecting");
  pill.classList.toggle("online", online);
  pill.classList.toggle("warn", connecting);
  pill.classList.toggle("offline", !online && !connecting);
  $("serverText").textContent = text || (online ? "Server: connected" : "Server: disconnected");
  $("infoWs").textContent = online ? "Connected" : "Disconnected";
}

function setDevice(online, detail) {
  const pill = $("devicePill");
  const conn = $("connectivity");
  pill.classList.remove("online", "offline", "warn");
  pill.classList.add(online ? "online" : "offline");
  conn.classList.remove("online", "offline");
  conn.classList.add(online ? "online" : "offline");

  $("deviceText").textContent = detail || (online ? "Device: online" : "Device: offline");
  $("connText").textContent = detail
    ? `Device ${online ? "online" : "offline"} — ${detail}`
    : (online ? "Device online" : "Waiting for data…");
}

function applyStatus(status) {
  if (!status) return;
  if (Number.isFinite(status.stale_after_seconds)) {
    state.staleAfterMs = status.stale_after_seconds * 1000;
  }
  const online = !!status.device_online;
  const age = status.age_seconds;
  setDevice(online, online ? `last reading ${fmtAge(age * 1000)}` : "no recent reading");
}

// --- Live measurement -------------------------------------------------------
function handleMeasurement(m, status) {
  state.lastMeasurement = m;
  state.lastReceivedMs = m.received_at ? new Date(m.received_at).getTime() : Date.now();
  state.historyLoaded = true;

  updateCards(m);
  updateProvenance(m);
  pushPoint(m);

  $("deviceIdLabel").textContent = `device: ${m.device_id}`;
  $("infoLastMeasurement").textContent = fmtTime(m.received_at);

  if (status) applyStatus(status);
  else setDevice(true, `last reading ${fmtAge(Date.now() - state.lastReceivedMs)}`);
}

// --- Staleness --------------------------------------------------------------
function tickAge() {
  if (state.lastReceivedMs === null) {
    setDevice(false, "no readings yet");
    $("infoAge").textContent = "—";
    return;
  }
  const age = Date.now() - state.lastReceivedMs;
  $("infoAge").textContent = fmtAge(age);
  if (age > state.staleAfterMs) {
    setDevice(false, `stale (${fmtAge(age)})`);
  } else {
    setDevice(true, `last reading ${fmtAge(age)}`);
  }
}

// --- History ----------------------------------------------------------------
async function loadHistory() {
  try {
    const res = await fetch("/api/measurements?limit=120", { cache: "no-store" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const rows = await res.json();

    state.labels = [];
    state.voltage = [];
    state.current = [];
    state.power = [];
    state.energy = [];

    for (const m of rows) {
      const label = m.received_at ? new Date(m.received_at).toLocaleTimeString() : "--";
      state.labels.push(label);
      state.voltage.push(m.voltage);
      state.current.push(m.current);
      state.power.push(m.power);
      state.energy.push(m.energy_session_wh ?? m.energy_total_wh);
    }
    renderCharts();

    if (rows.length) {
      const last = rows[rows.length - 1];
      state.lastMeasurement = last;
      state.lastReceivedMs = last.received_at ? new Date(last.received_at).getTime() : Date.now();
      updateCards(last);
      updateProvenance(last);
      $("deviceIdLabel").textContent = `device: ${last.device_id}`;
      $("infoLastMeasurement").textContent = fmtTime(last.received_at);
    } else {
      setDevice(false, "no readings yet");
      $("sourceBanner").hidden = true;
    }
    state.historyLoaded = true;
    log(`Loaded ${rows.length} historical measurements.`, "ok");
  } catch (err) {
    log(`History load failed: ${err.message}`, "error");
    $("apiError").hidden = false;
    $("apiError").textContent = `⚠ Could not load history: ${err.message}`;
  }
}

async function pollHealth() {
  try {
    const res = await fetch("/api/health", { cache: "no-store" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const h = await res.json();
    $("infoHealth").textContent =
      `${h.status} · db ${h.database} · ${h.measurement_count} rows · up ${Math.round(h.uptime_seconds)}s`;
    $("apiError").hidden = true;
  } catch (err) {
    $("infoHealth").textContent = "unreachable";
    $("apiError").hidden = false;
    $("apiError").textContent = `⚠ Backend unreachable: ${err.message}`;
  }
}

// Fast device-presence check: the WebSocket only speaks when a sample arrives,
// so without this the pill would keep saying "online" long after the ESP32 died.
async function pollStatus() {
  try {
    const res = await fetch("/api/status", { cache: "no-store" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const s = await res.json();
    applyStatus(s);
    state.lastReceivedMs = s.age_seconds == null
      ? null
      : Date.now() - s.age_seconds * 1000;
  } catch (err) {
    // Backend unreachable: keep the age tick in charge of showing "offline".
  }
}

// --- WebSocket --------------------------------------------------------------
function wsUrl() {
  const proto = location.protocol === "https:" ? "wss" : "ws";
  return `${proto}://${location.host}/ws`;
}

function connectWS() {
  setServer(false, "Server: connecting…");
  let ws;
  try {
    ws = new WebSocket(wsUrl());
  } catch (err) {
    log(`WebSocket create failed: ${err.message}`, "error");
    scheduleReconnect();
    return;
  }
  state.ws = ws;

  ws.addEventListener("open", () => {
    state.wsConnected = true;
    state.reconnectDelay = CONFIG.RECONNECT_MIN_MS;
    setServer(true, "Server: connected");
    log("WebSocket connected.", "ok");
  });

  ws.addEventListener("message", (event) => {
    let msg;
    try {
      msg = JSON.parse(event.data);
    } catch {
      return;
    }
    if (msg.type === "measurement" && msg.data) {
      handleMeasurement(msg.data, msg.status);
    } else if (msg.type === "hello") {
      applyStatus(msg.status);
    }
  });

  ws.addEventListener("close", () => {
    state.wsConnected = false;
    setServer(false, "Server: disconnected");
    log("WebSocket closed — reconnecting…", "warn");
    scheduleReconnect();
  });

  ws.addEventListener("error", () => {
    // detail is not exposed by browsers; the close handler will reconnect.
  });
}

function scheduleReconnect() {
  const delay = state.reconnectDelay;
  state.reconnectDelay = Math.min(state.reconnectDelay * 1.7, CONFIG.RECONNECT_MAX_MS);
  setTimeout(connectWS, delay);
}

// --- Boot -------------------------------------------------------------------
document.addEventListener("DOMContentLoaded", () => {
  initCharts();
  setServer(false, "Server: connecting…");
  loadHistory().then(() => {
    connectWS();
    pollHealth();
    pollStatus();
    setInterval(pollHealth, CONFIG.STATUS_POLL_MS);
    setInterval(pollStatus, CONFIG.STATUS_POLL_MS);
    setInterval(tickAge, CONFIG.AGE_TICK_MS);
  });
});
