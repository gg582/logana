#include "logana/source_puller.h"

#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *source_kind_name(logana_source_kind_t k) {
    switch (k) {
        case LOGANA_SRC_HTTP: return "http";
        case LOGANA_SRC_WS: return "ws";
        case LOGANA_SRC_TCP: return "tcp";
        case LOGANA_SRC_UDP: return "udp";
    }
    return "unknown";
}

static const char *source_state_name(logana_source_state_t s) {
    switch (s) {
        case LOGANA_SRC_STATE_CONNECTING: return "connecting";
        case LOGANA_SRC_STATE_CONNECTED: return "connected";
        case LOGANA_SRC_STATE_ERROR: return "error";
        case LOGANA_SRC_STATE_STOPPED: return "stopped";
    }
    return "stopped";
}

static void sleep_ms_interruptible(const logana_source_entry_t *e, uint32_t ms) {
    uint32_t elapsed = 0;
    while (elapsed < ms && atomic_load(&e->running)) {
        uint32_t step = (ms - elapsed) > 100 ? 100 : (ms - elapsed);
        struct timespec ts = {0, (long)step * 1000000L};
        nanosleep(&ts, NULL);
        elapsed += step;
    }
}

static void set_error(logana_source_entry_t *e, const char *msg) {
    snprintf(e->last_error, sizeof(e->last_error), "%s", msg ? msg : "error");
    atomic_store(&e->state, LOGANA_SRC_STATE_ERROR);
    atomic_fetch_add(&e->errors, 1);
}

static void ingest_text_lines(logana_source_entry_t *e, logana_transport_t tr,
                              const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    logana_stream_hub_t *hub = e->mgr->hub;
    logana_stream_format_t hint = e->format;

    /* Binary protobuf or explicit XML: ingest whole buffer */
    if (hint == LOGANA_FMT_PROTOBUF || hint == LOGANA_FMT_XML ||
        (hint == LOGANA_FMT_AUTO && logana_stream_detect_format(data, len) == LOGANA_FMT_PROTOBUF)) {
        if (logana_stream_hub_ingest(hub, tr, hint, data, len, NULL) == 0) {
            atomic_fetch_add(&e->received, 1);
        }
        return;
    }

    /* Try single record first (handles pretty-printed JSON / single XML) */
    if (logana_stream_hub_ingest(hub, tr, hint, data, len, NULL) == 0) {
        atomic_fetch_add(&e->received, 1);
        return;
    }

    /* Fallback: split newline-delimited records (NDJSON / KV) */
    size_t start = 0;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\n') {
            size_t l = i - start;
            if (l > 0 && data[start + l - 1] == '\r') l--;
            if (l > 0 && logana_stream_hub_ingest(hub, tr, hint, data + start, l, NULL) == 0) {
                atomic_fetch_add(&e->received, 1);
            }
            start = i + 1;
        }
    }
    if (start < len) {
        size_t l = len - start;
        if (l > 0 && data[start + l - 1] == '\r') l--;
        if (l > 0 && logana_stream_hub_ingest(hub, tr, hint, data + start, l, NULL) == 0) {
            atomic_fetch_add(&e->received, 1);
        }
    }
}

static bool is_private_or_reserved_ipv4(uint32_t ip_be) {
    uint32_t ip = ntohl(ip_be);
    uint8_t a = (uint8_t)(ip >> 24);
    uint8_t b = (uint8_t)((ip >> 16) & 0xFFu);
    if (a == 0 || a == 10 || a == 127) return true;
    if (a == 100 && (b >= 64 && b <= 127)) return true;       /* CGNAT 100.64.0.0/10 */
    if (a == 169 && b == 254) return true;                    /* Link-local / cloud metadata */
    if (a == 172 && (b >= 16 && b <= 31)) return true;        /* RFC1918 */
    if (a == 192 && b == 168) return true;                    /* RFC1918 */
    if (a >= 224) return true;                                /* Multicast / reserved */
    return false;
}

