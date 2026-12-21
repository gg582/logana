#include "logana/stream_hub.h"
#include "logana/engine.h"

#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *transport_name(logana_transport_t t) {
    switch (t) {
        case LOGANA_TRANSPORT_TCP: return "tcp";
        case LOGANA_TRANSPORT_UDP: return "udp";
        case LOGANA_TRANSPORT_HTTP: return "http";
        case LOGANA_TRANSPORT_WS: return "ws";
    }
    return "unknown";
}

static void record_transport_counter(logana_stream_hub_t *hub, logana_transport_t t) {
    switch (t) {
        case LOGANA_TRANSPORT_TCP: atomic_fetch_add(&hub->count_tcp, 1); break;
        case LOGANA_TRANSPORT_UDP: atomic_fetch_add(&hub->count_udp, 1); break;
        case LOGANA_TRANSPORT_HTTP: atomic_fetch_add(&hub->count_http, 1); break;
        case LOGANA_TRANSPORT_WS: atomic_fetch_add(&hub->count_ws_in, 1); break;
    }
}

static void record_format_counter(logana_stream_hub_t *hub, logana_stream_format_t f) {
    switch (f) {
        case LOGANA_FMT_JSON: atomic_fetch_add(&hub->count_json, 1); break;
        case LOGANA_FMT_XML: atomic_fetch_add(&hub->count_xml, 1); break;
        case LOGANA_FMT_PROTOBUF: atomic_fetch_add(&hub->count_protobuf, 1); break;
        case LOGANA_FMT_KV: atomic_fetch_add(&hub->count_kv, 1); break;
        default: break;
    }
}

int logana_stream_hub_init(logana_stream_hub_t *hub, uint16_t tcp_port, uint16_t udp_port) {
    if (!hub) return -1;
    memset(hub, 0, sizeof(*hub));
    hub->tcp_port = tcp_port;
    hub->udp_port = udp_port;
    hub->tick_ms = LOGANA_HUB_TICK_MS;
    hub->tcp_fd = -1;
    hub->udp_fd = -1;
    atomic_init(&hub->running, false);
    atomic_init(&hub->seq, 0);
    atomic_init(&hub->active_tcp_clients, 0);

    pthread_mutex_init(&hub->state_lock, NULL);
    pthread_mutex_init(&hub->ws_lock, NULL);
    for (size_t i = 0; i < LOGANA_HUB_MAX_WS_CLIENTS; ++i) {
        pthread_mutex_init(&hub->ws_clients[i].send_lock, NULL);
        hub->ws_clients[i].in_use = false;
        hub->ws_clients[i].ws = NULL;
    }
    return 0;
}

static void hub_update_state(logana_stream_hub_t *hub, logana_transport_t transport,
                             const logana_stream_event_t *ev) {
    pthread_mutex_lock(&hub->state_lock);

    hub->window_events++;

    for (size_t i = 0; i < ev->metric_count; ++i) {
        const logana_stream_metric_t *m = &ev->metrics[i];
        int idx = -1;
        for (size_t s = 0; s < hub->series_count; ++s) {
            if (strcmp(hub->series[s].key, m->key) == 0) {
                idx = (int)s;
                break;
            }
        }
        if (idx < 0) {
            if (hub->series_count < LOGANA_HUB_MAX_SERIES) {
                idx = (int)hub->series_count++;
                logana_hub_series_t *slot = &hub->series[idx];
                memset(slot, 0, sizeof(*slot));
                snprintf(slot->key, sizeof(slot->key), "%s", m->key);
                slot->active = true;
                slot->last = m->value;
                slot->min = m->value;
                slot->max = m->value;
                slot->sum = m->value;
                slot->count = 1;
                slot->last_ts_ms = ev->timestamp_ms;
                continue;
            } else {
                /* Reuse oldest series slot if table full */
                size_t oldest = 0;
                for (size_t s = 1; s < LOGANA_HUB_MAX_SERIES; ++s) {
                    if (hub->series[s].last_ts_ms < hub->series[oldest].last_ts_ms) oldest = s;
                }
                idx = (int)oldest;
                logana_hub_series_t *slot = &hub->series[idx];
                memset(slot, 0, sizeof(*slot));
                snprintf(slot->key, sizeof(slot->key), "%s", m->key);
                slot->active = true;
                slot->last = m->value;
                slot->min = m->value;
                slot->max = m->value;
                slot->sum = m->value;
                slot->count = 1;
                slot->last_ts_ms = ev->timestamp_ms;
                continue;
            }
        }

        logana_hub_series_t *slot = &hub->series[idx];
        slot->last = m->value;
        slot->last_ts_ms = ev->timestamp_ms;
        if (slot->count == 0) {
            slot->min = m->value;
            slot->max = m->value;
            slot->sum = m->value;
            slot->count = 1;
        } else {
            if (m->value < slot->min) slot->min = m->value;
            if (m->value > slot->max) slot->max = m->value;
            slot->sum += m->value;
            slot->count++;
        }
    }

    logana_hub_recent_t *r = &hub->recent[hub->recent_head];
    r->seq = ++hub->event_seq;
    r->ts_ms = ev->timestamp_ms;
    r->transport = transport;
    r->format = ev->format;
    snprintf(r->level, sizeof(r->level), "%s", ev->level);
    snprintf(r->service, sizeof(r->service), "%s", ev->service);
    snprintf(r->message, sizeof(r->message), "%s", ev->message);
    size_t mc = ev->metric_count < LOGANA_STREAM_MAX_FIELDS ? ev->metric_count : LOGANA_STREAM_MAX_FIELDS;
    r->metric_count = mc;
    if (mc > 0) {
        memcpy(r->metrics, ev->metrics, mc * sizeof(logana_stream_metric_t));
    }
    hub->recent_head = (hub->recent_head + 1) % LOGANA_HUB_RECENT_EVENTS;
    if (hub->recent_count < LOGANA_HUB_RECENT_EVENTS) hub->recent_count++;

    pthread_mutex_unlock(&hub->state_lock);
}

