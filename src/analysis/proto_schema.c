#include "logana/proto_schema.h"

#include <cjson/cJSON.h>
#include <cwist/net/grpc/protobuf.h>

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_rwlock_t g_schema_lock = PTHREAD_RWLOCK_INITIALIZER;
static logana_proto_schema_t g_schema;

static const char *pb_type_name(logana_pb_field_type_t t) {
    switch (t) {
        case LOGANA_PB_TYPE_DOUBLE: return "double";
        case LOGANA_PB_TYPE_FLOAT: return "float";
        case LOGANA_PB_TYPE_INT64: return "int64";
        case LOGANA_PB_TYPE_UINT64: return "uint64";
        case LOGANA_PB_TYPE_INT32: return "int32";
        case LOGANA_PB_TYPE_UINT32: return "uint32";
        case LOGANA_PB_TYPE_SINT32: return "sint32";
        case LOGANA_PB_TYPE_SINT64: return "sint64";
        case LOGANA_PB_TYPE_BOOL: return "bool";
        case LOGANA_PB_TYPE_STRING: return "string";
        case LOGANA_PB_TYPE_BYTES: return "bytes";
        case LOGANA_PB_TYPE_FIXED64: return "fixed64";
        case LOGANA_PB_TYPE_FIXED32: return "fixed32";
        case LOGANA_PB_TYPE_SFIXED32: return "sfixed32";
        case LOGANA_PB_TYPE_SFIXED64: return "sfixed64";
        case LOGANA_PB_TYPE_MESSAGE: return "message";
        case LOGANA_PB_TYPE_ENUM: return "enum";
        default: return "unknown";
    }
}

static logana_pb_field_type_t parse_pb_type_name(const char *s) {
    if (!s) return LOGANA_PB_TYPE_UNKNOWN;
    if (strcmp(s, "double") == 0) return LOGANA_PB_TYPE_DOUBLE;
    if (strcmp(s, "float") == 0) return LOGANA_PB_TYPE_FLOAT;
    if (strcmp(s, "int64") == 0) return LOGANA_PB_TYPE_INT64;
    if (strcmp(s, "uint64") == 0) return LOGANA_PB_TYPE_UINT64;
    if (strcmp(s, "int32") == 0) return LOGANA_PB_TYPE_INT32;
    if (strcmp(s, "uint32") == 0) return LOGANA_PB_TYPE_UINT32;
    if (strcmp(s, "sint32") == 0) return LOGANA_PB_TYPE_SINT32;
    if (strcmp(s, "sint64") == 0) return LOGANA_PB_TYPE_SINT64;
    if (strcmp(s, "bool") == 0) return LOGANA_PB_TYPE_BOOL;
    if (strcmp(s, "string") == 0) return LOGANA_PB_TYPE_STRING;
    if (strcmp(s, "bytes") == 0) return LOGANA_PB_TYPE_BYTES;
    if (strcmp(s, "fixed64") == 0) return LOGANA_PB_TYPE_FIXED64;
    if (strcmp(s, "fixed32") == 0) return LOGANA_PB_TYPE_FIXED32;
    if (strcmp(s, "sfixed32") == 0) return LOGANA_PB_TYPE_SFIXED32;
    if (strcmp(s, "sfixed64") == 0) return LOGANA_PB_TYPE_SFIXED64;
    return LOGANA_PB_TYPE_UNKNOWN;
}

void logana_proto_schema_init(void) {
    pthread_rwlock_wrlock(&g_schema_lock);
    memset(&g_schema, 0, sizeof(g_schema));
    pthread_rwlock_unlock(&g_schema_lock);
}

static void add_field_to_schema(logana_proto_schema_t *s, uint32_t number,
                                const char *name, logana_pb_field_type_t type) {
    if (!s || number == 0 || !name || !*name) return;
    if (s->field_count >= LOGANA_PROTO_MAX_FIELDS) return;
    for (size_t i = 0; i < s->field_count; ++i) {
        if (s->fields[i].number == number) {
            snprintf(s->fields[i].name, sizeof(s->fields[i].name), "%s", name);
            s->fields[i].type = type;
            return;
        }
    }
    logana_proto_field_def_t *f = &s->fields[s->field_count++];
    f->number = number;
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->type = type;
}

