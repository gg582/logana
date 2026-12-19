#include "logana/tsdb.h"
#include "logana/engine.h"

#include <cjson/cJSON.h>
#include <cwist/core/orm/orm.h>
#include <cwist/core/orm/orm_socket.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void sanitize_sql_token(const char *src, char *dst, size_t cap, bool allow_dot) {
    size_t j = 0;
    if (!src || cap == 0) return;
    for (size_t i = 0; src[i] && j + 1 < cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '_' || c == '-' || (allow_dot && c == '.')) {
            dst[j++] = (char)c;
        } else if (c == ' ') {
            dst[j++] = ' ';
        }
    }
    dst[j] = '\0';
}

static bool tsdb_exec_ok(cwist_orm_t *orm, const char *sql) {
    cwist_error_t err = cwist_orm_exec(orm, sql);
    bool ok = (err.errtype == CWIST_ERR_INT16 && err.error.err_i16 == 0);
    return ok;
}

static int tsdb_init_schema(logana_tsdb_t *tsdb) {
    cwist_orm_t *orm = (cwist_orm_t *)tsdb->orm;
    if (!orm) return -1;

    cwist_orm_immediate_commit(true);
    (void)cwist_orm_exec(orm, "PRAGMA journal_mode=WAL;");
    (void)cwist_orm_exec(orm, "PRAGMA synchronous=NORMAL;");
    (void)cwist_orm_exec(orm, "PRAGMA busy_timeout=5000;");

    const char *schema_sql[] = {
        "CREATE TABLE IF NOT EXISTS metrics_raw ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  ts_ms INTEGER NOT NULL,"
        "  metric_key TEXT NOT NULL,"
        "  value REAL NOT NULL,"
        "  min_val REAL NOT NULL,"
        "  max_val REAL NOT NULL,"
        "  sample_count INTEGER NOT NULL DEFAULT 1"
        ");",
        "CREATE INDEX IF NOT EXISTS idx_metrics_key_ts ON metrics_raw(metric_key, ts_ms);",
        "CREATE INDEX IF NOT EXISTS idx_metrics_ts ON metrics_raw(ts_ms);",
        "CREATE TABLE IF NOT EXISTS logs_raw ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  ts_ms INTEGER NOT NULL,"
        "  transport TEXT NOT NULL,"
        "  format TEXT NOT NULL,"
        "  level TEXT NOT NULL,"
        "  service TEXT NOT NULL,"
        "  message TEXT NOT NULL"
        ");",
        "CREATE INDEX IF NOT EXISTS idx_logs_ts ON logs_raw(ts_ms);",
        "CREATE VIRTUAL TABLE IF NOT EXISTS logs_fts USING fts5("
        "  message, service, level, content='logs_raw', content_rowid='id'"
        ");",
        "CREATE TRIGGER IF NOT EXISTS logs_raw_ai AFTER INSERT ON logs_raw BEGIN "
        "  INSERT INTO logs_fts(rowid, message, service, level) "
        "  VALUES (new.id, new.message, new.service, new.level);"
        "END;",
        NULL
    };

    for (size_t i = 0; schema_sql[i]; ++i) {
        if (!tsdb_exec_ok(orm, schema_sql[i])) {
            fprintf(stderr, "[tsdb] schema init warning at statement %zu\n", i);
        }
    }
    return 0;
}

int logana_tsdb_init(logana_tsdb_t *tsdb, const char *db_path, uint64_t retention_hours) {
    if (!tsdb) return -1;
    memset(tsdb, 0, sizeof(*tsdb));

    if (!db_path || !*db_path || strcmp(db_path, "none") == 0) {
        tsdb->enabled = false;
        return 0;
    }

    snprintf(tsdb->path, sizeof(tsdb->path), "%s", db_path);
    tsdb->retention_ms = (retention_hours > 0 ? retention_hours : 24u) * 3600ULL * 1000ULL;

    int sock = cwist_db_transfer_sqlite_to_socket(tsdb->path);
    if (sock < 0) {
        fprintf(stderr, "[tsdb] failed to open SQLite socket at %s\n", tsdb->path);
        return -1;
    }

    cwist_orm_t *orm = cwist_orm_open_socket(sock);
    if (!orm) {
        fprintf(stderr, "[tsdb] cwist_orm_open_socket failed\n");
        return -1;
    }
    cwist_orm_use_dialect(orm, CWIST_ORM_SQLITE);
    tsdb->orm = orm;

    tsdb->queue = calloc(LOGANA_TSDB_QUEUE_CAP, sizeof(logana_tsdb_item_t));
    if (!tsdb->queue) {
        cwist_orm_close_socket(orm);
        tsdb->orm = NULL;
        return -1;
    }

    pthread_mutex_init(&tsdb->queue_lock, NULL);
    pthread_mutex_init(&tsdb->db_lock, NULL);
    atomic_init(&tsdb->running, false);

    if (tsdb_init_schema(tsdb) != 0) {
        free(tsdb->queue);
        tsdb->queue = NULL;
        cwist_orm_close_socket(orm);
        tsdb->orm = NULL;
        return -1;
    }

    tsdb->enabled = true;
    fprintf(stderr, "[tsdb] cwist ORM SQLite+FTS5 active at %s (retention=%llu h)\n",
            tsdb->path, (unsigned long long)(tsdb->retention_ms / 3600000ULL));
    return 0;
}