static bool is_private_or_reserved_ipv6(const struct in6_addr *addr) {
    if (IN6_IS_ADDR_UNSPECIFIED(addr) || IN6_IS_ADDR_LOOPBACK(addr) ||
        IN6_IS_ADDR_LINKLOCAL(addr) || IN6_IS_ADDR_SITELOCAL(addr) ||
        IN6_IS_ADDR_MULTICAST(addr)) {
        return true;
    }
    if ((addr->s6_addr[0] & 0xFEu) == 0xFCu) return true;     /* fc00::/7 ULA */
    if (IN6_IS_ADDR_V4MAPPED(addr)) {
        uint32_t v4 = 0;
        memcpy(&v4, addr->s6_addr + 12, sizeof(v4));
        return is_private_or_reserved_ipv4(v4);
    }
    return false;
}

static bool extract_url_host(const char *url, char *host, size_t host_cap) {
    const char *p = strstr(url, "://");
    if (!p) return false;
    p += 3;
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    const char *at = memchr(p, '@', (size_t)(end - p));
    if (at) p = at + 1;
    if (p >= end) return false;

    if (*p == '[') {
        const char *rb = memchr(p + 1, ']', (size_t)(end - p - 1));
        if (!rb) return false;
        size_t len = (size_t)(rb - (p + 1));
        if (len == 0 || len >= host_cap) return false;
        memcpy(host, p + 1, len);
        host[len] = '\0';
        return true;
    }

    const char *colon = memchr(p, ':', (size_t)(end - p));
    size_t len = colon ? (size_t)(colon - p) : (size_t)(end - p);
    if (len == 0 || len >= host_cap) return false;
    memcpy(host, p, len);
    host[len] = '\0';
    return true;
}

static bool ssrf_validate_url(const char *url, char *err_buf, size_t err_cap) {
    const char *allow_priv = getenv("LOGANA_ALLOW_PRIVATE_SOURCES");
    if (allow_priv && strcmp(allow_priv, "1") == 0) return true;

    char host[256];
    if (!extract_url_host(url, host, sizeof(host))) {
        if (err_buf) snprintf(err_buf, err_cap, "invalid source URL host");
        return false;
    }

    /* Block obvious local hostnames before DNS lookup */
    size_t hlen = strlen(host);
    if (strcasecmp(host, "localhost") == 0 ||
        (hlen > 10 && strcasecmp(host + hlen - 10, ".localhost") == 0) ||
        (hlen > 6 && strcasecmp(host + hlen - 6, ".local") == 0) ||
        (hlen > 9 && strcasecmp(host + hlen - 9, ".internal") == 0)) {
        if (err_buf) snprintf(err_buf, err_cap, "blocked local/internal hostname (SSRF protection)");
        return false;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        if (err_buf) snprintf(err_buf, err_cap, "could not resolve target host");
        return false;
    }

    bool allowed = true;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET) {
            const struct sockaddr_in *s4 = (const struct sockaddr_in *)ai->ai_addr;
            if (is_private_or_reserved_ipv4(s4->sin_addr.s_addr)) {
                allowed = false;
                break;
            }
        } else if (ai->ai_family == AF_INET6) {
            const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ai->ai_addr;
            if (is_private_or_reserved_ipv6(&s6->sin6_addr)) {
                allowed = false;
                break;
            }
        }
    }
    freeaddrinfo(res);

    if (!allowed) {
        if (err_buf) snprintf(err_buf, err_cap, "blocked private/loopback/reserved IP (SSRF protection)");
        return false;
    }
    return true;
}

static bool parse_host_port(const char *url_after_scheme, char *host, size_t host_cap, char *port, size_t port_cap) {
    if (!url_after_scheme || !*url_after_scheme) return false;
    const char *end = strchr(url_after_scheme, '/');
    size_t auth_len = end ? (size_t)(end - url_after_scheme) : strlen(url_after_scheme);
    if (auth_len == 0 || auth_len >= host_cap + port_cap) return false;

    char auth[512];
    if (auth_len >= sizeof(auth)) return false;
    memcpy(auth, url_after_scheme, auth_len);
    auth[auth_len] = '\0';

    char *colon = strrchr(auth, ':');
    if (!colon || colon == auth || !*(colon + 1)) return false;
    *colon = '\0';
    if (strlen(auth) >= host_cap || strlen(colon + 1) >= port_cap) return false;
    snprintf(host, host_cap, "%s", auth);
    snprintf(port, port_cap, "%s", colon + 1);
    return true;
}