/* ── 1. Bounded .proto text registration ──────────────────────────────────── */

static void trim_ws(char *s) {
    char *start = s;
    while (*start && isspace((unsigned char)*start)) ++start;
    if (start != s) memmove(s, start, strlen(start) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

int logana_proto_schema_load_text(const char *proto_text, size_t len) {
    if (!proto_text || len == 0 || len > 32u * 1024u) return -1;

    char *copy = malloc(len * 3 + 1);
    if (!copy) return -1;
    size_t out_pos = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = proto_text[i];
        if (c == '{' || c == '}' || c == ';') {
            copy[out_pos++] = '\n';
            copy[out_pos++] = c;
            copy[out_pos++] = '\n';
        } else {
            copy[out_pos++] = c;
        }
    }
    copy[out_pos] = '\0';

    logana_proto_schema_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    int brace_depth = 0;

    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *comment = strstr(line, "//");
        if (comment) *comment = '\0';
        trim_ws(line);
        if (!*line) continue;

        if (strncmp(line, "message ", 8) == 0 && brace_depth == 0) {
            char name[LOGANA_PROTO_NAME_LEN] = {0};
            if (sscanf(line + 8, "%63[A-Za-z0-9_]", name) == 1 && !parsed.message_name[0]) {
                snprintf(parsed.message_name, sizeof(parsed.message_name), "%s", name);
            }
            continue;
        }

        if (strcmp(line, "{") == 0) {
            brace_depth++;
            continue;
        }
        if (strcmp(line, "}") == 0) {
            if (brace_depth > 0) brace_depth--;
            continue;
        }

        if (brace_depth == 1) {
            char t1[LOGANA_PROTO_NAME_LEN] = {0};
            char t2[LOGANA_PROTO_NAME_LEN] = {0};
            char t3[LOGANA_PROTO_NAME_LEN] = {0};
            unsigned int fnum = 0;
            if (sscanf(line, "%63s %63s %63[A-Za-z0-9_] = %u", t1, t2, t3, &fnum) == 4 &&
                (strcmp(t1, "optional") == 0 || strcmp(t1, "repeated") == 0 || strcmp(t1, "required") == 0)) {
                add_field_to_schema(&parsed, fnum, t3, parse_pb_type_name(t2));
            } else if (sscanf(line, "%63s %63[A-Za-z0-9_] = %u", t1, t2, &fnum) == 3) {
                add_field_to_schema(&parsed, fnum, t2, parse_pb_type_name(t1));
            }
        }
    }
    free(copy);

    if (parsed.field_count == 0) return -1;

    pthread_rwlock_wrlock(&g_schema_lock);
    g_schema = parsed;
    pthread_rwlock_unlock(&g_schema_lock);
    return (int)parsed.field_count;
}

/* ── 2. Binary FileDescriptorSet (.pb) decoding via cwist_pb_reader ───────── */

/* DescriptorProto field numbers (google/protobuf/descriptor.proto):
 *   FileDescriptorSet.file          = 1 (repeated FileDescriptorProto)
 *   FileDescriptorProto.message_type= 4 (repeated DescriptorProto)
 *   DescriptorProto.name            = 1 (string)
 *   DescriptorProto.field           = 2 (repeated FieldDescriptorProto)
 *   FieldDescriptorProto.name       = 1 (string)
 *   FieldDescriptorProto.number     = 3 (int32)
 *   FieldDescriptorProto.type       = 5 (enum Type)
 */

