#include "logana/server.h"
#include "logana/logana.h"
#include "logana/proto_schema.h"
#include "logana/source_puller.h"
#include "logana/stream_hub.h"
#include "logana/tsdb.h"

#include <cjson/cJSON.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/http3.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/query.h>

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static logana_engine_t *g_engine = NULL;
static logana_stream_hub_t g_stream_hub;
static logana_source_manager_t g_sources;
static logana_tsdb_t g_tsdb;
static cwist_http3_context *g_h3_ctx = NULL;
static uint16_t g_h3_port = 0;

typedef struct {
    int udp_fd;
    cwist_http3_context *ctx;
} logana_h3_thread_args_t;

static void logana_route_request(cwist_http_request *req, cwist_http_response *res);

static void logana_http3_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    if (!req || !res) return;
    logana_route_request(req, res);
}

static void *logana_http3_thread_main(void *arg) {
    logana_h3_thread_args_t *h3 = (logana_h3_thread_args_t *)arg;
    cwist_http3_server_loop(h3->udp_fd, h3->ctx, logana_http3_handler, NULL);
    return NULL;
}

static int logana_make_udp_socket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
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

static char *logana_cjson_to_string(cJSON *json);
static void logana_set_response(cwist_http_response *res, cwist_http_status_t status, const char *content_type, const char *body);
static void logana_send_json(cwist_http_response *res, cwist_http_status_t status, char *json);
static void logana_send_error(cwist_http_response *res, cwist_http_status_t status, const char *message);

static uint16_t logana_env_port(const char *name, uint16_t fallback) {
    const char *raw = getenv(name);
    if (!raw || !*raw) return fallback;
    int val = atoi(raw);
    if (val <= 0 || val > 65535) return fallback;
    return (uint16_t)val;
}

static logana_stream_format_t logana_format_from_http(cwist_http_request *req) {
    char *ct = req && req->headers ? cwist_http_header_get(req->headers, "Content-Type") : NULL;
    if (ct) {
        if (strstr(ct, "xml")) return LOGANA_FMT_XML;
        if (strstr(ct, "protobuf") || strstr(ct, "octet-stream")) return LOGANA_FMT_PROTOBUF;
        if (strstr(ct, "json")) return LOGANA_FMT_JSON;
        if (strstr(ct, "text/plain")) return LOGANA_FMT_AUTO;
    }
    return LOGANA_FMT_AUTO;
}

static void logana_handle_stream_stats(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char *json = logana_stream_hub_stats_json(&g_stream_hub);
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_stream_ingest(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data || req->body->size == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "empty body");
        return;
    }

    const uint8_t *data = (const uint8_t *)req->body->data;
    size_t len = req->body->size;
    logana_stream_format_t hint = logana_format_from_http(req);
    size_t ingested = 0;

    if (hint == LOGANA_FMT_PROTOBUF) {
        if (logana_stream_hub_ingest(&g_stream_hub, LOGANA_TRANSPORT_HTTP, hint, data, len, NULL) == 0) {
            ingested = 1;
        }
    } else if (hint == LOGANA_FMT_XML) {
        if (logana_stream_hub_ingest(&g_stream_hub, LOGANA_TRANSPORT_HTTP, hint, data, len, NULL) == 0) {
            ingested = 1;
        }
    } else {
        /* Try single record first; if multi-line NDJSON/KV, split by '\n' */
        if (logana_stream_hub_ingest(&g_stream_hub, LOGANA_TRANSPORT_HTTP, hint, data, len, NULL) == 0) {
            ingested = 1;
        } else {
            size_t start = 0;
            for (size_t i = 0; i < len; ++i) {
                if (data[i] == '\n') {
                    size_t l = i - start;
                    if (l > 0 && data[start + l - 1] == '\r') l--;
                    if (l > 0 && logana_stream_hub_ingest(&g_stream_hub, LOGANA_TRANSPORT_HTTP, hint, data + start, l, NULL) == 0) {
                        ingested++;
                    }
                    start = i + 1;
                }
            }
            if (start < len) {
                size_t l = len - start;
                if (l > 0 && data[start + l - 1] == '\r') l--;
                if (l > 0 && logana_stream_hub_ingest(&g_stream_hub, LOGANA_TRANSPORT_HTTP, hint, data + start, l, NULL) == 0) {
                    ingested++;
                }
            }
        }
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", ingested > 0);
    cJSON_AddNumberToObject(out, "ingested", (double)ingested);
    char *json = logana_cjson_to_string(out);
    cJSON_Delete(out);
    logana_send_json(res, ingested > 0 ? CWIST_HTTP_OK : CWIST_HTTP_BAD_REQUEST, json);
}

