#ifndef LOGANA_STREAM_PARSER_H
#define LOGANA_STREAM_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOGANA_STREAM_MAX_PAYLOAD  (64u * 1024u)
#define LOGANA_STREAM_MAX_DEPTH    16u
#define LOGANA_STREAM_MAX_FIELDS   32u
#define LOGANA_STREAM_MAX_KEY_LEN  64u
#define LOGANA_STREAM_MAX_STR_LEN  256u

typedef enum {
    LOGANA_FMT_AUTO = 0,
    LOGANA_FMT_JSON,
    LOGANA_FMT_XML,
    LOGANA_FMT_PROTOBUF,
    LOGANA_FMT_KV
} logana_stream_format_t;

typedef struct {
    char key[LOGANA_STREAM_MAX_KEY_LEN];
    double value;
} logana_stream_metric_t;

typedef struct {
    logana_stream_format_t format;
    uint64_t timestamp_ms;
    char level[16];
    char service[64];
    char message[LOGANA_STREAM_MAX_STR_LEN];
    logana_stream_metric_t metrics[LOGANA_STREAM_MAX_FIELDS];
    size_t metric_count;
} logana_stream_event_t;

const char *logana_stream_format_name(logana_stream_format_t fmt);
logana_stream_format_t logana_stream_parse_format_hint(const char *hint);
logana_stream_format_t logana_stream_detect_format(const uint8_t *data, size_t len);

/**
 * @brief Parse a single record (JSON via cJSON, XML via libexpat with DTD/XXE
 *        disabled, Protobuf via cwist wire reader, or simple bounded KV).
 * @return 0 on success, -1 on malformed/oversized/disallowed input.
 */
int logana_stream_parse_record(const uint8_t *data, size_t len,
                               logana_stream_format_t hint,
                               uint64_t now_ms,
                               logana_stream_event_t *out);

#ifdef __cplusplus
}
#endif

#endif
