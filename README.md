# Logana

**Logana** is a real-time log analytics engine and interactive observability workbench. It pairs a high-throughput C17 analytics backend (powered by [CWIST](https://github.com/c4punks/CWIST) `v4.6.7`, `libttak`, `lsquic`, and SQLite FTS5) with a Next.js 15 dashboard featuring 60fps interpolated stream rendering, dynamic visualizations, and live clustering.

---

## Key Features

- **Multi-Protocol Live Stream Hub**
  - Passive ingestion over HTTP/HTTPS, WebSocket (`/ws/stream`), raw TCP (`:24446`), and UDP (`:24447`).
  - Active outbound external source puller supporting `ws://`, `wss://`, `http://`, `https://`, `tcp://host:port`, and `udp://host:port`.
  - Built-in **Burst Tester** with customizable format templates, Protobuf hex payloads, and connected-source targeting.
- **Safe Multi-Format Parsing**
  - **JSON / NDJSON** (including nested fields)
  - **XML** via `libexpat` (with DTD/XXE disabled)
  - **Protobuf** with runtime `.proto` / `FileDescriptorSet` schema registration
  - **Key-Value (KV)** and plain unstructured text
- **60fps Interpolated Canvas & Live Stream Forwarding**
  - Server-side `stream_hub` broadcasts rolling snapshots and per-event metrics at ~15 Hz (`66 ms` ticks) over WebSocket.
  - Client-side `requestAnimationFrame` renderer draws smooth 60fps Catmull-Rom curves with Raw spike inspection mode.
  - One-click **Connect to Input Stream** forwards live stream events directly into the dashboard's sliding window (`Connected to Live Stream`), updating the correlation heatmap, time-series line charts, scatter plots, category histograms, donut charts, Logs Explorer, inferred schema, and backend clustering automatically over time.
- **Native C17 Clustering & Analytics Engine**
  - Multi-threaded batch aggregation and analysis pipeline supporting **DBSCAN**, **K-means++**, **BIRCH**, **Mean Shift**, **OPTICS**, **GMM**, **Agglomerative**, and **Auto** (parallel multi-algorithm scoring).
  - Computes cluster segmentation, Shannon entropy, linear regression trend slope, outlier ratio, and generates downloadable SVG/PNG/HTML reports.
- **Persistent Time-Series Storage (TSDB)**
  - Embedded SQLite + FTS5 storage via CWIST ORM with configurable retention and automatic history preloading.
- **Native HTTP/3 (QUIC / lsquic) & TLS**
  - Built-in HTTP/3 UDP listener (`24445/udp`) using CWIST's `lsquic` + BoringSSL stack with dedicated or zero-config ephemeral TLS certificates and `Alt-Svc` advertisement.

---

## Architecture

```text
Browser (UI + 60fps Canvas + Dynamic Charts)
   │  HTTP / WebSocket (/ws/stream)
   ▼
Next.js Frontend & WS Proxy (web/server.js, :23345)
   │  HTTP/1.1 + WS Upgrade
   ▼
C17 Analytics Engine (bin/logana-engine)
   ├── HTTP / HTTPS / WS API  (:24445/tcp)
   ├── Native HTTP/3 (QUIC)   (:24445/udp)
   ├── Raw TCP Stream Ingest  (:24446/tcp)
   ├── Raw UDP Stream Ingest  (:24447/udp)
   ├── Outbound Source Puller (ws/wss/http/https/tcp/udp)
   ├── Analysis & Render Pool (libttak workers)
   └── SQLite + FTS5 TSDB     (cwist ORM)
```

---

## Quick Start

### Docker Compose (Recommended)

```bash
git clone --recursive https://github.com/gg582/logana.git
cd logana
docker compose up -d --build
```

Once started:
- **Web UI**: `http://localhost:23345`
- **Engine API (TCP / HTTP/3 UDP)**: `http://localhost:24445`

### Building Locally

Prerequisites: `gcc` (C17), `cmake`, `make`, `pkg-config`, `libssl-dev`, `libcurl4-openssl-dev`, `libexpat1-dev`, `libnghttp2-dev`, `libsqlite3-dev`, `zlib1g-dev`, Node.js 20+, and `npm`.

```bash
git submodule update --init --recursive

# Build the C analytics engine (automatically fetches & builds CWIST v4.6.7)
make

# Build the Next.js frontend
cd web
npm install
npm run build
```

Run the engine and web server:

```bash
# Terminal 1: C engine
./bin/logana-engine

# Terminal 2: Next.js web server
cd web && node ./server.js
```

---

## Configuration

Engine behavior (batching window, worker counts, field mappings, clustering defaults, and visual presets) is configured in [`collect.ini`](./collect.ini) and mounted to `/etc/logana/collect.ini` in Docker.

### Environment Variables

| Variable | Default | Description |
| --- | --- | --- |
| `PORT` | `23345` | Next.js web server listening port |
| `LOGANA_ENGINE_PORT` | `24445` | C engine HTTP/HTTPS port |
| `LOGANA_ENGINE_HOST` | `127.0.0.1` | Engine host used by the Next.js proxy |
| `LOGANA_CONFIG` | `./collect.ini` | Path to `collect.ini` |
| `LOGANA_TCP_PORT` | `24446` | Raw TCP stream ingest port |
| `LOGANA_UDP_PORT` | `24447` | Raw UDP stream ingest port |
| `LOGANA_TSDB_PATH` | `./logana_tsdb.sqlite` | SQLite TSDB file path |
| `LOGANA_TSDB_RETENTION_HOURS` | `24` | Retention period for persisted TSDB rows |
| `LOGANA_TLS_CERT` / `LOGANA_TLS_KEY` | *(unset)* | PEM certificate & key for native HTTPS/WSS |
| `LOGANA_HTTP3` | `1` | Set to `0` to disable the native HTTP/3 UDP listener |
| `LOGANA_HTTP3_PORT` | `LOGANA_ENGINE_PORT` | UDP port for HTTP/3 (QUIC) |
| `LOGANA_HTTP3_CERT` / `LOGANA_HTTP3_KEY` | *(ephemeral)* | Optional dedicated PEM cert/key for HTTP/3 |

---

## API Overview

| Method | Endpoint | Description |
| --- | --- | --- |
| `POST` | `/ingest` | Submit a batch log payload for clustering analysis |
| `GET` | `/jobs/:id` | Fetch completed analysis result JSON and cluster points |
| `GET` | `/jobs/:id/status` | Poll job status |
| `GET` | `/jobs/:id/view` | Render full HTML/SVG analysis report |
| `POST` | `/ingest/stream` | Push real-time JSON, XML, Protobuf, or KV records into the Stream Hub |
| `GET` | `/ws/stream` | WebSocket feed broadcasting 15 Hz telemetry ticks & recent events |
| `GET` | `/stream/stats` | Stream transport & parser counters |
| `GET` | `/stream/history` | Query persisted time-series points from TSDB |
| `GET` | `/stream/logs` | Search persisted log records via SQLite FTS5 |
| `GET` | `/stream/tsdb/stats` | TSDB storage statistics |
| `GET` / `POST` / `DELETE` | `/sources`, `/sources/:id`, `/sources/:id/send` | Manage outbound external stream connectors |
| `GET` / `POST` | `/schema/proto`, `/schema/descriptor` | Register or inspect Protobuf schemas |

---

## License

Licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)**. See [`LICENSE`](./LICENSE) for details.