static bool logana_get_query_param(cwist_http_request *req, const char *key, char *out, size_t cap) {
    if (!req || !req->query_params || !key || !out || cap == 0) return false;
    const char *v = cwist_query_map_get(req->query_params, key);
    if (!v || !*v) return false;
    snprintf(out, cap, "%s", v);
    return true;
}

static void logana_handle_stream_history(cwist_http_request *req, cwist_http_response *res) {
    char key_buf[64] = {0};
    char from_buf[32] = {0};
    char to_buf[32] = {0};
    char limit_buf[32] = {0};

    logana_get_query_param(req, "key", key_buf, sizeof(key_buf));
    uint64_t from_ms = logana_get_query_param(req, "from", from_buf, sizeof(from_buf))
        ? (uint64_t)strtoull(from_buf, NULL, 10) : 0;
    uint64_t to_ms = logana_get_query_param(req, "to", to_buf, sizeof(to_buf))
        ? (uint64_t)strtoull(to_buf, NULL, 10) : 0;
    size_t limit = logana_get_query_param(req, "limit", limit_buf, sizeof(limit_buf))
        ? (size_t)strtoul(limit_buf, NULL, 10) : 500u;

    char *json = logana_tsdb_query_metrics_json(&g_tsdb, key_buf[0] ? key_buf : NULL, from_ms, to_ms, limit);
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_stream_logs(cwist_http_request *req, cwist_http_response *res) {
    char q_buf[128] = {0};
    char limit_buf[32] = {0};
    logana_get_query_param(req, "q", q_buf, sizeof(q_buf));
    size_t limit = logana_get_query_param(req, "limit", limit_buf, sizeof(limit_buf))
        ? (size_t)strtoul(limit_buf, NULL, 10) : 100u;

    char *json = logana_tsdb_search_logs_json(&g_tsdb, q_buf[0] ? q_buf : NULL, limit);
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_tsdb_stats(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char *json = logana_tsdb_stats_json(&g_tsdb);
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_schema_get(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char *json = logana_proto_schema_to_json();
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_schema_proto(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data || req->body->size == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "empty .proto body");
        return;
    }
    int count = logana_proto_schema_load_text(req->body->data, req->body->size);
    if (count < 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "no valid message fields found");
        return;
    }
    char *json = logana_proto_schema_to_json();
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_sources_list(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char *json = logana_sources_list_json(&g_sources);
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_handle_sources_add(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data || req->body->size == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "json body with url is required");
        return;
    }
    cJSON *body = cJSON_ParseWithLength(req->body->data, req->body->size);
    if (!body || !cJSON_IsObject(body)) {
        if (body) cJSON_Delete(body);
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid json body");
        return;
    }
    cJSON *url = cJSON_GetObjectItemCaseSensitive(body, "url");
    cJSON *fmt = cJSON_GetObjectItemCaseSensitive(body, "format");
    cJSON *interval = cJSON_GetObjectItemCaseSensitive(body, "intervalMs");
    if (!cJSON_IsString(url) || !url->valuestring || !url->valuestring[0]) {
        cJSON_Delete(body);
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "url is required");
        return;
    }

    logana_stream_format_t fhint = (cJSON_IsString(fmt) && fmt->valuestring)
        ? logana_stream_parse_format_hint(fmt->valuestring)
        : LOGANA_FMT_AUTO;
    uint32_t iv = (cJSON_IsNumber(interval) && interval->valuedouble > 0)
        ? (uint32_t)interval->valuedouble
        : 1000u;

    char err_msg[160] = {0};
    uint64_t id = logana_sources_add(&g_sources, url->valuestring, fhint, iv, err_msg, sizeof(err_msg));
    cJSON_Delete(body);

    if (id == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, err_msg[0] ? err_msg : "failed to add source");
        return;
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "id", (double)id);
    cJSON_AddBoolToObject(out, "ok", true);
    char *json = logana_cjson_to_string(out);
    cJSON_Delete(out);
    logana_send_json(res, CWIST_HTTP_CREATED, json);
}