/* ── 1. HTTP / HTTPS polling client (libcurl) ─────────────────────────────── */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} curl_buf_t;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    curl_buf_t *cb = (curl_buf_t *)userdata;
    if (cb->len + total > LOGANA_STREAM_MAX_PAYLOAD) {
        return 0; /* enforce max payload bound */
    }
    if (cb->len + total + 1 > cb->cap) {
        size_t new_cap = (cb->len + total + 1024);
        uint8_t *nb = realloc(cb->buf, new_cap);
        if (!nb) return 0;
        cb->buf = nb;
        cb->cap = new_cap;
    }
    memcpy(cb->buf + cb->len, ptr, total);
    cb->len += total;
    cb->buf[cb->len] = '\0';
    return total;
}

static void *http_pull_worker(void *arg) {
    logana_source_entry_t *e = (logana_source_entry_t *)arg;
    CURL *curl = curl_easy_init();
    if (!curl) {
        set_error(e, "curl_easy_init failed");
        return NULL;
    }

    curl_easy_setopt(curl, CURLOPT_URL, e->url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "logana-puller/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);

    while (atomic_load(&e->running)) {
        curl_buf_t cb = {0};
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &cb);
        CURLcode rc = curl_easy_perform(curl);
        if (rc == CURLE_OK) {
            long code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
            if (code >= 200 && code < 300 && cb.buf && cb.len > 0) {
                atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTED);
                e->last_error[0] = '\0';
                ingest_text_lines(e, LOGANA_TRANSPORT_HTTP, cb.buf, cb.len);
            } else {
                char msg[64];
                snprintf(msg, sizeof(msg), "HTTP status %ld", code);
                set_error(e, msg);
            }
        } else if (atomic_load(&e->running)) {
            set_error(e, curl_easy_strerror(rc));
        }
        free(cb.buf);
        sleep_ms_interruptible(e, e->interval_ms ? e->interval_ms : 1000u);
    }

    curl_easy_cleanup(curl);
    atomic_store(&e->state, LOGANA_SRC_STATE_STOPPED);
    return NULL;
}

/* ── 2. WebSocket client (ws:// & wss:// via libcurl 8.14 native WS) ──────── */

static void *ws_pull_worker(void *arg) {
    logana_source_entry_t *e = (logana_source_entry_t *)arg;
    uint8_t *frame_buf = malloc(LOGANA_STREAM_MAX_PAYLOAD + 1);
    if (!frame_buf) {
        set_error(e, "oom");
        return NULL;
    }

    while (atomic_load(&e->running)) {
        atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTING);
        CURL *curl = curl_easy_init();
        if (!curl) {
            set_error(e, "curl_easy_init failed");
            break;
        }

        curl_easy_setopt(curl, CURLOPT_URL, e->url);
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L); /* WebSocket mode */
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "logana-puller/1.0");

        CURLcode rc = curl_easy_perform(curl);
        if (rc != CURLE_OK) {
            set_error(e, curl_easy_strerror(rc));
            pthread_mutex_lock(&e->send_lock);
        e->active_curl = NULL;
        pthread_mutex_unlock(&e->send_lock);
        curl_easy_cleanup(curl);
            sleep_ms_interruptible(e, 2000u);
            continue;
        }

        atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTED);
        e->last_error[0] = '\0';
        pthread_mutex_lock(&e->send_lock);
        e->active_curl = curl;
        pthread_mutex_unlock(&e->send_lock);

        size_t accum = 0;
        while (atomic_load(&e->running)) {
            size_t rlen = 0;
            const struct curl_ws_frame *meta = NULL;
            CURLcode rrc = CURLE_AGAIN;
            if (pthread_mutex_trylock(&e->send_lock) == 0) {
                rrc = curl_ws_recv(curl, frame_buf + accum,
                                   LOGANA_STREAM_MAX_PAYLOAD - accum,
                                   &rlen, &meta);
                pthread_mutex_unlock(&e->send_lock);
            }
            if (rrc == CURLE_AGAIN) {
                sleep_ms_interruptible(e, 20u);
                continue;
            }
            if (rrc != CURLE_OK) {
                if (atomic_load(&e->running)) set_error(e, curl_easy_strerror(rrc));
                break;
            }
            if (meta && (meta->flags & CURLWS_CLOSE)) {
                break;
            }
            accum += rlen;
            bool complete = !meta || (meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT));
            if (complete && accum > 0) {
                if (meta && (meta->flags & CURLWS_BINARY)) {
                    if (logana_stream_hub_ingest(e->mgr->hub, LOGANA_TRANSPORT_WS,
                                                 e->format == LOGANA_FMT_AUTO ? LOGANA_FMT_PROTOBUF : e->format,
                                                 frame_buf, accum, NULL) == 0) {
                        atomic_fetch_add(&e->received, 1);
                    }
                } else {
                    ingest_text_lines(e, LOGANA_TRANSPORT_WS, frame_buf, accum);
                }
                accum = 0;
            } else if (accum >= LOGANA_STREAM_MAX_PAYLOAD) {
                accum = 0;
            }
        }

        pthread_mutex_lock(&e->send_lock);
        e->active_curl = NULL;
        pthread_mutex_unlock(&e->send_lock);
        curl_easy_cleanup(curl);
        if (atomic_load(&e->running)) {
            sleep_ms_interruptible(e, 1500u);
        }
    }

    free(frame_buf);
    atomic_store(&e->state, LOGANA_SRC_STATE_STOPPED);
    return NULL;
}

