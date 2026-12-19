"use client";

import { useEffect, useRef, useState } from "react";

export type BurstFormat = "json" | "xml" | "kv" | "protobuf" | "mixed";

export type BurstSourceOption = {
  id: number;
  url: string;
  protocol: string;
  state: string;
};

const DEFAULT_TEMPLATES: Record<BurstFormat, string> = {
  json: `{"timestamp":{{ts}},"level":"{{level}}","service":"auth-api","latency_ms":{{val}},"cpu_util":{{sin}},"rps":{{rand_int}},"message":"req #{{i}}"}`,
  xml: `<event level="{{level}}" service="payment-v2"><latency_ms>{{val}}</latency_ms><cpu_util>{{sin}}</cpu_util><rps>{{rand_int}}</rps><message>xml req #{{i}}</message></event>`,
  kv: `level={{level}} service=mesh-router latency_ms={{val}} cpu_util={{sin}} rps={{rand_int}} msg="kv req #{{i}}"`,
  // field 1 varint = 123, field 2 string = "pb-svc", field 3 double = 42.5
  protobuf: `08 7b 12 06 70 62 2d 73 76 63 19 00 00 00 00 00 40 45 40`,
  mixed: `{"timestamp":{{ts}},"level":"{{level}}","service":"edge","latency_ms":{{val}},"message":"mixed #{{i}}"}`,
};

const CONTENT_TYPES: Record<Exclude<BurstFormat, "mixed">, string> = {
  json: "application/json",
  xml: "application/xml",
  kv: "text/plain",
  protobuf: "application/x-protobuf",
};

function parseHexBytes(input: string): Uint8Array | null {
  const cleaned = input.replace(/0x/gi, "").replace(/[^0-9a-fA-F]/g, "");
  if (cleaned.length === 0 || cleaned.length % 2 !== 0) return null;
  const bytes = new Uint8Array(cleaned.length / 2);
  for (let i = 0; i < cleaned.length; i += 2) {
    const val = Number.parseInt(cleaned.slice(i, i + 2), 16);
    if (!Number.isFinite(val)) return null;
    bytes[i / 2] = val;
  }
  return bytes;
}

function renderTemplate(template: string, i: number, spikePct: number): string {
  const now = Date.now();
  const isSpike = Math.random() * 100 < spikePct;
  const sinBase = 48 + Math.sin(i * 0.42) * 26;
  const rand = Math.random() * 100;
  const val = isSpike ? sinBase * 2.2 + 45 + Math.random() * 20 : sinBase + (Math.random() - 0.5) * 8;
  const level = isSpike ? "ERROR" : val > 68 ? "WARN" : "INFO";
  const randInt = Math.floor(100 + Math.random() * 900);

  return template
    .replaceAll("{{i}}", String(i))
    .replaceAll("{{ts}}", String(now))
    .replaceAll("{{iso}}", new Date(now).toISOString())
    .replaceAll("{{rand}}", rand.toFixed(2))
    .replaceAll("{{rand_int}}", String(randInt))
    .replaceAll("{{sin}}", sinBase.toFixed(2))
    .replaceAll("{{val}}", val.toFixed(2))
    .replaceAll("{{level}}", level)
    .replaceAll("{{spike}}", isSpike ? "1" : "0");
}

function buildMixedRecord(i: number, spikePct: number): { format: Exclude<BurstFormat, "mixed">; body: string } {
  const mod = i % 3;
  if (mod === 0) return { format: "json", body: renderTemplate(DEFAULT_TEMPLATES.json, i, spikePct) };
  if (mod === 1) return { format: "xml", body: renderTemplate(DEFAULT_TEMPLATES.xml, i, spikePct) };
  return { format: "kv", body: renderTemplate(DEFAULT_TEMPLATES.kv, i, spikePct) };
}