static void logana_handle_sources_send(cwist_http_request *req, cwist_http_response *res) {
    const char *path = req->path && req->path->data ? req->path->data : "";
    const char *prefix = "/sources/";
    const char *suffix = "/send";
    size_t plen = strlen(prefix), slen = strlen(suffix), len = strlen(path);
    if (len <= plen + slen || strncmp(path, prefix, plen) != 0 || strcmp(path + len - slen, suffix) != 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid send path");
        return;
    }
    char id_buf[32] = {0};
    size_t id_len = len - plen - slen;
    if (id_len >= sizeof(id_buf)) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid source id");
        return;
    }
    memcpy(id_buf, path + plen, id_len);
    uint64_t id = (uint64_t)strtoull(id_buf, NULL, 10);
    if (id == 0 || !req->body || !req->body->data || req->body->size == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "body is required");
        return;
    }
    char *ct = req->headers ? cwist_http_header_get(req->headers, "Content-Type") : NULL;
    bool is_binary = ct && (strstr(ct, "protobuf") || strstr(ct, "octet-stream"));
    char err_msg[160] = {0};
    if (logana_sources_send(&g_sources, id, (const uint8_t *)req->body->data, req->body->size, is_binary, err_msg, sizeof(err_msg)) != 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, err_msg[0] ? err_msg : "send failed");
        return;
    }
    logana_set_response(res, CWIST_HTTP_OK, "application/json", "{\"ok\":true}");
}

static void logana_handle_sources_delete(cwist_http_request *req, cwist_http_response *res) {
    const char *path = req->path && req->path->data ? req->path->data : "";
    const char *prefix = "/sources/";
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid source id");
        return;
    }
    uint64_t id = (uint64_t)strtoull(path + strlen(prefix), NULL, 10);
    if (id == 0 || !logana_sources_remove(&g_sources, id)) {
        logana_send_error(res, CWIST_HTTP_NOT_FOUND, "source not found");
        return;
    }
    logana_set_response(res, CWIST_HTTP_OK, "application/json", "{\"ok\":true}");
}

static void logana_handle_schema_descriptor(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data || req->body->size == 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "empty descriptor body");
        return;
    }
    int count = logana_proto_schema_load_descriptor_set((const uint8_t *)req->body->data, req->body->size);
    if (count < 0) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid FileDescriptorSet binary");
        return;
    }
    char *json = logana_proto_schema_to_json();
    logana_send_json(res, CWIST_HTTP_OK, json);
}

static void logana_signal_handler(int signo) {
    if (g_engine) g_engine->shutting_down = true;
    if (g_h3_ctx) __atomic_store_n(&g_h3_ctx->running, 0, __ATOMIC_RELEASE);
    (void)signo;
}

static const char *logana_http_status_text(cwist_http_status_t status) {
    switch (status) {
        case CWIST_HTTP_OK: return "OK";
        case CWIST_HTTP_CREATED: return "Created";
        case CWIST_HTTP_BAD_REQUEST: return "Bad Request";
        case CWIST_HTTP_NOT_FOUND: return "Not Found";
        case CWIST_HTTP_INTERNAL_ERROR: return "Internal Server Error";
        case CWIST_HTTP_SERVICE_UNAVAILABLE: return "Service Unavailable";
        default: return "OK";
    }
}

static void logana_free_response_body(const void *ptr, size_t len, void *ctx) {
    (void)len;
    (void)ctx;
    free((void *)ptr);
}

static void logana_set_response(cwist_http_response *res, cwist_http_status_t status, const char *content_type, const char *body) {
    res->status_code = status;
    cwist_sstring_assign(res->status_text, (char *)logana_http_status_text(status));
    cwist_http_header_add(&res->headers, "Content-Type", content_type);
    cwist_sstring_assign_len(res->body, body ? body : "", body ? strlen(body) : 0);
}

static void logana_set_owned_response(cwist_http_response *res, cwist_http_status_t status, const char *content_type, char *body) {
    if (!body) {
        logana_set_response(res, CWIST_HTTP_INTERNAL_ERROR, "application/json", "{\"error\":\"response encode failed\"}");
        return;
    }

    res->status_code = status;
    cwist_sstring_assign(res->status_text, (char *)logana_http_status_text(status));
    cwist_http_header_add(&res->headers, "Content-Type", content_type);
    cwist_http_response_set_body_ptr_managed(res, body, strlen(body), logana_free_response_body, NULL);
}

static char *logana_cjson_to_string(cJSON *json) {
    char *rendered = cJSON_PrintUnformatted(json);
    if (!rendered) return NULL;
    char *copy = strdup(rendered);
    cJSON_free(rendered);
    return copy;
}