/* ── 3. Outbound Raw TCP client (connects to external tcp://host:port) ────── */

static ssize_t recv_exact_fd(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r <= 0) return r;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static void *tcp_pull_worker(void *arg) {
    logana_source_entry_t *e = (logana_source_entry_t *)arg;
    char host[256] = {0}, port[16] = {0};
    if (!parse_host_port(e->url + 6, host, sizeof(host), port, sizeof(port))) {
        set_error(e, "invalid tcp://host:port");
        return NULL;
    }

    uint8_t *buf = malloc(LOGANA_STREAM_MAX_PAYLOAD + 1);
    if (!buf) {
        set_error(e, "oom");
        return NULL;
    }

    while (atomic_load(&e->running)) {
        atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTING);

        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
            set_error(e, "DNS resolve failed");
            sleep_ms_interruptible(e, 2000u);
            continue;
        }

        int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
            if (fd >= 0) close(fd);
            freeaddrinfo(res);
            set_error(e, strerror(errno));
            sleep_ms_interruptible(e, 2000u);
            continue;
        }
        freeaddrinfo(res);

        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        e->sock_fd = fd;
        atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTED);
        e->last_error[0] = '\0';

        size_t used = 0;
        bool mode_detected = false;
        bool length_prefixed = false;

        while (atomic_load(&e->running)) {
            if (!mode_detected) {
                uint8_t peek[4];
                ssize_t p = recv(fd, peek, sizeof(peek), MSG_PEEK);
                if (p < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                if (p <= 0) break;
                if (p >= 4 && peek[0] == 0x00 && peek[1] == 0x00) {
                    uint32_t cand = ((uint32_t)peek[2] << 8) | (uint32_t)peek[3];
                    if (cand > 0 && cand <= LOGANA_STREAM_MAX_PAYLOAD) length_prefixed = true;
                }
                mode_detected = true;
            }

            if (length_prefixed) {
                uint8_t hdr[4];
                ssize_t hr = recv_exact_fd(fd, hdr, 4);
                if (hr <= 0) break;
                uint32_t flen = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                                ((uint32_t)hdr[2] << 8)  |  (uint32_t)hdr[3];
                if (flen == 0 || flen > LOGANA_STREAM_MAX_PAYLOAD) break;
                if (recv_exact_fd(fd, buf, flen) != (ssize_t)flen) break;
                if (logana_stream_hub_ingest(e->mgr->hub, LOGANA_TRANSPORT_TCP, e->format, buf, flen, NULL) == 0) {
                    atomic_fetch_add(&e->received, 1);
                }
            } else {
                ssize_t r = recv(fd, buf + used, LOGANA_STREAM_MAX_PAYLOAD - used, 0);
                if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                if (r <= 0) break;
                used += (size_t)r;
                size_t start = 0;
                for (size_t i = 0; i < used; ++i) {
                    if (buf[i] == '\n') {
                        size_t ll = i - start;
                        if (ll > 0 && buf[start + ll - 1] == '\r') ll--;
                        if (ll > 0 && logana_stream_hub_ingest(e->mgr->hub, LOGANA_TRANSPORT_TCP, e->format,
                                                               buf + start, ll, NULL) == 0) {
                            atomic_fetch_add(&e->received, 1);
                        }
                        start = i + 1;
                    }
                }
                if (start > 0) {
                    memmove(buf, buf + start, used - start);
                    used -= start;
                } else if (used >= LOGANA_STREAM_MAX_PAYLOAD) {
                    used = 0;
                }
            }
        }

        if (!length_prefixed && used > 0) {
            ingest_text_lines(e, LOGANA_TRANSPORT_TCP, buf, used);
        }
        close(fd);
        e->sock_fd = -1;
        if (atomic_load(&e->running)) sleep_ms_interruptible(e, 1500u);
    }

    free(buf);
    atomic_store(&e->state, LOGANA_SRC_STATE_STOPPED);
    return NULL;
}