static uint64_t wall_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

int logana_tsdb_record(logana_tsdb_t *tsdb, const char *transport, const logana_stream_event_t *ev) {
    if (!tsdb || !tsdb->enabled || !ev) return -1;

    pthread_mutex_lock(&tsdb->queue_lock);
    if (tsdb->q_count >= LOGANA_TSDB_QUEUE_CAP) {
        atomic_fetch_add(&tsdb->dropped_items, 1);
        pthread_mutex_unlock(&tsdb->queue_lock);
        return -1;
    }
    logana_tsdb_item_t *slot = &tsdb->queue[tsdb->q_tail];
    snprintf(slot->transport, sizeof(slot->transport), "%s", transport ? transport : "unknown");
    slot->event = *ev;
    if (slot->event.timestamp_ms < 1000000000000ULL) {
        slot->event.timestamp_ms = wall_now_ms();
    }
    tsdb->q_tail = (tsdb->q_tail + 1) % LOGANA_TSDB_QUEUE_CAP;
    tsdb->q_count++;
    pthread_mutex_unlock(&tsdb->queue_lock);
    return 0;
}

static size_t drain_batch(logana_tsdb_t *tsdb, logana_tsdb_item_t *out, size_t max_items) {
    size_t n = 0;
    pthread_mutex_lock(&tsdb->queue_lock);
    while (n < max_items && tsdb->q_count > 0) {
        out[n++] = tsdb->queue[tsdb->q_head];
        tsdb->q_head = (tsdb->q_head + 1) % LOGANA_TSDB_QUEUE_CAP;
        tsdb->q_count--;
    }
    pthread_mutex_unlock(&tsdb->queue_lock);
    return n;
}

static void flush_items(logana_tsdb_t *tsdb, const logana_tsdb_item_t *items, size_t count) {
    if (!tsdb || !tsdb->enabled || count == 0) return;

    cwist_orm_t *orm = (cwist_orm_t *)tsdb->orm;
    pthread_mutex_lock(&tsdb->db_lock);
    cwist_orm_immediate_commit(false);
    (void)cwist_orm_exec(orm, "BEGIN IMMEDIATE;");

    uint64_t added_logs = 0;
    uint64_t added_metrics = 0;

    for (size_t i = 0; i < count; ++i) {
        const logana_stream_event_t *ev = &items[i].event;

        cJSON *log_row = cJSON_CreateObject();
        cJSON_AddNumberToObject(log_row, "ts_ms", (double)ev->timestamp_ms);
        cJSON_AddStringToObject(log_row, "transport", items[i].transport);
        cJSON_AddStringToObject(log_row, "format", logana_stream_format_name(ev->format));
        cJSON_AddStringToObject(log_row, "level", ev->level[0] ? ev->level : "INFO");
        cJSON_AddStringToObject(log_row, "service", ev->service[0] ? ev->service : "stream");
        cJSON_AddStringToObject(log_row, "message", ev->message);

        if (cwist_orm_insert(orm, "logs_raw", log_row).error.err_i16 == 0) {
            added_logs++;
        } else {
            atomic_fetch_add(&tsdb->db_errors, 1);
        }
        cJSON_Delete(log_row);

        for (size_t m = 0; m < ev->metric_count; ++m) {
            cJSON *mrow = cJSON_CreateObject();
            cJSON_AddNumberToObject(mrow, "ts_ms", (double)ev->timestamp_ms);
            cJSON_AddStringToObject(mrow, "metric_key", ev->metrics[m].key);
            cJSON_AddNumberToObject(mrow, "value", ev->metrics[m].value);
            cJSON_AddNumberToObject(mrow, "min_val", ev->metrics[m].value);
            cJSON_AddNumberToObject(mrow, "max_val", ev->metrics[m].value);
            cJSON_AddNumberToObject(mrow, "sample_count", 1.0);
            if (cwist_orm_insert(orm, "metrics_raw", mrow).error.err_i16 == 0) {
                added_metrics++;
            } else {
                atomic_fetch_add(&tsdb->db_errors, 1);
            }
            cJSON_Delete(mrow);
        }
    }

    (void)cwist_orm_commit(orm);
    cwist_orm_immediate_commit(true);
    pthread_mutex_unlock(&tsdb->db_lock);

    if (added_logs > 0) atomic_fetch_add(&tsdb->persisted_logs, added_logs);
    if (added_metrics > 0) atomic_fetch_add(&tsdb->persisted_metrics, added_metrics);
}