static void logana_send_json(cwist_http_response *res, cwist_http_status_t status, char *json) {
    logana_set_owned_response(res, status, "application/json", json);
}

static void logana_send_error(cwist_http_response *res, cwist_http_status_t status, const char *message) {
    cJSON *json = cJSON_CreateObject();
    if (!json) {
        logana_set_response(res, CWIST_HTTP_INTERNAL_ERROR, "application/json", "{\"error\":\"oom\"}");
        return;
    }
    cJSON_AddStringToObject(json, "error", message);
    char *rendered = logana_cjson_to_string(json);
    cJSON_Delete(json);
    logana_send_json(res, status, rendered);
}

static bool logana_parse_job_id(const char *value, uint64_t *out) {
    if (!value || !*value || !out) return false;
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    *out = (uint64_t)parsed;
    return true;
}

static logana_algorithm_t logana_parse_algorithm_json(const cJSON *body) {
    const cJSON *algorithm = cJSON_GetObjectItemCaseSensitive((cJSON *)body, "algorithm");
    if (cJSON_IsString(algorithm) && algorithm->valuestring && algorithm->valuestring[0] != '\0') {
        return logana_parse_algorithm(algorithm->valuestring);
    }
    return LOGANA_ALGO_DBSCAN;
}

static const cJSON *logana_json_option_object(const cJSON *body) {
    const cJSON *options = cJSON_GetObjectItemCaseSensitive((cJSON *)body, "options");
    return cJSON_IsObject(options) ? options : body;
}

static logana_cluster_options_t logana_parse_cluster_options_json(const cJSON *body) {
    logana_cluster_options_t options = {0};
    const cJSON *root = logana_json_option_object(body);

    /* DBSCAN (may be nested under "dbscan" or flat for backward compat) */
    const cJSON *dbscan = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "dbscan");
    const cJSON *dbscan_root = cJSON_IsObject(dbscan) ? dbscan : root;

    const cJSON *eps = cJSON_GetObjectItemCaseSensitive((cJSON *)dbscan_root, "eps");
    if (!eps) eps = cJSON_GetObjectItemCaseSensitive((cJSON *)dbscan_root, "dbscan_eps");
    if (cJSON_IsNumber(eps) && eps->valuedouble > 0.0) {
        options.dbscan_eps = eps->valuedouble;
        options.has_dbscan_eps = true;
    }

    const cJSON *min_samples = cJSON_GetObjectItemCaseSensitive((cJSON *)dbscan_root, "minSamples");
    if (!min_samples) min_samples = cJSON_GetObjectItemCaseSensitive((cJSON *)dbscan_root, "min_samples");
    if (!min_samples) min_samples = cJSON_GetObjectItemCaseSensitive((cJSON *)dbscan_root, "dbscan_min_samples");
    if (cJSON_IsNumber(min_samples) && min_samples->valuedouble >= 1.0) {
        options.dbscan_min_samples = (size_t)min_samples->valuedouble;
        options.has_dbscan_min_samples = true;
    }

    /* BIRCH */
    const cJSON *birch = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "birch");
    if (cJSON_IsObject(birch)) {
        const cJSON *threshold = cJSON_GetObjectItemCaseSensitive((cJSON *)birch, "threshold");
        if (cJSON_IsNumber(threshold) && threshold->valuedouble > 0.0) {
            options.birch_threshold = threshold->valuedouble;
            options.has_birch_threshold = true;
        }
    }

    /* GMM */
    const cJSON *gmm = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "gmm");
    if (cJSON_IsObject(gmm)) {
        const cJSON *max_components = cJSON_GetObjectItemCaseSensitive((cJSON *)gmm, "maxComponents");
        if (cJSON_IsNumber(max_components) && max_components->valuedouble >= 1.0) {
            options.gmm_max_components = (size_t)max_components->valuedouble;
            options.has_gmm_max_components = true;
        }
        const cJSON *em_iterations = cJSON_GetObjectItemCaseSensitive((cJSON *)gmm, "emIterations");
        if (cJSON_IsNumber(em_iterations) && em_iterations->valuedouble >= 1.0) {
            options.gmm_em_iterations = (size_t)em_iterations->valuedouble;
            options.has_gmm_em_iterations = true;
        }
    }

    /* K-means++ */
    const cJSON *kmeans = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "kmeans");
    if (cJSON_IsObject(kmeans)) {
        const cJSON *max_k = cJSON_GetObjectItemCaseSensitive((cJSON *)kmeans, "maxK");
        if (cJSON_IsNumber(max_k) && max_k->valuedouble >= 1.0) {
            options.kmeans_max_k = (size_t)max_k->valuedouble;
            options.has_kmeans_max_k = true;
        }
        const cJSON *n_init = cJSON_GetObjectItemCaseSensitive((cJSON *)kmeans, "nInit");
        if (cJSON_IsNumber(n_init) && n_init->valuedouble >= 1.0) {
            options.kmeans_n_init = (size_t)n_init->valuedouble;
            options.has_kmeans_n_init = true;
        }
        const cJSON *iterations = cJSON_GetObjectItemCaseSensitive((cJSON *)kmeans, "iterations");
        if (cJSON_IsNumber(iterations) && iterations->valuedouble >= 1.0) {
            options.kmeans_iterations = (size_t)iterations->valuedouble;
            options.has_kmeans_iterations = true;
        }
    }

    /* Mean Shift */
    const cJSON *mean_shift = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "meanShift");
    if (cJSON_IsObject(mean_shift)) {
        const cJSON *bandwidth = cJSON_GetObjectItemCaseSensitive((cJSON *)mean_shift, "bandwidth");
        if (cJSON_IsNumber(bandwidth) && bandwidth->valuedouble > 0.0) {
            options.mean_shift_bandwidth = bandwidth->valuedouble;
            options.has_mean_shift_bandwidth = true;
        }
        const cJSON *ms_iterations = cJSON_GetObjectItemCaseSensitive((cJSON *)mean_shift, "iterations");
        if (cJSON_IsNumber(ms_iterations) && ms_iterations->valuedouble >= 1.0) {
            options.mean_shift_iterations = (size_t)ms_iterations->valuedouble;
            options.has_mean_shift_iterations = true;
        }
    }

    /* Agglomerative */
    const cJSON *agglomerative = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "agglomerative");
    if (cJSON_IsObject(agglomerative)) {
        const cJSON *target_clusters = cJSON_GetObjectItemCaseSensitive((cJSON *)agglomerative, "targetClusters");
        if (cJSON_IsNumber(target_clusters) && target_clusters->valuedouble >= 1.0) {
            options.agglomerative_target_clusters = (size_t)target_clusters->valuedouble;
            options.has_agglomerative_target_clusters = true;
        }
    }

    return options;
}