/* ── 4. Targeted UDP listener (udp://bind_host:port) ──────────────────────── */

static void *udp_pull_worker(void *arg) {
    logana_source_entry_t *e = (logana_source_entry_t *)arg;
    char host[256] = {0}, port[16] = {0};
    if (!parse_host_port(e->url + 6, host, sizeof(host), port, sizeof(port))) {
        set_error(e, "invalid udp://host:port");
        return NULL;
    }

    int pnum = atoi(port);
    if (pnum <= 0 || pnum > 65535) {
        set_error(e, "invalid udp port");
        return NULL;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        set_error(e, strerror(errno));
        return NULL;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)pnum);
    if (strcmp(host, "0.0.0.0") == 0 || strcmp(host, "*") == 0) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        set_error(e, strerror(errno));
        close(fd);
        return NULL;
    }

    e->sock_fd = fd;
    atomic_store(&e->state, LOGANA_SRC_STATE_CONNECTED);

    uint8_t *buf = malloc(LOGANA_STREAM_MAX_PAYLOAD);
    if (buf) {
        while (atomic_load(&e->running)) {
            struct sockaddr_in src;
            socklen_t slen = sizeof(src);
            ssize_t n = recvfrom(fd, buf, LOGANA_STREAM_MAX_PAYLOAD, 0, (struct sockaddr *)&src, &slen);
            if (n <= 0) continue;
            ingest_text_lines(e, LOGANA_TRANSPORT_UDP, buf, (size_t)n);
        }
        free(buf);
    }

    close(fd);
    e->sock_fd = -1;
    atomic_store(&e->state, LOGANA_SRC_STATE_STOPPED);
    return NULL;
}

/* ── Manager lifecycle & API ──────────────────────────────────────────────── */

void logana_sources_init(logana_source_manager_t *mgr, logana_stream_hub_t *hub) {
    memset(mgr, 0, sizeof(*mgr));
    mgr->hub = hub;
    mgr->next_id = 1;
    pthread_mutex_init(&mgr->lock, NULL);
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        mgr->entries[i].sock_fd = -1;
        pthread_mutex_init(&mgr->entries[i].send_lock, NULL);
    }
}

uint64_t logana_sources_add(logana_source_manager_t *mgr,
                            const char *url,
                            logana_stream_format_t format,
                            uint32_t interval_ms,
                            char *err_buf, size_t err_cap) {
    if (!mgr || !url || !*url) {
        if (err_buf) snprintf(err_buf, err_cap, "url is required");
        return 0;
    }

    logana_source_kind_t kind;
    if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) kind = LOGANA_SRC_HTTP;
    else if (strncmp(url, "ws://", 5) == 0 || strncmp(url, "wss://", 6) == 0) kind = LOGANA_SRC_WS;
    else if (strncmp(url, "tcp://", 6) == 0) kind = LOGANA_SRC_TCP;
    else if (strncmp(url, "udp://", 6) == 0) kind = LOGANA_SRC_UDP;
    else {
        if (err_buf) snprintf(err_buf, err_cap, "unsupported scheme (use ws://, wss://, http://, https://, tcp://, udp://)");
        return 0;
    }

    if (!ssrf_validate_url(url, err_buf, err_cap)) {
        return 0;
    }

    if (interval_ms == 0) interval_ms = 1000u;
    if (interval_ms < 100u) interval_ms = 100u;

    pthread_mutex_lock(&mgr->lock);
    logana_source_entry_t *slot = NULL;
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        if (!mgr->entries[i].in_use) {
            slot = &mgr->entries[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&mgr->lock);
        if (err_buf) snprintf(err_buf, err_cap, "max sources reached");
        return 0;
    }

    memset(slot, 0, sizeof(*slot));
    slot->id = mgr->next_id++;
    slot->in_use = true;
    slot->kind = kind;
    slot->format = format;
    slot->interval_ms = interval_ms;
    slot->sock_fd = -1;
    slot->active_curl = NULL;
    slot->mgr = mgr;
    snprintf(slot->url, sizeof(slot->url), "%s", url);
    atomic_init(&slot->state, LOGANA_SRC_STATE_CONNECTING);
    atomic_init(&slot->running, true);
    atomic_init(&slot->received, 0);
    atomic_init(&slot->errors, 0);

    void *(*fn)(void *) = kind == LOGANA_SRC_HTTP ? http_pull_worker
                        : kind == LOGANA_SRC_WS   ? ws_pull_worker
                        : kind == LOGANA_SRC_TCP  ? tcp_pull_worker
                                                  : udp_pull_worker;

    if (pthread_create(&slot->thread, NULL, fn, slot) != 0) {
        slot->in_use = false;
        pthread_mutex_unlock(&mgr->lock);
        if (err_buf) snprintf(err_buf, err_cap, "failed to spawn worker");
        return 0;
    }
    slot->started = true;
    uint64_t id = slot->id;
    pthread_mutex_unlock(&mgr->lock);
    fprintf(stderr, "[sources] connected #%llu (%s) -> %s\n",
            (unsigned long long)id, source_kind_name(kind), url);
    return id;
}