static void prune_expired(logana_tsdb_t *tsdb) {
    if (!tsdb || !tsdb->enabled || tsdb->retention_ms == 0) return;
    uint64_t now = wall_now_ms();
    if (now <= tsdb->retention_ms) return;
    uint64_t cutoff = now - tsdb->retention_ms;

    char sql1[160], sql2[160];
    snprintf(sql1, sizeof(sql1), "DELETE FROM metrics_raw WHERE ts_ms < %llu;", (unsigned long long)cutoff);
    snprintf(sql2, sizeof(sql2), "DELETE FROM logs_raw WHERE ts_ms < %llu;", (unsigned long long)cutoff);

    pthread_mutex_lock(&tsdb->db_lock);
    (void)cwist_orm_exec((cwist_orm_t *)tsdb->orm, sql1);
    (void)cwist_orm_exec((cwist_orm_t *)tsdb->orm, sql2);
    pthread_mutex_unlock(&tsdb->db_lock);
}

void logana_tsdb_flush_now(logana_tsdb_t *tsdb) {
    if (!tsdb || !tsdb->enabled) return;
    logana_tsdb_item_t *batch = malloc(sizeof(logana_tsdb_item_t) * 128u);
    if (!batch) return;
    for (;;) {
        size_t n = drain_batch(tsdb, batch, 128u);
        if (n == 0) break;
        flush_items(tsdb, batch, n);
    }
    free(batch);
}

static void *tsdb_flush_loop(void *arg) {
    logana_tsdb_t *tsdb = (logana_tsdb_t *)arg;
    logana_tsdb_item_t *batch = malloc(sizeof(logana_tsdb_item_t) * 128u);
    if (!batch) return NULL;

    uint64_t last_prune = logana_now_ms();
    while (atomic_load(&tsdb->running)) {
        size_t n = drain_batch(tsdb, batch, 128u);
        if (n > 0) {
            flush_items(tsdb, batch, n);
            if (n == 128u) continue;
        }
        uint64_t now = logana_now_ms();
        if (now - last_prune >= 60000ULL) {
            prune_expired(tsdb);
            last_prune = now;
        }
        struct timespec ts = {0, 250000000L}; /* 250 ms flush cadence */
        nanosleep(&ts, NULL);
    }

    for (;;) {
        size_t n = drain_batch(tsdb, batch, 128u);
        if (n == 0) break;
        flush_items(tsdb, batch, n);
    }
    free(batch);
    return NULL;
}

int logana_tsdb_start(logana_tsdb_t *tsdb) {
    if (!tsdb || !tsdb->enabled) return 0;
    atomic_store(&tsdb->running, true);
    if (pthread_create(&tsdb->flush_thread, NULL, tsdb_flush_loop, tsdb) == 0) {
        tsdb->flush_started = true;
        return 0;
    }
    atomic_store(&tsdb->running, false);
    return -1;
}

void logana_tsdb_stop(logana_tsdb_t *tsdb) {
    if (!tsdb || !tsdb->enabled) return;
    atomic_store(&tsdb->running, false);
    if (tsdb->flush_started) {
        pthread_join(tsdb->flush_thread, NULL);
        tsdb->flush_started = false;
    }
    if (tsdb->orm) {
        cwist_orm_close_socket((cwist_orm_t *)tsdb->orm);
        tsdb->orm = NULL;
    }
    free(tsdb->queue);
    tsdb->queue = NULL;
    pthread_mutex_destroy(&tsdb->queue_lock);
    pthread_mutex_destroy(&tsdb->db_lock);
    tsdb->enabled = false;
}