static void logana_handle_ingest(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "payload is required");
        return;
    }

    cJSON *body = cJSON_ParseWithLength(req->body->data, req->body->size);
    if (!body || !cJSON_IsObject(body)) {
        if (body) cJSON_Delete(body);
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid json body");
        return;
    }

    cJSON *payload = cJSON_GetObjectItemCaseSensitive(body, "payload");
    if (!cJSON_IsString(payload) || !payload->valuestring || payload->valuestring[0] == '\0') {
        cJSON_Delete(body);
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "payload is required");
        return;
    }

    logana_job_t *job = logana_engine_submit(
        g_engine,
        payload->valuestring,
        strlen(payload->valuestring),
        logana_parse_algorithm_json(body),
        logana_parse_cluster_options_json(body));
    cJSON_Delete(body);

    if (!job) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "submit failed");
        return;
    }

    cJSON *json = cJSON_CreateObject();
    if (!json) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "oom");
        return;
    }

    char job_id[32];
    snprintf(job_id, sizeof(job_id), "%llu", (unsigned long long)job->job_id);
    cJSON_AddStringToObject(json, "jobId", job_id);
    logana_job_status_t st = atomic_load_explicit(&job->status, memory_order_acquire);
    cJSON_AddStringToObject(json, "status", logana_status_name(st));
    char *rendered = logana_cjson_to_string(json);
    cJSON_Delete(json);
    logana_send_json(res, CWIST_HTTP_OK, rendered);
}

static const char *logana_extract_job_id_from_path(const char *path, const char *suffix, char *buffer, size_t buffer_size) {
    const char *prefix = "/jobs/";
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    size_t path_len = path ? strlen(path) : 0;
    if (!path || strncmp(path, prefix, prefix_len) != 0 || path_len <= prefix_len + suffix_len) return NULL;
    if (suffix_len > 0 && strcmp(path + path_len - suffix_len, suffix) != 0) return NULL;
    size_t id_len = path_len - prefix_len - suffix_len;
    if (id_len > 0 && path[prefix_len + id_len - 1] == '/') {
        id_len--; /* strip separator before suffix */
    }
    if (id_len == 0 || id_len + 1 > buffer_size) return NULL;
    memcpy(buffer, path + prefix_len, id_len);
    buffer[id_len] = '\0';
    return buffer;
}