int logana_stream_hub_ingest(logana_stream_hub_t *hub,
                             logana_transport_t transport,
                             logana_stream_format_t hint,
                             const uint8_t *data, size_t len,
                             logana_stream_event_t *out_event) {
    if (!hub || !data || len == 0) return -1;
    if (len > LOGANA_STREAM_MAX_PAYLOAD) {
        atomic_fetch_add(&hub->count_dropped, 1);
        return -1;
    }

    logana_stream_event_t ev;
    uint64_t now = logana_now_ms();
    if (logana_stream_parse_record(data, len, hint, now, &ev) != 0) {
        atomic_fetch_add(&hub->count_parse_err, 1);
        return -1;
    }

    record_transport_counter(hub, transport);
    record_format_counter(hub, ev.format);
    hub_update_state(hub, transport, &ev);
    if (hub->tsdb && hub->tsdb->enabled) {
        (void)logana_tsdb_record(hub->tsdb, transport_name(transport), &ev);
    }

    if (out_event) *out_event = ev;
    return 0;
}

void logana_stream_hub_attach_tsdb(logana_stream_hub_t *hub, logana_tsdb_t *tsdb) {
    if (hub) hub->tsdb = tsdb;
}

static cJSON *build_stats_object(logana_stream_hub_t *hub) {
    cJSON *stats = cJSON_CreateObject();
    cJSON_AddNumberToObject(stats, "tcp", (double)atomic_load(&hub->count_tcp));
    cJSON_AddNumberToObject(stats, "udp", (double)atomic_load(&hub->count_udp));
    cJSON_AddNumberToObject(stats, "http", (double)atomic_load(&hub->count_http));
    cJSON_AddNumberToObject(stats, "ws", (double)atomic_load(&hub->count_ws_in));
    cJSON_AddNumberToObject(stats, "json", (double)atomic_load(&hub->count_json));
    cJSON_AddNumberToObject(stats, "xml", (double)atomic_load(&hub->count_xml));
    cJSON_AddNumberToObject(stats, "protobuf", (double)atomic_load(&hub->count_protobuf));
    cJSON_AddNumberToObject(stats, "kv", (double)atomic_load(&hub->count_kv));
    cJSON_AddNumberToObject(stats, "dropped", (double)atomic_load(&hub->count_dropped));
    cJSON_AddNumberToObject(stats, "parseErrors", (double)atomic_load(&hub->count_parse_err));
    cJSON_AddNumberToObject(stats, "wsClients", (double)atomic_load(&hub->active_ws_clients));
    cJSON_AddNumberToObject(stats, "tcpPort", (double)hub->tcp_port);
    cJSON_AddNumberToObject(stats, "udpPort", (double)hub->udp_port);
    cJSON_AddNumberToObject(stats, "tickMs", (double)hub->tick_ms);
    return stats;
}