char *logana_tsdb_query_metrics_json(logana_tsdb_t *tsdb, const char *key_filter,
                                     uint64_t from_ms, uint64_t to_ms, size_t limit) {
    cJSON *out = cJSON_CreateObject();
    cJSON *series = cJSON_CreateObject();
    cJSON_AddItemToObject(out, "series", series);

    if (!tsdb || !tsdb->enabled || !tsdb->orm) {
        cJSON_AddBoolToObject(out, "enabled", false);
        cJSON_AddNumberToObject(out, "count", 0);
        char *r = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        char *c = r ? strdup(r) : NULL;
        cJSON_free(r);
        return c;
    }

    if (limit == 0 || limit > 2000) limit = 500;
    char sql[512];
    char clean_key[LOGANA_STREAM_MAX_KEY_LEN] = {0};
    if (key_filter && *key_filter) {
        sanitize_sql_token(key_filter, clean_key, sizeof(clean_key), true);
    }

    if (clean_key[0]) {
        snprintf(sql, sizeof(sql),
                 "SELECT ts_ms, metric_key, value, min_val, max_val, sample_count "
                 "FROM metrics_raw WHERE metric_key='%s' AND ts_ms >= %llu %s "
                 "ORDER BY ts_ms DESC LIMIT %zu;",
                 clean_key,
                 (unsigned long long)from_ms,
                 to_ms > 0 ? "AND ts_ms <= 999999999999999" : "",
                 limit);
        if (to_ms > 0) {
            snprintf(sql, sizeof(sql),
                     "SELECT ts_ms, metric_key, value, min_val, max_val, sample_count "
                     "FROM metrics_raw WHERE metric_key='%s' AND ts_ms >= %llu AND ts_ms <= %llu "
                     "ORDER BY ts_ms DESC LIMIT %zu;",
                     clean_key, (unsigned long long)from_ms, (unsigned long long)to_ms, limit);
        }
    } else if (to_ms > 0) {
        snprintf(sql, sizeof(sql),
                 "SELECT ts_ms, metric_key, value, min_val, max_val, sample_count "
                 "FROM metrics_raw WHERE ts_ms >= %llu AND ts_ms <= %llu "
                 "ORDER BY ts_ms DESC LIMIT %zu;",
                 (unsigned long long)from_ms, (unsigned long long)to_ms, limit);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT ts_ms, metric_key, value, min_val, max_val, sample_count "
                 "FROM metrics_raw WHERE ts_ms >= %llu "
                 "ORDER BY ts_ms DESC LIMIT %zu;",
                 (unsigned long long)from_ms, limit);
    }

    cJSON *rows = NULL;
    pthread_mutex_lock(&tsdb->db_lock);
    cwist_error_t err = cwist_orm_query((cwist_orm_t *)tsdb->orm, sql, &rows);
    pthread_mutex_unlock(&tsdb->db_lock);

    size_t count = 0;
    if (err.error.err_i16 == 0 && rows && cJSON_IsArray(rows)) {
        int n = cJSON_GetArraySize(rows);
        /* Iterate oldest-to-newest so frontend plots chronologically */
        for (int i = n - 1; i >= 0; --i) {
            cJSON *row = cJSON_GetArrayItem(rows, i);
            cJSON *k = cJSON_GetObjectItemCaseSensitive(row, "metric_key");
            cJSON *ts = cJSON_GetObjectItemCaseSensitive(row, "ts_ms");
            cJSON *val = cJSON_GetObjectItemCaseSensitive(row, "value");
            cJSON *mn = cJSON_GetObjectItemCaseSensitive(row, "min_val");
            cJSON *mx = cJSON_GetObjectItemCaseSensitive(row, "max_val");
            cJSON *cnt = cJSON_GetObjectItemCaseSensitive(row, "sample_count");
            if (!k || !k->valuestring || !ts || !val) continue;

            cJSON *arr = cJSON_GetObjectItemCaseSensitive(series, k->valuestring);
            if (!arr) {
                arr = cJSON_CreateArray();
                cJSON_AddItemToObject(series, k->valuestring, arr);
            }
            cJSON *pt = cJSON_CreateObject();
            double ts_num = cJSON_IsNumber(ts) ? ts->valuedouble : (ts->valuestring ? strtod(ts->valuestring, NULL) : 0);
            double v_num = cJSON_IsNumber(val) ? val->valuedouble : (val->valuestring ? strtod(val->valuestring, NULL) : 0);
            double mn_num = mn ? (cJSON_IsNumber(mn) ? mn->valuedouble : (mn->valuestring ? strtod(mn->valuestring, NULL) : v_num)) : v_num;
            double mx_num = mx ? (cJSON_IsNumber(mx) ? mx->valuedouble : (mx->valuestring ? strtod(mx->valuestring, NULL) : v_num)) : v_num;
            double c_num = cnt ? (cJSON_IsNumber(cnt) ? cnt->valuedouble : (cnt->valuestring ? strtod(cnt->valuestring, NULL) : 1)) : 1;

            cJSON_AddNumberToObject(pt, "ts", ts_num);
            cJSON_AddNumberToObject(pt, "value", v_num);
            cJSON_AddNumberToObject(pt, "min", mn_num);
            cJSON_AddNumberToObject(pt, "max", mx_num);
            cJSON_AddNumberToObject(pt, "count", c_num);
            cJSON_AddItemToArray(arr, pt);
            count++;
        }
    }
    if (rows) cJSON_Delete(rows);

    cJSON_AddBoolToObject(out, "enabled", true);
    cJSON_AddNumberToObject(out, "count", (double)count);
    char *raw = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}

