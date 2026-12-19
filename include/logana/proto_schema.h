#ifndef LOGANA_PROTO_SCHEMA_H
#define LOGANA_PROTO_SCHEMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOGANA_PROTO_MAX_FIELDS 64u
#define LOGANA_PROTO_NAME_LEN   64u

typedef enum {
    LOGANA_PB_TYPE_UNKNOWN = 0,
    LOGANA_PB_TYPE_DOUBLE = 1,
    LOGANA_PB_TYPE_FLOAT = 2,
    LOGANA_PB_TYPE_INT64 = 3,
    LOGANA_PB_TYPE_UINT64 = 4,
    LOGANA_PB_TYPE_INT32 = 5,
    LOGANA_PB_TYPE_UINT32 = 13,
    LOGANA_PB_TYPE_SINT32 = 17,
    LOGANA_PB_TYPE_SINT64 = 18,
    LOGANA_PB_TYPE_BOOL = 8,
    LOGANA_PB_TYPE_STRING = 9,
    LOGANA_PB_TYPE_BYTES = 12,
    LOGANA_PB_TYPE_FIXED64 = 6,
    LOGANA_PB_TYPE_FIXED32 = 7,
    LOGANA_PB_TYPE_SFIXED32 = 15,
    LOGANA_PB_TYPE_SFIXED64 = 16,
    LOGANA_PB_TYPE_MESSAGE = 11,
    LOGANA_PB_TYPE_ENUM = 14
} logana_pb_field_type_t;

typedef struct {
    uint32_t number;
    char name[LOGANA_PROTO_NAME_LEN];
    logana_pb_field_type_t type;
} logana_proto_field_def_t;

typedef struct {
    char message_name[LOGANA_PROTO_NAME_LEN];
    logana_proto_field_def_t fields[LOGANA_PROTO_MAX_FIELDS];
    size_t field_count;
} logana_proto_schema_t;

void logana_proto_schema_init(void);

/**
 * @brief Register a lightweight .proto text definition (message block with
 *        scalar fields: `double latency_ms = 1;`, `string service = 2;`, etc.).
 * @return Number of fields loaded, or -1 on error.
 */
int logana_proto_schema_load_text(const char *proto_text, size_t len);

/**
 * @brief Register a compiled google.protobuf.FileDescriptorSet (.pb) binary
 *        using cwist's cwist_pb_reader (zero external parser deps).
 * @return Number of fields loaded, or -1 on error.
 */
int logana_proto_schema_load_descriptor_set(const uint8_t *data, size_t len);

/**
 * @brief Look up a field definition by wire field number.
 */
bool logana_proto_schema_lookup(uint32_t field_number, logana_proto_field_def_t *out);

/**
 * @brief Return current active schema as JSON string (caller frees).
 */
char *logana_proto_schema_to_json(void);

#ifdef __cplusplus
}
#endif

#endif