static logana_job_t *logana_require_job(const char *raw_id, cwist_http_response *res) {
    uint64_t job_id = 0;
    if (!logana_parse_job_id(raw_id, &job_id)) {
        logana_send_error(res, CWIST_HTTP_BAD_REQUEST, "invalid job id");
        return NULL;
    }
    logana_job_t *job = logana_engine_find_job(g_engine, job_id);
    if (!job) {
        logana_send_error(res, CWIST_HTTP_NOT_FOUND, "job not found");
        return NULL;
    }
    return job;
}

static void logana_handle_status(cwist_http_request *req, cwist_http_response *res) {
    char raw_id[32];
    const char *path = req->path && req->path->data ? req->path->data : NULL;
    logana_job_t *job = logana_require_job(logana_extract_job_id_from_path(path, "/status", raw_id, sizeof(raw_id)), res);
    if (!job) return;
    logana_send_json(res, CWIST_HTTP_OK, logana_job_status_json(job));
    logana_job_unref(job);
}

static void logana_handle_result(cwist_http_request *req, cwist_http_response *res) {
    char raw_id[32];
    const char *path = req->path && req->path->data ? req->path->data : NULL;
    logana_job_t *job = logana_require_job(logana_extract_job_id_from_path(path, "", raw_id, sizeof(raw_id)), res);
    if (!job) return;
    logana_send_json(res, CWIST_HTTP_OK, logana_job_result_json(job));
    logana_job_unref(job);
}

static void logana_handle_report(cwist_http_request *req, cwist_http_response *res) {
    char raw_id[32];
    const char *path = req->path && req->path->data ? req->path->data : NULL;
    logana_job_t *job = logana_require_job(logana_extract_job_id_from_path(path, "/view", raw_id, sizeof(raw_id)), res);
    if (!job) return;
    char *html = logana_job_report_page(job);
    if (!html) {
        logana_send_error(res, CWIST_HTTP_INTERNAL_ERROR, "report render failed");
        logana_job_unref(job);
        return;
    }
    logana_set_owned_response(res, CWIST_HTTP_OK, "text/html; charset=utf-8", html);
    logana_job_unref(job);
}

static void logana_handle_root(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    logana_set_response(
        res,
        CWIST_HTTP_OK,
        "text/html; charset=utf-8",
        "<!doctype html><html><head><meta charset='utf-8'><title>Logana Engine</title>"
        "<style>body{font-family:IBM Plex Sans,Noto Sans KR,sans-serif;background:#f3ede2;color:#171311;"
        "padding:32px;line-height:1.6}code{background:#fffaf1;padding:2px 6px;border-radius:8px}</style></head>"
        "<body><h1>Logana Engine</h1><p>CWIST HTTP/SSR server is active.</p>"
        "<p>Use <code>POST /ingest</code>, <code>GET /jobs/:id/status</code>, <code>GET /jobs/:id</code>, or "
        "<code>GET /jobs/:id/view</code>.</p></body></html>");
}

static void logana_route_request(cwist_http_request *req, cwist_http_response *res) {
    const char *path = req->path && req->path->data ? req->path->data : "/";
    if (req->method == CWIST_HTTP_GET && strcmp(path, "/") == 0) logana_handle_root(req, res);
    else if (req->method == CWIST_HTTP_POST && strcmp(path, "/ingest/stream") == 0) logana_handle_stream_ingest(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/stream/stats") == 0) logana_handle_stream_stats(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/stream/history") == 0) logana_handle_stream_history(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/stream/logs") == 0) logana_handle_stream_logs(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/stream/tsdb/stats") == 0) logana_handle_tsdb_stats(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/schema/proto") == 0) logana_handle_schema_get(req, res);
    else if (req->method == CWIST_HTTP_POST && strcmp(path, "/schema/proto") == 0) logana_handle_schema_proto(req, res);
    else if (req->method == CWIST_HTTP_POST && strcmp(path, "/schema/descriptor") == 0) logana_handle_schema_descriptor(req, res);
    else if (req->method == CWIST_HTTP_GET && strcmp(path, "/sources") == 0) logana_handle_sources_list(req, res);
    else if (req->method == CWIST_HTTP_POST && strcmp(path, "/sources") == 0) logana_handle_sources_add(req, res);
    else if (req->method == CWIST_HTTP_POST && strncmp(path, "/sources/", 9) == 0 && strstr(path, "/send") != NULL) logana_handle_sources_send(req, res);
    else if (req->method == CWIST_HTTP_DELETE && strncmp(path, "/sources/", 9) == 0) logana_handle_sources_delete(req, res);
    else if (req->method == CWIST_HTTP_POST && strcmp(path, "/ingest") == 0) logana_handle_ingest(req, res);
    else if (req->method == CWIST_HTTP_GET && strstr(path, "/status") != NULL) logana_handle_status(req, res);
    else if (req->method == CWIST_HTTP_GET && strstr(path, "/view") != NULL) logana_handle_report(req, res);
    else if (req->method == CWIST_HTTP_GET && strncmp(path, "/jobs/", 6) == 0) logana_handle_result(req, res);
    else logana_send_error(res, CWIST_HTTP_NOT_FOUND, "not found");
}