bool logana_sources_remove(logana_source_manager_t *mgr, uint64_t id) {
    pthread_mutex_lock(&mgr->lock);
    logana_source_entry_t *slot = NULL;
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        if (mgr->entries[i].in_use && mgr->entries[i].id == id) {
            slot = &mgr->entries[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&mgr->lock);
        return false;
    }
    atomic_store(&slot->running, false);
    if (slot->sock_fd >= 0) shutdown(slot->sock_fd, SHUT_RDWR);
    pthread_t th = slot->thread;
    bool started = slot->started;
    pthread_mutex_unlock(&mgr->lock);

    if (started) pthread_join(th, NULL);

    pthread_mutex_lock(&mgr->lock);
    slot->in_use = false;
    slot->started = false;
    pthread_mutex_unlock(&mgr->lock);
    return true;
}

int logana_sources_send(logana_source_manager_t *mgr, uint64_t id,
                        const uint8_t *data, size_t len, bool is_binary,
                        char *err_buf, size_t err_cap) {
    if (!mgr || id == 0 || !data || len == 0 || len > LOGANA_STREAM_MAX_PAYLOAD) {
        if (err_buf) snprintf(err_buf, err_cap, "invalid send parameters");
        return -1;
    }

    pthread_mutex_lock(&mgr->lock);
    logana_source_entry_t *e = NULL;
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        if (mgr->entries[i].in_use && mgr->entries[i].id == id) {
            e = &mgr->entries[i];
            break;
        }
    }
    if (!e) {
        pthread_mutex_unlock(&mgr->lock);
        if (err_buf) snprintf(err_buf, err_cap, "source not found");
        return -1;
    }

    logana_source_kind_t kind = e->kind;
    char url[512];
    snprintf(url, sizeof(url), "%s", e->url);
    int fd = e->sock_fd;
    pthread_mutex_unlock(&mgr->lock);

    if (kind == LOGANA_SRC_HTTP) {
        CURL *curl = curl_easy_init();
        if (!curl) {
            if (err_buf) snprintf(err_buf, err_cap, "curl init failed");
            return -1;
        }
        struct curl_slist *hdrs = NULL;
        hdrs = curl_slist_append(hdrs, is_binary ? "Content-Type: application/x-protobuf" : "Content-Type: text/plain");
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, data);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)len);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
        CURLcode rc = curl_easy_perform(curl);
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);
        if (rc != CURLE_OK || code >= 400) {
            if (err_buf) snprintf(err_buf, err_cap, rc != CURLE_OK ? curl_easy_strerror(rc) : "HTTP error");
            return -1;
        }
        return 0;
    }

    if (kind == LOGANA_SRC_WS) {
        pthread_mutex_lock(&e->send_lock);
        CURL *ws_curl = (CURL *)e->active_curl;
        if (!ws_curl) {
            pthread_mutex_unlock(&e->send_lock);
            if (err_buf) snprintf(err_buf, err_cap, "ws source not connected");
            return -1;
        }
        size_t sent = 0;
        CURLcode rc = curl_ws_send(ws_curl, data, len, &sent, 0, is_binary ? CURLWS_BINARY : CURLWS_TEXT);
        pthread_mutex_unlock(&e->send_lock);
        if (rc != CURLE_OK) {
            if (err_buf) snprintf(err_buf, err_cap, "%s", curl_easy_strerror(rc));
            return -1;
        }
        return 0;
    }

    if (kind == LOGANA_SRC_TCP) {
        if (fd < 0) {
            if (err_buf) snprintf(err_buf, err_cap, "tcp source not connected");
            return -1;
        }
        ssize_t r = -1;
        pthread_mutex_lock(&e->send_lock);
        if (is_binary) {
            uint8_t hdr[4] = {
                (uint8_t)((len >> 24) & 0xFF),
                (uint8_t)((len >> 16) & 0xFF),
                (uint8_t)((len >> 8) & 0xFF),
                (uint8_t)(len & 0xFF),
            };
            r = send(fd, hdr, 4, MSG_NOSIGNAL);
            if (r == 4) r = send(fd, data, len, MSG_NOSIGNAL);
        } else {
            r = send(fd, data, len, MSG_NOSIGNAL);
            if (r >= 0 && data[len - 1] != '\n') (void)send(fd, "\n", 1, MSG_NOSIGNAL);
        }
        pthread_mutex_unlock(&e->send_lock);
        if (r < 0) {
            if (err_buf) snprintf(err_buf, err_cap, "%s", strerror(errno));
            return -1;
        }
        return 0;
    }

    if (kind == LOGANA_SRC_UDP) {
        char host[256] = {0}, port[16] = {0};
        if (!parse_host_port(url + 6, host, sizeof(host), port, sizeof(port))) {
            if (err_buf) snprintf(err_buf, err_cap, "invalid udp target");
            return -1;
        }
        int pnum = atoi(port);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)pnum);
        if (strcmp(host, "0.0.0.0") == 0 || strcmp(host, "*") == 0) {
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        } else if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        }
        int sfd = socket(AF_INET, SOCK_DGRAM, 0);
        if (sfd < 0) {
            if (err_buf) snprintf(err_buf, err_cap, "%s", strerror(errno));
            return -1;
        }
        ssize_t n = sendto(sfd, data, len, 0, (struct sockaddr *)&addr, sizeof(addr));
        close(sfd);
        if (n < 0) {
            if (err_buf) snprintf(err_buf, err_cap, "%s", strerror(errno));
            return -1;
        }
        return 0;
    }

    return -1;
}

