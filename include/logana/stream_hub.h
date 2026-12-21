#ifndef LOGANA_STREAM_HUB_H
#define LOGANA_STREAM_HUB_H

#include "logana/stream_parser.h"
#include "logana/tsdb.h"
#include <cwist/net/http/http.h>
#include <cwist/net/websocket/websocket.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOGANA_HUB_MAX_WS_CLIENTS   64u
#define LOGANA_HUB_MAX_TCP_CLIENTS  64u
#define LOGANA_HUB_MAX_SERIES       16u
#define LOGANA_HUB_RECENT_EVENTS    32u
#define LOGANA_HUB_TICK_MS          66u   /* ~15 Hz WS snapshot broadcast */

typedef enum {
    LOGANA_TRANSPORT_TCP = 0,
    LOGANA_TRANSPORT_UDP,
    LOGANA_TRANSPORT_HTTP,
    LOGANA_TRANSPORT_WS
} logana_transport_t;

typedef struct {
    char key[LOGANA_STREAM_MAX_KEY_LEN];
    double last;
    double min;
    double max;
    double sum;
    uint32_t count;
    uint64_t last_ts_ms;
    bool active;
} logana_hub_series_t;

typedef struct {
    uint64_t seq;
    uint64_t ts_ms;
    logana_transport_t transport;
    logana_stream_format_t format;
    char level[16];
    char service[64];
    char message[LOGANA_STREAM_MAX_STR_LEN];
    logana_stream_metric_t metrics[LOGANA_STREAM_MAX_FIELDS];
    size_t metric_count;
} logana_hub_recent_t;

typedef struct logana_stream_ws_client {
    cwist_websocket *ws;
    pthread_mutex_t send_lock;
    bool in_use;
} logana_stream_ws_client_t;

typedef struct logana_stream_hub {
    uint16_t tcp_port;
    uint16_t udp_port;
    uint32_t tick_ms;

    int tcp_fd;
    int udp_fd;
    _Atomic bool running;
    _Atomic uint64_t seq;
    _Atomic int active_tcp_clients;

    pthread_t tcp_thread;
    pthread_t udp_thread;
    pthread_t broadcast_thread;
    bool tcp_started;
    bool udp_started;
    bool broadcast_started;

    /* Telemetry counters */
    _Atomic uint64_t count_tcp;
    _Atomic uint64_t count_udp;
    _Atomic uint64_t count_http;
    _Atomic uint64_t count_ws_in;
    _Atomic uint64_t count_json;
    _Atomic uint64_t count_xml;
    _Atomic uint64_t count_protobuf;
    _Atomic uint64_t count_kv;
    _Atomic uint64_t count_dropped;
    _Atomic uint64_t count_parse_err;
    _Atomic uint64_t active_ws_clients;

    /* Protected rolling window state */
    pthread_mutex_t state_lock;
    logana_hub_series_t series[LOGANA_HUB_MAX_SERIES];
    size_t series_count;
    logana_hub_recent_t recent[LOGANA_HUB_RECENT_EVENTS];
    size_t recent_head;
    size_t recent_count;
    uint64_t event_seq;
    uint64_t window_events;

    /* Connected WebSocket clients */
    pthread_mutex_t ws_lock;
    logana_stream_ws_client_t ws_clients[LOGANA_HUB_MAX_WS_CLIENTS];

    /* Persistent time-series DB (cwist ORM + SQLite FTS5) */
    logana_tsdb_t *tsdb;
} logana_stream_hub_t;

void logana_stream_hub_attach_tsdb(logana_stream_hub_t *hub, logana_tsdb_t *tsdb);

/**
 * @brief Upgrade and serve a TLS WebSocket client on /ws/stream (WSS).
 */
void logana_stream_hub_serve_wss(logana_stream_hub_t *hub, cwist_http_request *req, void *https_conn);

int logana_stream_hub_init(logana_stream_hub_t *hub, uint16_t tcp_port, uint16_t udp_port);
int logana_stream_hub_start(logana_stream_hub_t *hub);
void logana_stream_hub_stop(logana_stream_hub_t *hub);

int logana_stream_hub_ingest(logana_stream_hub_t *hub,
                             logana_transport_t transport,
                             logana_stream_format_t hint,
                             const uint8_t *data, size_t len,
                             logana_stream_event_t *out_event);

char *logana_stream_hub_stats_json(logana_stream_hub_t *hub);
char *logana_stream_hub_snapshot_json(logana_stream_hub_t *hub, bool reset_window);

/**
 * @brief Upgrade and serve a single WebSocket client on /ws/stream.
 *        Takes ownership of @p client_fd and closes it on exit.
 */
void logana_stream_hub_serve_ws(logana_stream_hub_t *hub, cwist_http_request *req, int client_fd);

#ifdef __cplusplus
}
#endif

#endif
