#ifndef LOGANA_TSDB_H
#define LOGANA_TSDB_H

#include "logana/stream_parser.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOGANA_TSDB_QUEUE_CAP 2048u

typedef struct {
    char transport[16];
    logana_stream_event_t event;
} logana_tsdb_item_t;

typedef struct logana_tsdb {
    void *orm; /* cwist_orm_t * */
    char path[512];
    uint64_t retention_ms;
    bool enabled;

    pthread_mutex_t queue_lock;
    logana_tsdb_item_t *queue;
    size_t q_head;
    size_t q_tail;
    size_t q_count;

    pthread_mutex_t db_lock;
    pthread_t flush_thread;
    bool flush_started;
    _Atomic bool running;

    _Atomic uint64_t persisted_metrics;
    _Atomic uint64_t persisted_logs;
    _Atomic uint64_t dropped_items;
    _Atomic uint64_t db_errors;
} logana_tsdb_t;

int logana_tsdb_init(logana_tsdb_t *tsdb, const char *db_path, uint64_t retention_hours);
int logana_tsdb_start(logana_tsdb_t *tsdb);
void logana_tsdb_flush_now(logana_tsdb_t *tsdb);
void logana_tsdb_stop(logana_tsdb_t *tsdb);

int logana_tsdb_record(logana_tsdb_t *tsdb, const char *transport, const logana_stream_event_t *ev);

char *logana_tsdb_query_metrics_json(logana_tsdb_t *tsdb, const char *key_filter,
                                     uint64_t from_ms, uint64_t to_ms, size_t limit);
char *logana_tsdb_search_logs_json(logana_tsdb_t *tsdb, const char *fts_query, size_t limit);
char *logana_tsdb_stats_json(logana_tsdb_t *tsdb);

#ifdef __cplusplus
}
#endif

#endif