char *logana_tsdb_search_logs_json(logana_tsdb_t *tsdb, const char *fts_query, size_t limit) {
    cJSON *out = cJSON_CreateObject();
    cJSON *items = cJSON_CreateArray();
    cJSON_AddItemToObject(out, "logs", items);

    if (!tsdb || !tsdb->enabled || !tsdb->orm) {
        cJSON_AddBoolToObject(out, "enabled", false);
        char *r = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        char *c = r ? strdup(r) : NULL;
        cJSON_free(r);
        return c;
    }

    if (limit == 0 || limit > 500) limit = 100;
    char clean_q[128] = {0};
    if (fts_query && *fts_query) {
        sanitize_sql_token(fts_query, clean_q, sizeof(clean_q), false);
    }

    char sql[512];
    if (clean_q[0]) {
        snprintf(sql, sizeof(sql),
                 "SELECT l.ts_ms, l.transport, l.format, l.level, l.service, l.message "
                 "FROM logs_fts f JOIN logs_raw l ON f.rowid = l.id "
                 "WHERE logs_fts MATCH '%s' ORDER BY l.ts_ms DESC LIMIT %zu;",
                 clean_q, limit);
    } else {
        snprintf(sql, sizeof(sql),
                 "SELECT ts_ms, transport, format, level, service, message "
                 "FROM logs_raw ORDER BY ts_ms DESC LIMIT %zu;",
                 limit);
    }

    cJSON *rows = NULL;
    pthread_mutex_lock(&tsdb->db_lock);
    cwist_error_t err = cwist_orm_query((cwist_orm_t *)tsdb->orm, sql, &rows);
    pthread_mutex_unlock(&tsdb->db_lock);

    if (err.error.err_i16 == 0 && rows && cJSON_IsArray(rows)) {
        cJSON_ReplaceItemInObject(out, "logs", rows);
        rows = NULL;
    }
    if (rows) cJSON_Delete(rows);

    cJSON_AddBoolToObject(out, "enabled", true);
    char *raw = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}

char *logana_tsdb_stats_json(logana_tsdb_t *tsdb) {
    cJSON *obj = cJSON_CreateObject();
    if (!tsdb || !tsdb->enabled) {
        cJSON_AddBoolToObject(obj, "enabled", false);
    } else {
        cJSON_AddBoolToObject(obj, "enabled", true);
        cJSON_AddStringToObject(obj, "path", tsdb->path);
        cJSON_AddNumberToObject(obj, "persistedMetrics", (double)atomic_load(&tsdb->persisted_metrics));
        cJSON_AddNumberToObject(obj, "persistedLogs", (double)atomic_load(&tsdb->persisted_logs));
        cJSON_AddNumberToObject(obj, "dropped", (double)atomic_load(&tsdb->dropped_items));
        cJSON_AddNumberToObject(obj, "dbErrors", (double)atomic_load(&tsdb->db_errors));
        pthread_mutex_lock(&tsdb->queue_lock);
        cJSON_AddNumberToObject(obj, "queued", (double)tsdb->q_count);
        pthread_mutex_unlock(&tsdb->queue_lock);
    }
    char *raw = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}