char *logana_stream_hub_stats_json(logana_stream_hub_t *hub) {
    cJSON *obj = build_stats_object(hub);
    char *raw = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}

char *logana_stream_hub_snapshot_json(logana_stream_hub_t *hub, bool reset_window) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "tick");
    cJSON_AddNumberToObject(root, "seq", (double)atomic_fetch_add(&hub->seq, 1));
    cJSON_AddNumberToObject(root, "ts", (double)logana_now_ms());
    cJSON_AddItemToObject(root, "stats", build_stats_object(hub));

    cJSON *series_obj = cJSON_CreateObject();
    cJSON *recent_arr = cJSON_CreateArray();

    pthread_mutex_lock(&hub->state_lock);
    cJSON_AddNumberToObject(root, "windowEvents", (double)hub->window_events);
    if (reset_window) hub->window_events = 0;

    for (size_t i = 0; i < hub->series_count; ++i) {
        logana_hub_series_t *s = &hub->series[i];
        if (!s->active) continue;
        cJSON *entry = cJSON_CreateObject();
        double val = s->count > 0 ? (s->sum / (double)s->count) : s->last;
        cJSON_AddNumberToObject(entry, "value", val);
        cJSON_AddNumberToObject(entry, "last", s->last);
        cJSON_AddNumberToObject(entry, "min", s->min);
        cJSON_AddNumberToObject(entry, "max", s->max);
        cJSON_AddNumberToObject(entry, "count", (double)s->count);
        cJSON_AddItemToObject(series_obj, s->key, entry);

        if (reset_window) {
            s->count = 0;
            s->sum = 0.0;
            s->min = s->last;
            s->max = s->last;
        }
    }

    size_t emit = hub->recent_count < 16 ? hub->recent_count : 16;
    for (size_t i = 0; i < emit; ++i) {
        size_t pos = (hub->recent_head + LOGANA_HUB_RECENT_EVENTS - 1 - i) % LOGANA_HUB_RECENT_EVENTS;
        const logana_hub_recent_t *r = &hub->recent[pos];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "seq", (double)r->seq);
        cJSON_AddNumberToObject(item, "ts", (double)r->ts_ms);
        cJSON_AddStringToObject(item, "transport", transport_name(r->transport));
        cJSON_AddStringToObject(item, "format", logana_stream_format_name(r->format));
        cJSON_AddStringToObject(item, "level", r->level);
        cJSON_AddStringToObject(item, "service", r->service);
        cJSON_AddStringToObject(item, "message", r->message);
        cJSON *metrics_obj = cJSON_CreateObject();
        for (size_t m = 0; m < r->metric_count; ++m) {
            cJSON_AddNumberToObject(metrics_obj, r->metrics[m].key, r->metrics[m].value);
        }
        cJSON_AddItemToObject(item, "metrics", metrics_obj);
        cJSON_AddItemToArray(recent_arr, item);
    }
    pthread_mutex_unlock(&hub->state_lock);

    cJSON_AddItemToObject(root, "series", series_obj);
    cJSON_AddItemToObject(root, "recent", recent_arr);

    char *raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}

/* ── Broadcast thread (~15 Hz) ────────────────────────────────────────────── */

static void *hub_broadcast_loop(void *arg) {
    logana_stream_hub_t *hub = (logana_stream_hub_t *)arg;
    while (atomic_load(&hub->running)) {
        struct timespec ts = {0, (long)hub->tick_ms * 1000000L};
        nanosleep(&ts, NULL);
        if (!atomic_load(&hub->running)) break;
        if (atomic_load(&hub->active_ws_clients) == 0) continue;

        char *snapshot = logana_stream_hub_snapshot_json(hub, true);
        if (!snapshot) continue;
        size_t len = strlen(snapshot);

        pthread_mutex_lock(&hub->ws_lock);
        for (size_t i = 0; i < LOGANA_HUB_MAX_WS_CLIENTS; ++i) {
            logana_stream_ws_client_t *c = &hub->ws_clients[i];
            if (!c->in_use || !c->ws || c->ws->is_closed) continue;
            if (pthread_mutex_trylock(&c->send_lock) == 0) {
                int rc = cwist_websocket_send(c->ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)snapshot, len);
                if (rc != 0) c->ws->is_closed = true;
                pthread_mutex_unlock(&c->send_lock);
            }
        }
        pthread_mutex_unlock(&hub->ws_lock);

        free(snapshot);
    }
    return NULL;
}

/* ── TCP listener (auto: 4-byte BE length-prefix binary OR newline framing) ─ */