void logana_sources_stop_all(logana_source_manager_t *mgr) {
    pthread_mutex_lock(&mgr->lock);
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        if (mgr->entries[i].in_use) {
            atomic_store(&mgr->entries[i].running, false);
            if (mgr->entries[i].sock_fd >= 0) shutdown(mgr->entries[i].sock_fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&mgr->lock);

    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        if (mgr->entries[i].in_use && mgr->entries[i].started) {
            pthread_join(mgr->entries[i].thread, NULL);
            mgr->entries[i].started = false;
            mgr->entries[i].in_use = false;
        }
        pthread_mutex_destroy(&mgr->entries[i].send_lock);
    }
    pthread_mutex_destroy(&mgr->lock);
}

char *logana_sources_list_json(logana_source_manager_t *mgr) {
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();

    pthread_mutex_lock(&mgr->lock);
    for (size_t i = 0; i < LOGANA_MAX_SOURCES; ++i) {
        const logana_source_entry_t *e = &mgr->entries[i];
        if (!e->in_use) continue;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", (double)e->id);
        cJSON_AddStringToObject(item, "url", e->url);
        cJSON_AddStringToObject(item, "protocol", source_kind_name(e->kind));
        cJSON_AddStringToObject(item, "format", logana_stream_format_name(e->format));
        cJSON_AddNumberToObject(item, "intervalMs", (double)e->interval_ms);
        cJSON_AddStringToObject(item, "state", source_state_name(atomic_load(&e->state)));
        cJSON_AddNumberToObject(item, "received", (double)atomic_load(&e->received));
        cJSON_AddNumberToObject(item, "errors", (double)atomic_load(&e->errors));
        cJSON_AddStringToObject(item, "lastError", e->last_error);
        cJSON_AddItemToArray(arr, item);
    }
    pthread_mutex_unlock(&mgr->lock);

    cJSON_AddItemToObject(root, "sources", arr);
    char *raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}