static void decode_field_descriptor(const uint8_t *data, size_t len, logana_proto_schema_t *out) {
    cwist_pb_reader r;
    cwist_pb_reader_init(&r, data, len);
    char fname[LOGANA_PROTO_NAME_LEN] = {0};
    uint32_t fnum = 0;
    logana_pb_field_type_t ftype = LOGANA_PB_TYPE_UNKNOWN;

    cwist_pb_field f;
    while (cwist_pb_read_field(&r, &f) == 1) {
        if (f.number == 1 && f.wire_type == CWIST_PB_LEN && f.bytes && f.len > 0) {
            size_t n = f.len < sizeof(fname) - 1 ? f.len : sizeof(fname) - 1;
            memcpy(fname, f.bytes, n);
            fname[n] = '\0';
        } else if (f.number == 3 && f.wire_type == CWIST_PB_VARINT) {
            fnum = (uint32_t)f.varint;
        } else if (f.number == 5 && f.wire_type == CWIST_PB_VARINT) {
            ftype = (logana_pb_field_type_t)f.varint;
        }
    }
    if (fnum > 0 && fname[0]) {
        add_field_to_schema(out, fnum, fname, ftype);
    }
}

static void decode_message_descriptor(const uint8_t *data, size_t len, logana_proto_schema_t *out) {
    cwist_pb_reader r;
    cwist_pb_reader_init(&r, data, len);
    cwist_pb_field f;
    while (cwist_pb_read_field(&r, &f) == 1) {
        if (f.number == 1 && f.wire_type == CWIST_PB_LEN && f.bytes && f.len > 0 && !out->message_name[0]) {
            size_t n = f.len < sizeof(out->message_name) - 1 ? f.len : sizeof(out->message_name) - 1;
            memcpy(out->message_name, f.bytes, n);
            out->message_name[n] = '\0';
        } else if (f.number == 2 && f.wire_type == CWIST_PB_LEN && f.bytes) {
            decode_field_descriptor(f.bytes, f.len, out);
        }
    }
}

static void decode_file_descriptor(const uint8_t *data, size_t len, logana_proto_schema_t *out) {
    cwist_pb_reader r;
    cwist_pb_reader_init(&r, data, len);
    cwist_pb_field f;
    while (cwist_pb_read_field(&r, &f) == 1) {
        if (f.number == 4 && f.wire_type == CWIST_PB_LEN && f.bytes && out->field_count == 0) {
            decode_message_descriptor(f.bytes, f.len, out);
        }
    }
}

int logana_proto_schema_load_descriptor_set(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > 128u * 1024u) return -1;

    logana_proto_schema_t parsed;
    memset(&parsed, 0, sizeof(parsed));

    cwist_pb_reader r;
    cwist_pb_reader_init(&r, data, len);
    cwist_pb_field f;
    while (cwist_pb_read_field(&r, &f) == 1) {
        if (f.number == 1 && f.wire_type == CWIST_PB_LEN && f.bytes) {
            decode_file_descriptor(f.bytes, f.len, &parsed);
        }
    }

    if (parsed.field_count == 0) return -1;

    pthread_rwlock_wrlock(&g_schema_lock);
    g_schema = parsed;
    pthread_rwlock_unlock(&g_schema_lock);
    return (int)parsed.field_count;
}

bool logana_proto_schema_lookup(uint32_t field_number, logana_proto_field_def_t *out) {
    if (!out || field_number == 0) return false;
    bool found = false;
    pthread_rwlock_rdlock(&g_schema_lock);
    for (size_t i = 0; i < g_schema.field_count; ++i) {
        if (g_schema.fields[i].number == field_number) {
            *out = g_schema.fields[i];
            found = true;
            break;
        }
    }
    pthread_rwlock_unlock(&g_schema_lock);
    return found;
}

char *logana_proto_schema_to_json(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON *fields = cJSON_CreateArray();

    pthread_rwlock_rdlock(&g_schema_lock);
    cJSON_AddStringToObject(root, "message", g_schema.message_name[0] ? g_schema.message_name : "");
    for (size_t i = 0; i < g_schema.field_count; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "number", (double)g_schema.fields[i].number);
        cJSON_AddStringToObject(item, "name", g_schema.fields[i].name);
        cJSON_AddStringToObject(item, "type", pb_type_name(g_schema.fields[i].type));
        cJSON_AddItemToArray(fields, item);
    }
    pthread_rwlock_unlock(&g_schema_lock);

    cJSON_AddItemToObject(root, "fields", fields);
    char *raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) return NULL;
    char *copy = strdup(raw);
    cJSON_free(raw);
    return copy;
}
