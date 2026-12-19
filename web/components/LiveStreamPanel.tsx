"use client";

import { useEffect, useRef, useState } from "react";

type StreamStats = {
  tcp: number;
  udp: number;
  http: number;
  ws: number;
  json: number;
  xml: number;
  protobuf: number;
  kv: number;
  dropped: number;
  parseErrors: number;
  wsClients: number;
  tcpPort: number;
  udpPort: number;
  tickMs: number;
};

type RecentEvent = {
  ts: number;
  transport: string;
  format: string;
  level: string;
  service: string;
  message: string;
};

type TickMessage = {
  type: string;
  seq: number;
  ts: number;
  windowEvents: number;
  stats: StreamStats;
  series: Record<string, { value: number; last: number; min: number; max: number; count: number }>;
  recent: RecentEvent[];
};

type ExternalSource = {
  id: number;
  url: string;
  protocol: string;
  format: string;
  intervalMs: number;
  state: string;
  received: number;
  errors: number;
  lastError: string;
};

type SamplePoint = {
  ts: number;
  value: number;
  min: number;
  max: number;
  displayValue: number;
};

const SERIES_COLORS = ["#22d3ee", "#a78bfa", "#f472b6", "#34d399", "#fbbf24", "#60a5fa"];
const MAX_SAMPLES = 90;

const EMPTY_STATS: StreamStats = {
  tcp: 0,
  udp: 0,
  http: 0,
  ws: 0,
  json: 0,
  xml: 0,
  protobuf: 0,
  kv: 0,
  dropped: 0,
  parseErrors: 0,
  wsClients: 0,
  tcpPort: 24446,
  udpPort: 24447,
  tickMs: 66,
};

function drawCatmullRom(ctx: CanvasRenderingContext2D, pts: Array<{ x: number; y: number }>) {
  if (pts.length < 2) return;
  ctx.moveTo(pts[0].x, pts[0].y);
  if (pts.length === 2) {
    ctx.lineTo(pts[1].x, pts[1].y);
    return;
  }
  for (let i = 0; i < pts.length - 1; i++) {
    const p0 = pts[Math.max(0, i - 1)];
    const p1 = pts[i];
    const p2 = pts[i + 1];
    const p3 = pts[Math.min(pts.length - 1, i + 2)];
    const cp1x = p1.x + (p2.x - p0.x) / 6;
    const cp1y = p1.y + (p2.y - p0.y) / 6;
    const cp2x = p2.x - (p3.x - p1.x) / 6;
    const cp2y = p2.y - (p3.y - p1.y) / 6;
    ctx.bezierCurveTo(cp1x, cp1y, cp2x, cp2y, p2.x, p2.y);
  }
}

