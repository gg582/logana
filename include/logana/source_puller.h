#ifndef LOGANA_SOURCE_PULLER_H
#define LOGANA_SOURCE_PULLER_H

#include "logana/stream_hub.h"
#include "logana/stream_parser.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOGANA_MAX_SOURCES 32u

typedef enum {
    LOGANA_SRC_HTTP = 0,
    LOGANA_SRC_WS,
    LOGANA_SRC_TCP,
    LOGANA_SRC_UDP
} logana_source_kind_t;

typedef enum {
    LOGANA_SRC_STATE_CONNECTING = 0,
    LOGANA_SRC_STATE_CONNECTED,
    LOGANA_SRC_STATE_ERROR,
    LOGANA_SRC_STATE_STOPPED
} logana_source_state_t;

typedef struct logana_source_entry {
    uint64_t id;
    bool in_use;
    logana_source_kind_t kind;
    logana_stream_format_t format;
    uint32_t interval_ms;
    char url[512];
    char last_error[160];

    _Atomic logana_source_state_t state;
    _Atomic bool running;
    _Atomic uint64_t received;
    _Atomic uint64_t errors;

    int sock_fd;
    void *active_curl; /* CURL * when WS worker is connected */
    pthread_mutex_t send_lock;
    pthread_t thread;
    bool started;
    struct logana_source_manager *mgr;
} logana_source_entry_t;

typedef struct logana_source_manager {
    logana_stream_hub_t *hub;
    pthread_mutex_t lock;
    uint64_t next_id;
    logana_source_entry_t entries[LOGANA_MAX_SOURCES];
} logana_source_manager_t;

void logana_sources_init(logana_source_manager_t *mgr, logana_stream_hub_t *hub);
void logana_sources_stop_all(logana_source_manager_t *mgr);

/**
 * @brief Start pulling/subscribing from an external URL:
 *        http://, https://, ws://, wss://, tcp://host:port, udp://host:port
 * @return assigned source id (>0), or 0 on invalid URL / table full.
 */
uint64_t logana_sources_add(logana_source_manager_t *mgr,
                            const char *url,
                            logana_stream_format_t format,
                            uint32_t interval_ms,
                            char *err_buf, size_t err_cap);

bool logana_sources_remove(logana_source_manager_t *mgr, uint64_t id);
int logana_sources_send(logana_source_manager_t *mgr, uint64_t id,
                        const uint8_t *data, size_t len, bool is_binary,
                        char *err_buf, size_t err_cap);
char *logana_sources_list_json(logana_source_manager_t *mgr);

#ifdef __cplusplus
}
#endif

#endif