typedef struct {
    logana_stream_hub_t *hub;
    int client_fd;
} tcp_conn_arg_t;

static ssize_t recv_exact(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r <= 0) return r;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static void *tcp_client_worker(void *arg) {
    tcp_conn_arg_t *ca = (tcp_conn_arg_t *)arg;
    logana_stream_hub_t *hub = ca->hub;
    int fd = ca->client_fd;
    free(ca);

    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t *buf = malloc(LOGANA_STREAM_MAX_PAYLOAD + 1);
    if (!buf) {
        close(fd);
        atomic_fetch_sub(&hub->active_tcp_clients, 1);
        return NULL;
    }

    size_t used = 0;
    bool mode_detected = false;
    bool length_prefixed = false;

    while (atomic_load(&hub->running)) {
        if (!mode_detected) {
            uint8_t peek[4];
            ssize_t p = recv(fd, peek, sizeof(peek), MSG_PEEK);
            if (p <= 0) break;
            if (p >= 4 && peek[0] == 0x00 && peek[1] == 0x00) {
                uint32_t candidate = ((uint32_t)peek[2] << 8) | (uint32_t)peek[3];
                if (candidate > 0 && candidate <= LOGANA_STREAM_MAX_PAYLOAD) {
                    length_prefixed = true;
                }
            }
            mode_detected = true;
        }

        if (length_prefixed) {
            uint8_t hdr[4];
            if (recv_exact(fd, hdr, 4) != 4) break;
            uint32_t frame_len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                                 ((uint32_t)hdr[2] << 8)  |  (uint32_t)hdr[3];
            if (frame_len == 0 || frame_len > LOGANA_STREAM_MAX_PAYLOAD) {
                atomic_fetch_add(&hub->count_dropped, 1);
                break;
            }
            if (recv_exact(fd, buf, frame_len) != (ssize_t)frame_len) break;
            (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_TCP, LOGANA_FMT_AUTO, buf, frame_len, NULL);
        } else {
            if (used >= LOGANA_STREAM_MAX_PAYLOAD) {
                atomic_fetch_add(&hub->count_dropped, 1);
                used = 0;
            }
            ssize_t r = recv(fd, buf + used, LOGANA_STREAM_MAX_PAYLOAD - used, 0);
            if (r <= 0) break;
            used += (size_t)r;

            size_t start = 0;
            for (size_t i = 0; i < used; ++i) {
                if (buf[i] == '\n') {
                    size_t line_len = i - start;
                    if (line_len > 0 && buf[start + line_len - 1] == '\r') line_len--;
                    if (line_len > 0) {
                        (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_TCP, LOGANA_FMT_AUTO,
                                                       buf + start, line_len, NULL);
                    }
                    start = i + 1;
                }
            }
            if (start > 0) {
                memmove(buf, buf + start, used - start);
                used -= start;
            }
        }
    }

    /* Flush trailing non-empty line on clean disconnect */
    if (!length_prefixed && used > 0) {
        size_t line_len = used;
        if (buf[line_len - 1] == '\r') line_len--;
        if (line_len > 0) {
            (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_TCP, LOGANA_FMT_AUTO, buf, line_len, NULL);
        }
    }

    free(buf);
    close(fd);
    atomic_fetch_sub(&hub->active_tcp_clients, 1);
    return NULL;
}

static void *hub_tcp_loop(void *arg) {
    logana_stream_hub_t *hub = (logana_stream_hub_t *)arg;
    while (atomic_load(&hub->running)) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int fd = accept(hub->tcp_fd, (struct sockaddr *)&cli, &clen);
        if (fd < 0) {
            if (!atomic_load(&hub->running)) break;
            if (errno == EINTR || errno == EAGAIN) continue;
            struct timespec ts = {0, 20000000L};
            nanosleep(&ts, NULL);
            continue;
        }
        if (atomic_load(&hub->active_tcp_clients) >= (int)LOGANA_HUB_MAX_TCP_CLIENTS) {
            atomic_fetch_add(&hub->count_dropped, 1);
            close(fd);
            continue;
        }
        tcp_conn_arg_t *ca = malloc(sizeof(*ca));
        if (!ca) {
            close(fd);
            continue;
        }
        ca->hub = hub;
        ca->client_fd = fd;
        atomic_fetch_add(&hub->active_tcp_clients, 1);
        pthread_t th;
        if (pthread_create(&th, NULL, tcp_client_worker, ca) == 0) {
            pthread_detach(th);
        } else {
            atomic_fetch_sub(&hub->active_tcp_clients, 1);
            close(fd);
            free(ca);
        }
    }
    return NULL;
}