export function LiveStreamPanel() {
  const [connState, setConnState] = useState<"connecting" | "live" | "reconnecting" | "paused">("connecting");
  const [smoothMode, setSmoothMode] = useState(true);
  const [stats, setStats] = useState<StreamStats>(EMPTY_STATS);
  const [recent, setRecent] = useState<RecentEvent[]>([]);
  const [seriesKeys, setSeriesKeys] = useState<string[]>([]);
  const [hiddenKeys, setHiddenKeys] = useState<Record<string, boolean>>({});
  const [bursting, setBursting] = useState(false);

  const [sourceUrl, setSourceUrl] = useState("");
  const [sourceFormat, setSourceFormat] = useState("auto");
  const [sourceIntervalMs, setSourceIntervalMs] = useState(1000);
  const [sourceError, setSourceError] = useState("");
  const [sources, setSources] = useState<ExternalSource[]>([]);
  const [connectingSrc, setConnectingSrc] = useState(false);

  const canvasRef = useRef<HTMLCanvasElement | null>(null);
  const wsRef = useRef<WebSocket | null>(null);
  const historyRef = useRef<Map<string, SamplePoint[]>>(new Map());
  const smoothRef = useRef(smoothMode);
  const hiddenRef = useRef(hiddenKeys);
  const pausedRef = useRef(false);
  const lastFrameRef = useRef<number>(0);

  useEffect(() => {
    smoothRef.current = smoothMode;
  }, [smoothMode]);

  useEffect(() => {
    hiddenRef.current = hiddenKeys;
  }, [hiddenKeys]);

  /* Poll active external source connectors status */
  useEffect(() => {
    let active = true;
    const loadSources = () => {
      fetch("/api/sources", { cache: "no-store" })
        .then((r) => (r.ok ? r.json() : null))
        .then((data) => {
          if (active && data && Array.isArray(data.sources)) {
            setSources(data.sources);
          }
        })
        .catch(() => {});
    };
    loadSources();
    const timer = setInterval(loadSources, 1500);
    return () => {
      active = false;
      clearInterval(timer);
    };
  }, []);

  const connectExternalSource = async (e: React.FormEvent) => {
    e.preventDefault();
    const trimmed = sourceUrl.trim();
    if (!trimmed) {
      setSourceError("Enter ws://, wss://, http://, https://, tcp://host:port, or udp://host:port");
      return;
    }
    setConnectingSrc(true);
    setSourceError("");
    try {
      const res = await fetch("/api/sources", {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({
          url: trimmed,
          format: sourceFormat,
          intervalMs: sourceIntervalMs,
        }),
      });
      const data = await res.json();
      if (!res.ok) {
        setSourceError(data?.error ?? "failed to connect source");
      } else {
        setSourceUrl("");
        const listRes = await fetch("/api/sources", { cache: "no-store" }).then((r) => r.json());
        if (Array.isArray(listRes?.sources)) setSources(listRes.sources);
      }
    } catch {
      setSourceError("failed to reach engine");
    } finally {
      setConnectingSrc(false);
    }
  };

  const disconnectSource = async (id: number) => {
    try {
      await fetch(`/api/sources/${id}`, { method: "DELETE" });
      setSources((prev) => prev.filter((s) => s.id !== id));
    } catch {
      // ignore
    }
  };

  /* Preload persisted time-series history from cwist ORM SQLite TSDB */
  useEffect(() => {
    let cancelled = false;
    fetch("/api/stream/history?limit=180")
      .then((r) => (r.ok ? r.json() : null))
      .then((data) => {
        if (cancelled || !data || !data.series) return;
        const history = historyRef.current;
        let changed = false;
        for (const [key, points] of Object.entries(data.series as Record<string, Array<{ ts: number; value: number; min: number; max: number }>>)) {
          if (!Array.isArray(points) || points.length === 0) continue;
          const existing = history.get(key) ?? [];
          if (existing.length > 0) continue;
          history.set(
            key,
            points.slice(-MAX_SAMPLES).map((p) => ({
              ts: p.ts,
              value: p.value,
              min: Number.isFinite(p.min) ? p.min : p.value,
              max: Number.isFinite(p.max) ? p.max : p.value,
              displayValue: p.value,
            }))
          );
          changed = true;
        }
        if (changed) {
          setSeriesKeys(Array.from(history.keys()).slice(0, 6));
        }
      })
      .catch(() => {
        // ignore if TSDB not ready yet
      });
    return () => {
      cancelled = true;
    };
  }, []);

  /* Single active WebSocket connection with auto-reconnect */
  useEffect(() => {
    let disposed = false;
    let reconnectTimer: ReturnType<typeof setTimeout> | null = null;

    const connect = () => {
      if (disposed || pausedRef.current) return;
      const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
      const ws = new WebSocket(`${proto}//${window.location.host}/ws/stream`);
      wsRef.current = ws;

      ws.onopen = () => {
        if (!disposed) setConnState("live");
      };

      ws.onmessage = (event) => {
        if (disposed || pausedRef.current) return;
        try {
          const msg = JSON.parse(String(event.data)) as TickMessage;
          if (msg.type !== "tick") return;

          if (msg.stats) setStats(msg.stats);
          if (Array.isArray(msg.recent) && msg.recent.length > 0) {
            setRecent(msg.recent.slice(0, 6));
          }

          const entries = Object.entries(msg.series ?? {});
          if (entries.length > 0) {
            const history = historyRef.current;
            let keysChanged = false;
            for (const [key, data] of entries) {
              if (!data || !Number.isFinite(data.value)) continue;
              let arr = history.get(key);
              if (!arr) {
                arr = [];
                history.set(key, arr);
                keysChanged = true;
              }
              const prevDisplay = arr.length > 0 ? arr[arr.length - 1].displayValue : data.value;
              arr.push({
                ts: msg.ts || Date.now(),
                value: data.value,
                min: Number.isFinite(data.min) ? data.min : data.value,
                max: Number.isFinite(data.max) ? data.max : data.value,
                displayValue: prevDisplay,
              });
              if (arr.length > MAX_SAMPLES) {
                arr.splice(0, arr.length - MAX_SAMPLES);
              }
            }
            if (keysChanged) {
              setSeriesKeys(Array.from(history.keys()).slice(0, 6));
            }
          }
        } catch {
          // ignore malformed tick
        }
      };

      ws.onclose = () => {
        if (disposed || pausedRef.current) return;
        setConnState("reconnecting");
        reconnectTimer = setTimeout(connect, 1800);
      };

      ws.onerror = () => {
        ws.close();
      };
    };

    connect();

    return () => {
      disposed = true;
      if (reconnectTimer) clearTimeout(reconnectTimer);
      wsRef.current?.close();
      wsRef.current = null;
    };
  }, []);

  /* 60fps requestAnimationFrame Canvas renderer with frame interpolation */
  useEffect(() => {
    let raf = 0;

    const render = (now: number) => {
      const dt = lastFrameRef.current ? Math.min(0.1, (now - lastFrameRef.current) / 1000) : 0.016;
      lastFrameRef.current = now;

      const canvas = canvasRef.current;
      if (canvas) {
        const rect = canvas.getBoundingClientRect();
        const dpr = window.devicePixelRatio || 1;
        const targetW = Math.max(300, Math.round(rect.width * dpr));
        const targetH = Math.max(180, Math.round(rect.height * dpr));
        if (canvas.width !== targetW || canvas.height !== targetH) {
          canvas.width = targetW;
          canvas.height = targetH;
        }

        const ctx = canvas.getContext("2d");
        if (ctx) {
          ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
          const w = rect.width;
          const h = rect.height;
          ctx.clearRect(0, 0, w, h);

          const isLight = document.documentElement.getAttribute("data-theme") === "light";
          const gridColor = isLight ? "rgba(91, 69, 148, 0.14)" : "rgba(196, 181, 253, 0.14)";
          const textColor = isLight ? "#5c4f80" : "#a79dc9";

          const padL = 48;
          const padR = 16;
          const padT = 16;
          const padB = 22;
          const innerW = Math.max(10, w - padL - padR);
          const innerH = Math.max(10, h - padT - padB);

          /* Smooth exponential convergence for latest samples (60fps damping) */
          const alpha = smoothRef.current ? 1 - Math.exp(-10 * dt) : 1;
          const activeSeries: Array<{ key: string; color: string; points: SamplePoint[] }> = [];
          let globalMin = Infinity;
          let globalMax = -Infinity;

          let idx = 0;
          for (const [key, points] of historyRef.current.entries()) {
            const color = SERIES_COLORS[idx % SERIES_COLORS.length];
            idx++;
            if (idx > 6 || hiddenRef.current[key] || points.length === 0) continue;

            for (const p of points) {
              p.displayValue = smoothRef.current
                ? p.displayValue + (p.value - p.displayValue) * alpha
                : p.value;
              const lo = smoothRef.current ? p.displayValue : p.min;
              const hi = smoothRef.current ? p.displayValue : p.max;
              if (lo < globalMin) globalMin = lo;
              if (hi > globalMax) globalMax = hi;
            }
            activeSeries.push({ key, color, points });
          }

          /* Grid lines */
          ctx.strokeStyle = gridColor;
          ctx.lineWidth = 1;
          ctx.font = "500 10.5px ui-monospace, SFMono-Regular, monospace";
          ctx.fillStyle = textColor;
          ctx.textAlign = "right";
          ctx.textBaseline = "middle";

          if (!Number.isFinite(globalMin) || !Number.isFinite(globalMax)) {
            ctx.textAlign = "center";
            ctx.font = "500 13px inherit";
            ctx.fillText(
              "Waiting for live stream events (TCP / UDP / HTTP / WS)… Click 'Send Test Burst' to preview.",
              w / 2,
              h / 2
            );
          } else {
            const padRange = (globalMax - globalMin) * 0.12 || 10;
            const yMin = globalMin - padRange * 0.4;
            const yMax = globalMax + padRange;
            const span = yMax - yMin || 1;

            for (let g = 0; g <= 4; g++) {
              const ratio = g / 4;
              const y = padT + innerH - ratio * innerH;
              ctx.beginPath();
              ctx.setLineDash(g === 0 ? [] : [4, 6]);
              ctx.moveTo(padL, y);
              ctx.lineTo(w - padR, y);
              ctx.stroke();
              ctx.setLineDash([]);
              const v = yMin + ratio * span;
              ctx.fillText(Math.abs(v) >= 100 ? v.toFixed(0) : v.toFixed(1), padL - 8, y);
            }

            /* Render each active series */
            for (const s of activeSeries) {
              const pts = s.points.map((p, i) => {
                const denom = Math.max(MAX_SAMPLES - 1, s.points.length - 1, 1);
                const offset = Math.max(0, MAX_SAMPLES - s.points.length);
                const x = padL + ((offset + i) / denom) * innerW;
                const val = smoothRef.current ? p.displayValue : p.value;
                const y = padT + innerH - ((val - yMin) / span) * innerH;
                return { x, y, raw: p };
              });

              if (pts.length >= 2) {
                /* Area fill */
                ctx.beginPath();
                if (smoothRef.current) drawCatmullRom(ctx, pts);
                else {
                  ctx.moveTo(pts[0].x, pts[0].y);
                  for (let i = 1; i < pts.length; i++) ctx.lineTo(pts[i].x, pts[i].y);
                }
                const grad = ctx.createLinearGradient(0, padT, 0, padT + innerH);
                grad.addColorStop(0, `${s.color}38`);
                grad.addColorStop(1, `${s.color}02`);
                ctx.lineTo(pts[pts.length - 1].x, padT + innerH);
                ctx.lineTo(pts[0].x, padT + innerH);
                ctx.closePath();
                ctx.fillStyle = grad;
                ctx.fill();

                /* Stroke curve */
                ctx.beginPath();
                if (smoothRef.current) drawCatmullRom(ctx, pts);
                else {
                  ctx.moveTo(pts[0].x, pts[0].y);
                  for (let i = 1; i < pts.length; i++) ctx.lineTo(pts[i].x, pts[i].y);
                }
                ctx.strokeStyle = s.color;
                ctx.lineWidth = smoothRef.current ? 2.4 : 1.75;
                ctx.lineJoin = "round";
                ctx.lineCap = "round";
                ctx.stroke();
              }

              /* In Raw mode show exact sample dots and min-max spikes */
              if (!smoothRef.current) {
                ctx.fillStyle = s.color;
                ctx.strokeStyle = `${s.color}70`;
                ctx.lineWidth = 1;
                for (const pt of pts) {
                  if (pt.raw.max > pt.raw.min) {
                    const yLo = padT + innerH - ((pt.raw.min - yMin) / span) * innerH;
                    const yHi = padT + innerH - ((pt.raw.max - yMin) / span) * innerH;
                    ctx.beginPath();
                    ctx.moveTo(pt.x, yLo);
                    ctx.lineTo(pt.x, yHi);
                    ctx.stroke();
                  }
                  ctx.beginPath();
                  ctx.arc(pt.x, pt.y, 2.2, 0, Math.PI * 2);
                  ctx.fill();
                }
              } else if (pts.length > 0) {
                /* Leading pulse dot */
                const last = pts[pts.length - 1];
                ctx.beginPath();
                ctx.arc(last.x, last.y, 6, 0, Math.PI * 2);
                ctx.fillStyle = `${s.color}38`;
                ctx.fill();
                ctx.beginPath();
                ctx.arc(last.x, last.y, 3.2, 0, Math.PI * 2);
                ctx.fillStyle = s.color;
                ctx.fill();
              }
            }
          }
        }
      }

      raf = requestAnimationFrame(render);
    };

    raf = requestAnimationFrame(render);
    return () => cancelAnimationFrame(raf);
  }, []);

  const togglePause = () => {
    const nextPaused = !pausedRef.current;
    pausedRef.current = nextPaused;
    if (nextPaused) {
      setConnState("paused");
    } else if (wsRef.current && wsRef.current.readyState === WebSocket.OPEN) {
      setConnState("live");
    } else {
      setConnState("reconnecting");
    }
  };

  /* Sends mixed JSON / XML / KV events over the active WS for instant visual verification */
  const sendTestBurst = () => {
    const ws = wsRef.current;
    if (!ws || ws.readyState !== WebSocket.OPEN || bursting) return;
    setBursting(true);
    let step = 0;
    const timer = setInterval(() => {
      if (ws.readyState !== WebSocket.OPEN || step >= 24) {
        clearInterval(timer);
        setBursting(false);
        return;
      }
      const phase = step * 0.45;
      const lat = +(42 + Math.sin(phase) * 26 + (step === 11 ? 58 : Math.random() * 6)).toFixed(2);
      const cpu = +(35 + Math.cos(phase * 0.8) * 18 + Math.random() * 5).toFixed(2);
      const rps = +(180 + Math.sin(phase * 0.6) * 65 + Math.random() * 14).toFixed(1);
      const lvl = step === 11 ? "ERROR" : lat > 64 ? "WARN" : "INFO";

      if (step % 3 === 0) {
        ws.send(JSON.stringify({ level: lvl, service: "auth-api", latency_ms: lat, cpu_util: cpu, rps }));
      } else if (step % 3 === 1) {
        ws.send(
          `<event level="${lvl}" service="payment-v2"><latency_ms>${lat}</latency_ms><cpu_util>${cpu}</cpu_util><rps>${rps}</rps><message>xml telemetry tick ${step}</message></event>`
        );
      } else {
        ws.send(`level=${lvl} service=mesh-router latency_ms=${lat} cpu_util=${cpu} rps=${rps} msg="kv tick ${step}"`);
      }
      step++;
    }, 90);
  };

  return (
    <div className="live-panel">
      <form className="source-connect-form" onSubmit={connectExternalSource}>
        <input
          type="text"
          className="filter-search source-url-input"
          placeholder="Connect external source: ws://host:port/stream · http://host/metrics · tcp://host:port · udp://0.0.0.0:9000"
          value={sourceUrl}
          onChange={(e) => setSourceUrl(e.target.value)}
        />
        <select
          className="filter-time-select"
          value={sourceFormat}
          aria-label="Source format"
          onChange={(e) => setSourceFormat(e.target.value)}
        >
          <option value="auto">auto format</option>
          <option value="json">JSON</option>
          <option value="xml">XML (expat)</option>
          <option value="protobuf">Protobuf</option>
          <option value="kv">KV</option>
        </select>
        <input
          type="number"
          className="control-input"
          min={100}
          max={60000}
          step={100}
          value={sourceIntervalMs}
          onChange={(e) => setSourceIntervalMs(Math.max(100, Number(e.target.value) || 1000))}
          title="HTTP/HTTPS polling interval (ms)"
          aria-label="Polling interval ms"
        />
        <button type="submit" className="button" disabled={connectingSrc}>
          {connectingSrc ? "Connecting…" : "Connect Source"}
        </button>
      </form>

      {sourceError ? <div className="source-error">{sourceError}</div> : null}

      {sources.length > 0 && (
        <div className="source-list">
          {sources.map((src) => (
            <div className="source-chip" key={src.id}>
              <span className={`live-pill live-pill-${src.state === "connected" ? "live" : src.state === "error" ? "reconnecting" : "connecting"}`}>
                <span className="live-pill-dot" aria-hidden="true" />
                {src.protocol.toUpperCase()} · {src.state.toUpperCase()}
              </span>
              <code className="source-url">{src.url}</code>
              <span className="source-meta">
                {src.format} · {src.received} rx{src.errors > 0 ? ` · ${src.errors} err` : ""}
              </span>
              {src.lastError ? <span className="source-last-err" title={src.lastError}>{src.lastError}</span> : null}
              <button
                type="button"
                className="filter-reset"
                onClick={() => disconnectSource(src.id)}
              >
                Disconnect
              </button>
            </div>
          ))}
        </div>
      )}

      <div className="live-toolbar">
        <span className={`live-pill live-pill-${connState}`}>
          <span className="live-pill-dot" aria-hidden="true" />
          {connState === "live"
            ? `LIVE · ${Math.round(1000 / Math.max(stats.tickMs, 1))}Hz`
            : connState.toUpperCase()}
        </span>

        <div className="live-toggle-group" role="group" aria-label="Interpolation mode">
          <button
            type="button"
            className={`filter-chip ${smoothMode ? "is-active" : ""}`}
            onClick={() => setSmoothMode(true)}
          >
            Smooth 60fps
          </button>
          <button
            type="button"
            className={`filter-chip ${!smoothMode ? "is-active" : ""}`}
            onClick={() => setSmoothMode(false)}
          >
            Raw
          </button>
        </div>

        <button type="button" className="ghost-button" onClick={togglePause}>
          {connState === "paused" ? "Resume" : "Pause"}
        </button>

        <button
          type="button"
          className="button"
          onClick={sendTestBurst}
          disabled={connState !== "live" || bursting}
        >
          {bursting ? "Streaming…" : "Send Test Burst"}
        </button>
      </div>

      <div className="live-counters">
        <div className="live-stat"><span>TCP :{stats.tcpPort}</span><strong>{stats.tcp}</strong></div>
        <div className="live-stat"><span>UDP :{stats.udpPort}</span><strong>{stats.udp}</strong></div>
        <div className="live-stat"><span>HTTP</span><strong>{stats.http}</strong></div>
        <div className="live-stat"><span>WS</span><strong>{stats.ws}</strong></div>
        <div className="live-stat"><span>JSON</span><strong>{stats.json}</strong></div>
        <div className="live-stat"><span>XML</span><strong>{stats.xml}</strong></div>
        <div className="live-stat"><span>PB</span><strong>{stats.protobuf}</strong></div>
        <div className="live-stat"><span>KV</span><strong>{stats.kv}</strong></div>
        <div className="live-stat live-stat-warn"><span>DROP/ERR</span><strong>{stats.dropped + stats.parseErrors}</strong></div>
      </div>

      {seriesKeys.length > 0 && (
        <div className="live-legend">
          {seriesKeys.map((key, i) => {
            const color = SERIES_COLORS[i % SERIES_COLORS.length];
            const hidden = Boolean(hiddenKeys[key]);
            return (
              <button
                key={key}
                type="button"
                className={`filter-chip ${!hidden ? "is-active" : ""}`}
                onClick={() => setHiddenKeys((prev) => ({ ...prev, [key]: !prev[key] }))}
              >
                <span
                  style={{
                    width: 8,
                    height: 8,
                    borderRadius: "50%",
                    background: color,
                    opacity: hidden ? 0.35 : 1,
                    display: "inline-block",
                  }}
                />
                <span>{key}</span>
              </button>
            );
          })}
        </div>
      )}

      <div className="live-canvas-wrap">
        <canvas ref={canvasRef} className="live-canvas" />
      </div>

      {recent.length > 0 && (
        <div className="live-ticker">
          {recent.map((ev, i) => (
            <div className="live-ticker-row" key={`${ev.ts}-${i}`}>
              <span className={`sev-badge sev-badge-${ev.level.toUpperCase()}`}>{ev.level}</span>
              <span className="live-tag">{ev.transport.toUpperCase()}</span>
              <span className="live-tag">{ev.format.toUpperCase()}</span>
              <span className="explorer-entity">{ev.service}</span>
              <span className="explorer-msg">{ev.message}</span>
            </div>
          ))}
        </div>
      )}
    </div>
  );
}
