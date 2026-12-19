"use client";

import type { ParsedLogRow } from "../lib/log-parser";

export type TimePreset = "all" | "first25" | "last25" | "first50" | "last50" | "custom";

export type GlobalFilterState = {
  severities: string[];
  entities: string[];
  search: string;
  timePreset: TimePreset;
  customTimeRange: { start: number | null; end: number | null } | null;
};

export const EMPTY_FILTER: GlobalFilterState = {
  severities: [],
  entities: [],
  search: "",
  timePreset: "all",
  customTimeRange: null,
};

export function resolveTimeRange(
  rows: ParsedLogRow[],
  preset: TimePreset,
  custom: { start: number | null; end: number | null } | null
): { start: number | null; end: number | null } {
  if (preset === "custom" && custom) return custom;
  if (preset === "all" || rows.length === 0) return { start: null, end: null };

  const times = rows.map((r) => r.timestamp).sort((a, b) => a - b);
  const min = times[0];
  const max = times[times.length - 1];
  const span = max - min;
  if (span <= 0) return { start: null, end: null };

  if (preset === "first25") return { start: min, end: min + span * 0.25 };
  if (preset === "last25") return { start: min + span * 0.75, end: max };
  if (preset === "first50") return { start: min, end: min + span * 0.5 };
  if (preset === "last50") return { start: min + span * 0.5, end: max };
  return { start: null, end: null };
}

function severityOrder(sev: string): number {
  const order: Record<string, number> = { FATAL: 0, ERROR: 1, WARN: 2, WARNING: 2, INFO: 3, DEBUG: 4, TEXT: 5 };
  return order[sev.toUpperCase()] ?? 9;
}

export function FilterBar({
  allRows,
  filteredCount,
  filter,
  onChange,
}: {
  allRows: ParsedLogRow[];
  filteredCount: number;
  filter: GlobalFilterState;
  onChange: (next: GlobalFilterState) => void;
}) {
  const severityCounts = new Map<string, number>();
  const entityCounts = new Map<string, number>();

  for (const row of allRows) {
    if (row.severity) {
      severityCounts.set(row.severity, (severityCounts.get(row.severity) ?? 0) + 1);
    }
    if (row.entity && row.entity !== "unknown" && row.entity !== "unstructured") {
      entityCounts.set(row.entity, (entityCounts.get(row.entity) ?? 0) + 1);
    }
  }

  const severities = Array.from(severityCounts.entries()).sort((a, b) => severityOrder(a[0]) - severityOrder(b[0]));
  const entities = Array.from(entityCounts.entries())
    .sort((a, b) => b[1] - a[1])
    .slice(0, 8);

  const toggleSeverity = (sev: string) => {
    const exists = filter.severities.includes(sev);
    onChange({
      ...filter,
      severities: exists ? filter.severities.filter((s) => s !== sev) : [...filter.severities, sev],
    });
  };

  const toggleEntity = (ent: string) => {
    const exists = filter.entities.includes(ent);
    onChange({
      ...filter,
      entities: exists ? filter.entities.filter((e) => e !== ent) : [...filter.entities, ent],
    });
  };

  const hasActiveFilter =
    filter.severities.length > 0 ||
    filter.entities.length > 0 ||
    filter.search.trim().length > 0 ||
    filter.timePreset !== "all";

  return (
    <section className="filter-bar animate-fade-in-up stagger-2" aria-label="Global log filters">
      <div className="filter-row">
        <div className="filter-search-wrap">
          <span className="filter-search-icon" aria-hidden="true">⌕</span>
          <input
            type="search"
            className="filter-search"
            placeholder="Filter logs, fields, services, status…"
            value={filter.search}
            onChange={(e) => onChange({ ...filter, search: e.target.value })}
          />
        </div>

        <select
          className="filter-time-select"
          value={filter.timePreset}
          aria-label="Time window filter"
          onChange={(e) => {
            const preset = e.target.value as TimePreset;
            onChange({
              ...filter,
              timePreset: preset,
              customTimeRange: preset === "custom" ? filter.customTimeRange : null,
            });
          }}
        >
          <option value="all">Full range</option>
          <option value="first25">First 25%</option>
          <option value="last25">Last 25%</option>
          <option value="first50">First half</option>
          <option value="last50">Second half</option>
          {filter.timePreset === "custom" ? <option value="custom">Selected bucket</option> : null}
        </select>

        <div className="filter-meta">
          <span>
            {filteredCount} / {allRows.length} rows
          </span>
          {hasActiveFilter ? (
            <button type="button" className="filter-reset" onClick={() => onChange(EMPTY_FILTER)}>
              Reset
            </button>
          ) : null}
        </div>
      </div>

      {(severities.length > 0 || entities.length > 0) && (
        <div className="filter-row">
          {severities.length > 0 && (
            <div className="filter-group" role="group" aria-label="Severity filters">
              <span className="filter-label">Level</span>
              {severities.map(([sev, count]) => {
                const active = filter.severities.includes(sev);
                const sevClass = `filter-chip-sev-${sev.toUpperCase()}`;
                return (
                  <button
                    key={sev}
                    type="button"
                    className={`filter-chip ${sevClass} ${active ? "is-active" : ""}`}
                    onClick={() => toggleSeverity(sev)}
                  >
                    <span>{sev}</span>
                    <span className="filter-chip-count">{count}</span>
                  </button>
                );
              })}
            </div>
          )}

          {entities.length > 0 && (
            <div className="filter-group" role="group" aria-label="Service filters">
              <span className="filter-label">Service</span>
              {entities.map(([ent, count]) => {
                const active = filter.entities.includes(ent);
                return (
                  <button
                    key={ent}
                    type="button"
                    className={`filter-chip ${active ? "is-active" : ""}`}
                    onClick={() => toggleEntity(ent)}
                  >
                    <span>{ent}</span>
                    <span className="filter-chip-count">{count}</span>
                  </button>
                );
              })}
            </div>
          )}
        </div>
      )}
    </section>
  );
}