/* ── UDP listener (datagrams up to 64 KiB) ────────────────────────────────── */

static void *hub_udp_loop(void *arg) {
    logana_stream_hub_t *hub = (logana_stream_hub_t *)arg;
    uint8_t *buf = malloc(LOGANA_STREAM_MAX_PAYLOAD);
    if (!buf) return NULL;

    while (atomic_load(&hub->running)) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(hub->udp_fd, buf, LOGANA_STREAM_MAX_PAYLOAD, 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0) {
            if (!atomic_load(&hub->running)) break;
            if (errno == EINTR || errno == EAGAIN) continue;
            continue;
        }
        /* Split datagram by newlines if text with multiple NDJSON lines */
        if (logana_stream_detect_format(buf, (size_t)n) == LOGANA_FMT_PROTOBUF) {
            (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_UDP, LOGANA_FMT_PROTOBUF,
                                           buf, (size_t)n, NULL);
        } else {
            size_t start = 0;
            for (size_t i = 0; i < (size_t)n; ++i) {
                if (buf[i] == '\n') {
                    size_t line_len = i - start;
                    if (line_len > 0 && buf[start + line_len - 1] == '\r') line_len--;
                    if (line_len > 0) {
                        (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_UDP, LOGANA_FMT_AUTO,
                                                       buf + start, line_len, NULL);
                    }
                    start = i + 1;
                }
            }
            if (start < (size_t)n) {
                size_t rem = (size_t)n - start;
                if (buf[start + rem - 1] == '\r') rem--;
                if (rem > 0) {
                    (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_UDP, LOGANA_FMT_AUTO,
                                                   buf + start, rem, NULL);
                }
            }
        }
    }

    free(buf);
    return NULL;
}