static void logana_http_handler(int client_fd, void *arg) {
    (void)arg;
    char *buffer = cwist_alloc(CWIST_HTTP_READ_BUFFER_SIZE);
    if (!buffer) {
        close(client_fd);
        return;
    }

    size_t buffer_len = 0;
    cwist_http_request *req = cwist_http_receive_request(client_fd, buffer, CWIST_HTTP_READ_BUFFER_SIZE, &buffer_len, NULL);
    if (!req) {
        cwist_free(buffer);
        close(client_fd);
        return;
    }

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        cwist_free(buffer);
        close(client_fd);
        return;
    }

    cwist_http_header_add(&res->headers, "Connection", "close");
    res->keep_alive = false;

    const char *path = req->path && req->path->data ? req->path->data : "/";
    if (req->method == CWIST_HTTP_GET && strncmp(path, "/ws/stream", 10) == 0) {
        cwist_http_response_destroy(res);
        logana_stream_hub_serve_ws(&g_stream_hub, req, client_fd);
        cwist_http_request_destroy(req);
        cwist_free(buffer);
        return;
    }

    logana_route_request(req, res);
    if (g_h3_port > 0) {
        char alt_svc[64];
        snprintf(alt_svc, sizeof(alt_svc), "h3=\":%u\"; ma=86400", g_h3_port);
        cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
    }

    cwist_http_send_response(client_fd, res);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_free(buffer);
    close(client_fd);
}

static void logana_https_handler(cwist_https_connection *conn, void *arg) {
    (void)arg;
    if (!conn) return;

    cwist_http_request *req = cwist_https_receive_request(conn);
    if (!req) return;

    const char *path = req->path && req->path->data ? req->path->data : "/";
    if (req->method == CWIST_HTTP_GET && strncmp(path, "/ws/stream", 10) == 0) {
        logana_stream_hub_serve_wss(&g_stream_hub, req, conn);
        cwist_http_request_destroy(req);
        return;
    }

    cwist_http_response *res = cwist_http_response_create();
    if (res) {
        cwist_http_header_add(&res->headers, "Connection", "close");
        res->keep_alive = false;
        logana_route_request(req, res);
        if (g_h3_port > 0) {
            char alt_svc[64];
            snprintf(alt_svc, sizeof(alt_svc), "h3=\":%u\"; ma=86400", g_h3_port);
            cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
        }
        cwist_https_send_response(conn, res);
        cwist_http_response_destroy(res);
    }

    cwist_http_request_destroy(req);
}

