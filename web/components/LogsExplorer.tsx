"use client";

import { useMemo, useState } from "react";
import type { ParsedLogRow } from "../lib/log-parser";

type VolumeBucket = {
  start: number;
  end: number;
  info: number;
  warn: number;
  error: number;
  fatal: number;
  total: number;
  label: string;
};

function formatShortTime(label: string) {
  const isoMatch = label.match(/T(\d{2}:\d{2}:\d{2})/);
  if (isoMatch) return isoMatch[1];
  return label.length > 18 ? label.slice(0, 18) : label;
}

function formatFieldValue(value: unknown): string {
  if (value === null) return "null";
  if (value === undefined) return "";
  if (typeof value === "object") {
    try {
      return JSON.stringify(value);
    } catch {
      return String(value);
    }
  }
  return String(value);
}

export function LogsExplorer({
  rows,
  onSelectTimeRange,
}: {
  rows: ParsedLogRow[];
  onSelectTimeRange?: (start: number, end: number) => void;
}) {
  const [expandedIdx, setExpandedIdx] = useState<number | null>(null);
  const [limit, setLimit] = useState(40);
  const [hoveredBucket, setHoveredBucket] = useState<VolumeBucket | null>(null);

  const buckets = useMemo<VolumeBucket[]>(() => {
    if (rows.length === 0) return [];
    const sorted = [...rows].sort((a, b) => a.timestamp - b.timestamp);
    const min = sorted[0].timestamp;
    const max = sorted[sorted.length - 1].timestamp;
    const span = max - min;
    const count = Math.min(28, Math.max(8, Math.ceil(rows.length / 4)));

    const list: VolumeBucket[] = Array.from({ length: count }, (_, i) => {
      const start = span > 0 ? min + (span * i) / count : i;
      const end = span > 0 ? min + (span * (i + 1)) / count : i + 1;
      return {
        start,
        end,
        info: 0,
        warn: 0,
        error: 0,
        fatal: 0,
        total: 0,
        label: "",
      };
    });

    for (const row of sorted) {
      let idx = 0;
      if (span > 0) {
        idx = Math.min(count - 1, Math.max(0, Math.floor(((row.timestamp - min) / span) * count)));
      }
      const bucket = list[idx];
      if (!bucket.label) bucket.label = formatShortTime(row.timestampLabel);
      bucket.total += 1;
      const sev = row.severity.toUpperCase();
      if (sev === "FATAL") bucket.fatal += 1;
      else if (sev === "ERROR") bucket.error += 1;
      else if (sev === "WARN" || sev === "WARNING") bucket.warn += 1;
      else bucket.info += 1;
    }

    return list;
  }, [rows]);

  const maxBucketTotal = Math.max(...buckets.map((b) => b.total), 1);
  const visibleRows = rows.slice(0, limit);

  return (
    <div>
      {buckets.length > 0 && (
        <div className="explorer-volume-wrap">
          <div className="explorer-volume-head">
            <span>
              {hoveredBucket
                ? `${hoveredBucket.label || "bucket"} · ${hoveredBucket.total} logs (E:${hoveredBucket.error + hoveredBucket.fatal} W:${hoveredBucket.warn} I:${hoveredBucket.info})`
                : "Log volume timeline — click a bar to zoom into that bucket"}
            </span>
            <span>{rows.length} matched</span>
          </div>
          <div className="explorer-volume-bars">
            {buckets.map((bucket, idx) => {
              const heightPct = (bucket.total / maxBucketTotal) * 100;
              return (
                <div
                  key={idx}
                  className="explorer-vol-col"
                  title={bucket.total > 0 ? `${bucket.label}: ${bucket.total} logs` : "empty bucket"}
                  onMouseEnter={() => bucket.total > 0 && setHoveredBucket(bucket)}
                  onMouseLeave={() => setHoveredBucket(null)}
                  onClick={() => {
                    if (bucket.total > 0 && onSelectTimeRange) {
                      onSelectTimeRange(bucket.start, bucket.end);
                    }
                  }}
                >
                  {bucket.total > 0 && (
                    <div
                      style={{
                        height: `${Math.max(8, heightPct)}%`,
                        display: "flex",
                        flexDirection: "column",
                        justifyContent: "flex-end",
                        gap: 1,
                        borderRadius: 4,
                        overflow: "hidden",
                      }}
                    >
                      {bucket.fatal > 0 && <div className="explorer-vol-seg-fatal" style={{ flex: bucket.fatal }} />}
                      {bucket.error > 0 && <div className="explorer-vol-seg-error" style={{ flex: bucket.error }} />}
                      {bucket.warn > 0 && <div className="explorer-vol-seg-warn" style={{ flex: bucket.warn }} />}
                      {bucket.info > 0 && <div className="explorer-vol-seg-info" style={{ flex: bucket.info }} />}
                    </div>
                  )}
                </div>
              );
            })}
          </div>
        </div>
      )}

      <div className="explorer-list">
        {visibleRows.length === 0 ? (
          <div className="explorer-empty">No logs match the current filter criteria.</div>
        ) : (
          visibleRows.map((row, idx) => {
            const isExpanded = expandedIdx === idx;
            const sevUpper = row.severity.toUpperCase();
            const entries = Object.entries(row.fields).filter(([k]) => k !== "raw" && k !== "line_index");

            return (
              <div className="explorer-row-wrap" key={`${row.timestampLabel}-${idx}`}>
                <button
                  type="button"
                  className={`explorer-row ${isExpanded ? "is-expanded" : ""}`}
                  onClick={() => setExpandedIdx(isExpanded ? null : idx)}
                >
                  <span className="explorer-ts">{formatShortTime(row.timestampLabel)}</span>
                  <span className={`sev-badge sev-badge-${sevUpper}`}>{sevUpper}</span>
                  <span className="explorer-entity">{row.entity}</span>
                  <span className="explorer-msg">{row.message}</span>
                </button>

                {isExpanded && (
                  <div className="explorer-detail">
                    <div className="explorer-detail-grid">
                      {entries.map(([k, v]) => (
                        <div className="explorer-kv" key={k}>
                          <span>{k}</span>
                          <code>{formatFieldValue(v)}</code>
                        </div>
                      ))}
                    </div>
                    <pre className="explorer-raw">{row.raw}</pre>
                  </div>
                )}
              </div>
            );
          })
        )}
      </div>

      <div className="explorer-footer">
        <span>
          Showing {visibleRows.length} of {rows.length} rows
        </span>
        {rows.length > limit && (
          <button type="button" className="ghost-button" onClick={() => setLimit((prev) => prev + 60)}>
            Load more (+60)
          </button>
        )}
      </div>
    </div>
  );
}