static int bind_tcp_listener(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int bind_udp_listener(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int logana_stream_hub_start(logana_stream_hub_t *hub) {
    if (!hub) return -1;
    atomic_store(&hub->running, true);

    if (hub->tcp_port > 0) {
        hub->tcp_fd = bind_tcp_listener(hub->tcp_port);
        if (hub->tcp_fd >= 0 && pthread_create(&hub->tcp_thread, NULL, hub_tcp_loop, hub) == 0) {
            hub->tcp_started = true;
            fprintf(stderr, "[stream_hub] raw TCP ingest listening on :%u\n", hub->tcp_port);
        }
    }

    if (hub->udp_port > 0) {
        hub->udp_fd = bind_udp_listener(hub->udp_port);
        if (hub->udp_fd >= 0 && pthread_create(&hub->udp_thread, NULL, hub_udp_loop, hub) == 0) {
            hub->udp_started = true;
            fprintf(stderr, "[stream_hub] raw UDP ingest listening on :%u\n", hub->udp_port);
        }
    }

    if (pthread_create(&hub->broadcast_thread, NULL, hub_broadcast_loop, hub) == 0) {
        hub->broadcast_started = true;
        fprintf(stderr, "[stream_hub] WebSocket broadcaster active (%u ms tick)\n", hub->tick_ms);
    }

    return 0;
}

void logana_stream_hub_stop(logana_stream_hub_t *hub) {
    if (!hub) return;
    atomic_store(&hub->running, false);

    if (hub->tcp_fd >= 0) {
        shutdown(hub->tcp_fd, SHUT_RDWR);
        close(hub->tcp_fd);
        hub->tcp_fd = -1;
    }
    if (hub->udp_fd >= 0) {
        shutdown(hub->udp_fd, SHUT_RDWR);
        close(hub->udp_fd);
        hub->udp_fd = -1;
    }

    if (hub->tcp_started) pthread_join(hub->tcp_thread, NULL);
    if (hub->udp_started) pthread_join(hub->udp_thread, NULL);
    if (hub->broadcast_started) pthread_join(hub->broadcast_thread, NULL);

    pthread_mutex_lock(&hub->ws_lock);
    for (size_t i = 0; i < LOGANA_HUB_MAX_WS_CLIENTS; ++i) {
        if (hub->ws_clients[i].in_use && hub->ws_clients[i].ws) {
            cwist_websocket_close(hub->ws_clients[i].ws);
            hub->ws_clients[i].in_use = false;
        }
    }
    pthread_mutex_unlock(&hub->ws_lock);

    for (size_t i = 0; i < LOGANA_HUB_MAX_WS_CLIENTS; ++i) {
        pthread_mutex_destroy(&hub->ws_clients[i].send_lock);
    }
    pthread_mutex_destroy(&hub->ws_lock);
    pthread_mutex_destroy(&hub->state_lock);
}

/* ── Single Active WebSocket Handler (bidirectional ingest + live ticks) ──── */

typedef struct cwist_ws_upgrade_policy {
    const char *const *allowed_origins;
    size_t origin_count;
    bool no_deflate;
    bool tls;
} cwist_ws_upgrade_policy;

extern cwist_websocket *cwist_ws_internal_upgrade_tls(cwist_http_request *req, void *https_conn,
                                                      const cwist_ws_upgrade_policy *policy);

static void hub_run_ws_session(logana_stream_hub_t *hub, cwist_websocket *ws, bool close_fd_on_exit, int client_fd) {
    int slot = -1;
    pthread_mutex_lock(&hub->ws_lock);
    for (size_t i = 0; i < LOGANA_HUB_MAX_WS_CLIENTS; ++i) {
        if (!hub->ws_clients[i].in_use) {
            hub->ws_clients[i].in_use = true;
            hub->ws_clients[i].ws = ws;
            slot = (int)i;
            atomic_fetch_add(&hub->active_ws_clients, 1);
            break;
        }
    }
    pthread_mutex_unlock(&hub->ws_lock);

    if (slot < 0) {
        cwist_websocket_close(ws);
        cwist_websocket_destroy(ws);
        if (close_fd_on_exit) close(client_fd);
        return;
    }

    char *init_snap = logana_stream_hub_snapshot_json(hub, false);
    if (init_snap) {
        pthread_mutex_lock(&hub->ws_clients[slot].send_lock);
        (void)cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)init_snap, strlen(init_snap));
        pthread_mutex_unlock(&hub->ws_clients[slot].send_lock);
        free(init_snap);
    }

    while (atomic_load(&hub->running) && !ws->is_closed) {
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        if (!frame) break;

        if (frame->opcode == CWIST_WS_FRAME_CLOSE) {
            cwist_websocket_frame_destroy(frame);
            break;
        } else if (frame->opcode == CWIST_WS_FRAME_PING) {
            pthread_mutex_lock(&hub->ws_clients[slot].send_lock);
            (void)cwist_websocket_send(ws, CWIST_WS_FRAME_PONG, frame->payload, frame->payload_len);
            pthread_mutex_unlock(&hub->ws_clients[slot].send_lock);
        } else if (frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload && frame->payload_len > 0) {
            (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_WS, LOGANA_FMT_AUTO,
                                           frame->payload, frame->payload_len, NULL);
        } else if (frame->opcode == CWIST_WS_FRAME_BINARY && frame->payload && frame->payload_len > 0) {
            (void)logana_stream_hub_ingest(hub, LOGANA_TRANSPORT_WS, LOGANA_FMT_PROTOBUF,
                                           frame->payload, frame->payload_len, NULL);
        }

        cwist_websocket_frame_destroy(frame);
    }

    pthread_mutex_lock(&hub->ws_lock);
    hub->ws_clients[slot].in_use = false;
    hub->ws_clients[slot].ws = NULL;
    atomic_fetch_sub(&hub->active_ws_clients, 1);
    pthread_mutex_unlock(&hub->ws_lock);

    cwist_websocket_close(ws);
    cwist_websocket_destroy(ws);
    if (close_fd_on_exit) close(client_fd);
}

void logana_stream_hub_serve_ws(logana_stream_hub_t *hub, cwist_http_request *req, int client_fd) {
    static const char *const allow_any[] = { "*" };
    cwist_websocket *ws = cwist_websocket_upgrade_ex(req, client_fd, allow_any, 1);
    if (!ws) {
        close(client_fd);
        return;
    }
    hub_run_ws_session(hub, ws, true, client_fd);
}

void logana_stream_hub_serve_wss(logana_stream_hub_t *hub, cwist_http_request *req, void *https_conn) {
    static const char *const allow_any[] = { "*" };
    cwist_ws_upgrade_policy policy = {
        .allowed_origins = allow_any,
        .origin_count = 1,
        .no_deflate = false,
        .tls = true,
    };
    cwist_websocket *ws = cwist_ws_internal_upgrade_tls(req, https_conn, &policy);
    if (!ws) return;
    hub_run_ws_session(hub, ws, false, -1);
}