export function BurstTester({
  wsRef,
  wsLive,
  sources,
}: {
  wsRef: React.RefObject<WebSocket | null>;
  wsLive: boolean;
  sources: BurstSourceOption[];
}) {
  const [format, setFormat] = useState<BurstFormat>("json");
  const [target, setTarget] = useState<string>("ws");
  const [template, setTemplate] = useState<string>(DEFAULT_TEMPLATES.json);
  const [count, setCount] = useState(25);
  const [intervalMs, setIntervalMs] = useState(80);
  const [spikePct, setSpikePct] = useState(10);
  const [running, setRunning] = useState(false);
  const [sent, setSent] = useState(0);
  const [failed, setFailed] = useState(0);
  const [error, setError] = useState("");
  const cancelRef = useRef(false);

  useEffect(() => {
    return () => {
      cancelRef.current = true;
    };
  }, []);

  const handleFormatChange = (next: BurstFormat) => {
    setFormat(next);
    setTemplate(DEFAULT_TEMPLATES[next]);
    setError("");
  };

  const stopBurst = () => {
    cancelRef.current = true;
  };

  const runBurst = async () => {
    setError("");
    const isSourceTarget = target.startsWith("source:");
    const sourceId = isSourceTarget ? target.slice("source:".length) : null;

    if (target === "ws" && (!wsLive || !wsRef.current || wsRef.current.readyState !== WebSocket.OPEN)) {
      setError("Local WebSocket is not live. Wait for LIVE or pick HTTP / a connected source.");
      return;
    }

    if (isSourceTarget && !sources.some((s) => String(s.id) === sourceId)) {
      setError("Selected source is no longer connected.");
      return;
    }

    if (format === "protobuf") {
      const check = parseHexBytes(template);
      if (!check) {
        setError("Invalid hex payload for Protobuf (even number of hex chars required).");
        return;
      }
    }

    const total = Math.max(1, Math.min(500, Math.floor(count) || 1));
    const delay = Math.max(10, Math.min(5000, Math.floor(intervalMs) || 80));
    const spikes = Math.max(0, Math.min(100, Number(spikePct) || 0));

    cancelRef.current = false;
    setRunning(true);
    setSent(0);
    setFailed(0);

    let okCount = 0;
    let errCount = 0;

    for (let i = 0; i < total; i++) {
      if (cancelRef.current) break;

      try {
        if (format === "protobuf") {
          const bytes = parseHexBytes(template);
          if (!bytes) throw new Error("invalid hex");
          if (target === "ws") {
            const ws = wsRef.current;
            if (!ws || ws.readyState !== WebSocket.OPEN) throw new Error("ws closed");
            ws.send(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength));
          } else {
            const endpoint = sourceId ? `/api/sources/${encodeURIComponent(sourceId)}/send` : "/api/ingest/stream";
            const res = await fetch(endpoint, {
              method: "POST",
              headers: { "content-type": CONTENT_TYPES.protobuf },
              body: bytes as BodyInit,
            });
            if (!res.ok) {
              const data = await res.json().catch(() => ({}));
              throw new Error(data?.error ?? `HTTP ${res.status}`);
            }
          }
        } else {
          const record =
            format === "mixed"
              ? buildMixedRecord(i, spikes)
              : { format, body: renderTemplate(template, i, spikes) };

          if (target === "ws") {
            const ws = wsRef.current;
            if (!ws || ws.readyState !== WebSocket.OPEN) throw new Error("ws closed");
            ws.send(record.body);
          } else {
            const endpoint = sourceId ? `/api/sources/${encodeURIComponent(sourceId)}/send` : "/api/ingest/stream";
            const res = await fetch(endpoint, {
              method: "POST",
              headers: { "content-type": CONTENT_TYPES[record.format] },
              body: record.body,
            });
            if (!res.ok) {
              const data = await res.json().catch(() => ({}));
              throw new Error(data?.error ?? `HTTP ${res.status}`);
            }
          }
        }
        okCount++;
        setSent(okCount);
      } catch (e) {
        errCount++;
        setFailed(errCount);
        setError(e instanceof Error ? e.message : "send failed");
      }

      if (i + 1 < total && !cancelRef.current) {
        await new Promise((r) => setTimeout(r, delay));
      }
    }

    setRunning(false);
  };

  return (
    <div className="burst-tester">
      <div className="burst-row">
        <div className="live-toggle-group" role="group" aria-label="Burst format">
          {(["json", "xml", "kv", "protobuf", "mixed"] as BurstFormat[]).map((f) => (
            <button
              key={f}
              type="button"
              className={`filter-chip ${format === f ? "is-active" : ""}`}
              onClick={() => handleFormatChange(f)}
              disabled={running}
            >
              {f.toUpperCase()}
            </button>
          ))}
        </div>

        <select
          className="filter-time-select"
          value={target}
          aria-label="Burst target"
          onChange={(e) => setTarget(e.target.value)}
          disabled={running}
        >
          <option value="ws">local WS (/ws/stream)</option>
          <option value="http">local HTTP (/ingest/stream)</option>
          {sources.map((s) => (
            <option key={s.id} value={`source:${s.id}`}>
              #{s.id} {s.protocol.toUpperCase()} · {s.url}
            </option>
          ))}
        </select>

        <label className="control-field">
          <span>count</span>
          <input
            type="number"
            className="control-input burst-num"
            min={1}
            max={500}
            value={count}
            disabled={running}
            onChange={(e) => setCount(Math.max(1, Math.min(500, Number(e.target.value) || 1)))}
          />
        </label>

        <label className="control-field">
          <span>ms</span>
          <input
            type="number"
            className="control-input burst-num"
            min={10}
            max={5000}
            step={10}
            value={intervalMs}
            disabled={running}
            onChange={(e) => setIntervalMs(Math.max(10, Math.min(5000, Number(e.target.value) || 10)))}
          />
        </label>

        {format !== "protobuf" && (
          <label className="control-field">
            <span>spike%</span>
            <input
              type="number"
              className="control-input burst-num"
              min={0}
              max={100}
              value={spikePct}
              disabled={running}
              onChange={(e) => setSpikePct(Math.max(0, Math.min(100, Number(e.target.value) || 0)))}
            />
          </label>
        )}
      </div>

      {format === "mixed" ? (
        <div className="burst-hint">
          Alternates JSON, XML, and KV using the default editable templates with <code>spike%</code> error bursts.
        </div>
      ) : (
        <textarea
          className="textarea burst-textarea"
          value={template}
          onChange={(e) => setTemplate(e.target.value)}
          disabled={running}
          spellCheck={false}
          aria-label="Custom burst payload template"
        />
      )}

      <div className="burst-footer">
        <div className="burst-vars">
          {format === "protobuf" ? (
            <span>Hex binary frame (spaces ignored). Pair with <code>POST /schema/proto</code> for named fields.</span>
          ) : (
            <span>
              Vars: <code>{"{{i}}"}</code> <code>{"{{ts}}"}</code> <code>{"{{iso}}"}</code> <code>{"{{val}}"}</code>{" "}
              <code>{"{{sin}}"}</code> <code>{"{{rand}}"}</code> <code>{"{{rand_int}}"}</code>{" "}
              <code>{"{{level}}"}</code> <code>{"{{spike}}"}</code>
            </span>
          )}
        </div>

        <div className="burst-actions">
          {(sent > 0 || failed > 0) && (
            <span className="burst-progress">
              {sent}/{count} sent{failed > 0 ? ` · ${failed} err` : ""}
            </span>
          )}
          {format !== "mixed" && (
            <button
              type="button"
              className="ghost-button"
              disabled={running}
              onClick={() => setTemplate(DEFAULT_TEMPLATES[format])}
            >
              Reset template
            </button>
          )}
          {running ? (
            <button type="button" className="filter-reset" onClick={stopBurst}>
              Stop
            </button>
          ) : (
            <button type="button" className="button" onClick={runBurst}>
              Run Burst
            </button>
          )}
        </div>
      </div>

      {error ? <div className="source-error">{error}</div> : null}
    </div>
  );
}