int logana_server_run(logana_engine_t *engine, const logana_server_opts_t *opts) {
    struct sockaddr_in addr;
    int server_fd = cwist_make_socket_ipv4(&addr, "0.0.0.0", opts->port, 128);
    if (server_fd < 0) return -1;

    g_engine = engine;
    signal(SIGINT, logana_signal_handler);
    signal(SIGTERM, logana_signal_handler);

    logana_proto_schema_init();

    const char *tsdb_path = getenv("LOGANA_TSDB_PATH");
    if (!tsdb_path) tsdb_path = "./logana_tsdb.sqlite";
    const char *ret_env = getenv("LOGANA_TSDB_RETENTION_HOURS");
    uint64_t retention_h = ret_env ? (uint64_t)strtoull(ret_env, NULL, 10) : 24u;
    if (logana_tsdb_init(&g_tsdb, tsdb_path, retention_h) == 0) {
        logana_tsdb_start(&g_tsdb);
    }

    uint16_t tcp_port = logana_env_port("LOGANA_TCP_PORT", 24446);
    uint16_t udp_port = logana_env_port("LOGANA_UDP_PORT", 24447);
    logana_stream_hub_init(&g_stream_hub, tcp_port, udp_port);
    logana_stream_hub_attach_tsdb(&g_stream_hub, &g_tsdb);
    logana_stream_hub_start(&g_stream_hub);
    logana_sources_init(&g_sources, &g_stream_hub);

    const char *tls_cert = getenv("LOGANA_TLS_CERT");
    const char *tls_key = getenv("LOGANA_TLS_KEY");
    const char *h3_cert = getenv("LOGANA_HTTP3_CERT");
    const char *h3_key = getenv("LOGANA_HTTP3_KEY");
    if (!h3_cert || !*h3_cert) h3_cert = tls_cert;
    if (!h3_key || !*h3_key) h3_key = tls_key;

    /* Start native HTTP/3 (QUIC via lsquic) listener unless explicitly disabled */
    pthread_t h3_thread;
    bool h3_started = false;
    logana_h3_thread_args_t h3_args = {.udp_fd = -1, .ctx = NULL};
    const char *h3_env = getenv("LOGANA_HTTP3");
    if (!h3_env || strcmp(h3_env, "0") != 0) {
        uint16_t h3_port = logana_env_port("LOGANA_HTTP3_PORT", opts->port);
        int h3_fd = logana_make_udp_socket(h3_port);
        if (h3_fd >= 0) {
            cwist_http3_context *h3_ctx = NULL;
            cwist_error_t herr;
            if (h3_cert && *h3_cert && h3_key && *h3_key) {
                herr = cwist_http3_init_context(&h3_ctx, h3_cert, h3_key);
            } else {
                herr = cwist_http3_init_context_ephemeral(&h3_ctx);
            }
            if (herr.error.err_i16 == 0 && h3_ctx) {
                h3_args.udp_fd = h3_fd;
                h3_args.ctx = h3_ctx;
                g_h3_ctx = h3_ctx;
                g_h3_port = h3_port;
                if (pthread_create(&h3_thread, NULL, logana_http3_thread_main, &h3_args) == 0) {
                    h3_started = true;
                    fprintf(stderr, "[server] native HTTP/3 (QUIC/lsquic) enabled on udp :%u\n", h3_port);
                } else {
                    g_h3_ctx = NULL;
                    g_h3_port = 0;
                    cwist_http3_destroy_context(h3_ctx);
                    close(h3_fd);
                }
            } else {
                fprintf(stderr, "[server] HTTP/3 context init failed; continuing without HTTP/3\n");
                close(h3_fd);
            }
        } else {
            fprintf(stderr, "[server] failed to bind HTTP/3 UDP :%u (%s)\n", h3_port, strerror(errno));
        }
    }

    if (tls_cert && *tls_cert && tls_key && *tls_key) {
        cwist_https_context *tls_ctx = NULL;
        cwist_error_t terr = cwist_https_init_context(&tls_ctx, tls_cert, tls_key);
        if (terr.error.err_i16 == 0 && tls_ctx) {
            fprintf(stderr, "[server] native TLS enabled (HTTPS + WSS) on :%u\n", opts->port);
            cwist_https_server_loop(server_fd, tls_ctx, logana_https_handler, NULL);
            cwist_https_destroy_context(tls_ctx);
        } else {
            fprintf(stderr, "[server] TLS init failed; falling back to plain HTTP/WS\n");
            cwist_server_config config = {
                .use_forking = false,
                .use_threading = true,
                .use_epoll = false,
            };
            cwist_http_server_loop(server_fd, &config, logana_http_handler, NULL);
        }
    } else {
        cwist_server_config config = {
            .use_forking = false,
            .use_threading = true,
            .use_epoll = false,
        };
        cwist_http_server_loop(server_fd, &config, logana_http_handler, NULL);
    }

    if (h3_started && h3_args.ctx) {
        __atomic_store_n(&h3_args.ctx->running, 0, __ATOMIC_RELEASE);
        pthread_join(h3_thread, NULL);
        cwist_http3_destroy_context(h3_args.ctx);
        g_h3_ctx = NULL;
        g_h3_port = 0;
        if (h3_args.udp_fd >= 0) close(h3_args.udp_fd);
    }

    logana_sources_stop_all(&g_sources);
    logana_stream_hub_stop(&g_stream_hub);
    logana_tsdb_stop(&g_tsdb);
    close(server_fd);
    return 0;
}
