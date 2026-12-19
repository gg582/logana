#include "logana/stream_parser.h"
#include "logana/proto_schema.h"

#include <cjson/cJSON.h>
#include <cwist/net/grpc/protobuf.h>
#include <expat.h>

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *logana_stream_format_name(logana_stream_format_t fmt) {
    switch (fmt) {
        case LOGANA_FMT_JSON: return "json";
        case LOGANA_FMT_XML: return "xml";
        case LOGANA_FMT_PROTOBUF: return "protobuf";
        case LOGANA_FMT_KV: return "kv";
        case LOGANA_FMT_AUTO: return "auto";
    }
    return "unknown";
}

static int strieq_n(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

logana_stream_format_t logana_stream_parse_format_hint(const char *hint) {
    if (!hint || !*hint) return LOGANA_FMT_AUTO;
    if (strieq_n(hint, "json") || strieq_n(hint, "jsonl") || strieq_n(hint, "ndjson")) return LOGANA_FMT_JSON;
    if (strieq_n(hint, "xml")) return LOGANA_FMT_XML;
    if (strieq_n(hint, "protobuf") || strieq_n(hint, "proto") || strieq_n(hint, "pb")) return LOGANA_FMT_PROTOBUF;
    if (strieq_n(hint, "kv") || strieq_n(hint, "keyvalue") || strieq_n(hint, "text")) return LOGANA_FMT_KV;
    return LOGANA_FMT_AUTO;
}

static void copy_str_bounded(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0) return;
    if (!src || src_len == 0) {
        dst[0] = '\0';
        return;
    }
    size_t n = src_len < dst_cap - 1 ? src_len : dst_cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void sanitize_key(char *key) {
    for (char *p = key; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '.' || c == '-')) {
            *p = '_';
        }
    }
}

static void add_metric(logana_stream_event_t *ev, const char *key, double val) {
    if (!ev || !key || !*key || !isfinite(val)) return;
    if (ev->metric_count >= LOGANA_STREAM_MAX_FIELDS) return;

    char clean[LOGANA_STREAM_MAX_KEY_LEN];
    copy_str_bounded(clean, sizeof(clean), key, strlen(key));
    sanitize_key(clean);

    for (size_t i = 0; i < ev->metric_count; ++i) {
        if (strcmp(ev->metrics[i].key, clean) == 0) {
            ev->metrics[i].value = val;
            return;
        }
    }
    copy_str_bounded(ev->metrics[ev->metric_count].key,
                     sizeof(ev->metrics[ev->metric_count].key),
                     clean, strlen(clean));
    ev->metrics[ev->metric_count].value = val;
    ev->metric_count++;
}

static bool is_level_key(const char *k) {
    return strieq_n(k, "level") || strieq_n(k, "severity") || strieq_n(k, "lvl") || strieq_n(k, "log_level");
}

static bool is_service_key(const char *k) {
    return strieq_n(k, "service") || strieq_n(k, "svc") || strieq_n(k, "app") || strieq_n(k, "host") || strieq_n(k, "source");
}

static bool is_msg_key(const char *k) {
    return strieq_n(k, "message") || strieq_n(k, "msg") || strieq_n(k, "detail") || strieq_n(k, "error");
}

static bool is_ts_key(const char *k) {
    return strieq_n(k, "timestamp") || strieq_n(k, "ts") || strieq_n(k, "time") || strieq_n(k, "@timestamp");
}

static bool is_printable_text(const uint8_t *data, size_t len) {
    size_t sample = len < 256 ? len : 256;
    if (sample == 0) return false;
    for (size_t i = 0; i < sample; ++i) {
        uint8_t c = data[i];
        if (c == 0) return false;
        if (c < 0x09 || (c > 0x0d && c < 0x20)) return false;
    }
    return true;
}

static bool parse_double_strict(const char *s, size_t len, double *out) {
    if (!s || len == 0 || len > 63) return false;
    char buf[64];
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *start = buf;
    while (*start && isspace((unsigned char)*start)) ++start;
    if (!*start) return false;
    char *end = NULL;
    errno = 0;
    double v = strtod(start, &end);
    if (errno != 0 || end == start) return false;
    while (*end && isspace((unsigned char)*end)) ++end;
    if (*end != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

static void record_kv_string(logana_stream_event_t *ev, const char *key, const char *val, size_t val_len) {
    if (!key || !*key || !val) return;
    if (is_level_key(key)) {
        copy_str_bounded(ev->level, sizeof(ev->level), val, val_len);
        for (char *p = ev->level; *p; ++p) *p = (char)toupper((unsigned char)*p);
    } else if (is_service_key(key)) {
        copy_str_bounded(ev->service, sizeof(ev->service), val, val_len);
    } else if (is_msg_key(key)) {
        copy_str_bounded(ev->message, sizeof(ev->message), val, val_len);
    } else if (is_ts_key(key)) {
        double ts = 0.0;
        if (parse_double_strict(val, val_len, &ts) && ts > 1e9) {
            ev->timestamp_ms = ts < 1e12 ? (uint64_t)(ts * 1000.0) : (uint64_t)ts;
        }
    } else {
        double num = 0.0;
        if (parse_double_strict(val, val_len, &num)) {
            add_metric(ev, key, num);
        }
    }
}

/* ── Format detection ─────────────────────────────────────────────────────── */

logana_stream_format_t logana_stream_detect_format(const uint8_t *data, size_t len) {
    if (!data || len == 0) return LOGANA_FMT_KV;
    size_t i = 0;
    while (i < len && isspace((unsigned char)data[i])) ++i;
    if (i < len) {
        if (data[i] == '{' || data[i] == '[') return LOGANA_FMT_JSON;
        if (data[i] == '<') return LOGANA_FMT_XML;
    }
    if (is_printable_text(data, len)) {
        return LOGANA_FMT_KV;
    }
    return LOGANA_FMT_PROTOBUF;
}

/* ── 1. JSON (cJSON — external vetted parser) ─────────────────────────────── */

static void walk_cjson(const cJSON *node, const char *prefix, unsigned depth, logana_stream_event_t *ev) {
    if (!node || depth > LOGANA_STREAM_MAX_DEPTH) return;

    if (cJSON_IsObject(node)) {
        for (const cJSON *child = node->child; child; child = child->next) {
            if (!child->string) continue;
            char key[LOGANA_STREAM_MAX_KEY_LEN];
            if (prefix && *prefix) {
                snprintf(key, sizeof(key), "%s.%s", prefix, child->string);
            } else {
                copy_str_bounded(key, sizeof(key), child->string, strlen(child->string));
            }
            if (cJSON_IsNumber(child)) {
                if (is_ts_key(child->string) && child->valuedouble > 1e9) {
                    ev->timestamp_ms = child->valuedouble < 1e12
                        ? (uint64_t)(child->valuedouble * 1000.0)
                        : (uint64_t)child->valuedouble;
                } else {
                    add_metric(ev, key, child->valuedouble);
                }
            } else if (cJSON_IsString(child) && child->valuestring) {
                record_kv_string(ev, child->string, child->valuestring, strlen(child->valuestring));
            } else if (cJSON_IsBool(child)) {
                add_metric(ev, key, cJSON_IsTrue(child) ? 1.0 : 0.0);
            } else if (cJSON_IsObject(child)) {
                walk_cjson(child, key, depth + 1, ev);
            }
        }
    }
}

static int parse_json(const uint8_t *data, size_t len, logana_stream_event_t *ev) {
    cJSON *root = cJSON_ParseWithLength((const char *)data, len);
    if (!root) return -1;
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -1;
    }
    walk_cjson(root, "", 0, ev);
    cJSON_Delete(root);
    return 0;
}

/* ── 2. XML (libexpat — DTD / XXE / Billion Laughs explicitly blocked) ───── */

typedef struct {
    logana_stream_event_t *ev;
    unsigned depth;
    char tag_stack[LOGANA_STREAM_MAX_DEPTH + 1][LOGANA_STREAM_MAX_KEY_LEN];
    char text_buf[LOGANA_STREAM_MAX_STR_LEN];
    size_t text_len;
    bool rejected;
    XML_Parser parser;
} xml_ctx_t;

static void XMLCALL xml_reject_entity_decl(void *user, const XML_Char *entityName,
                                           int is_param, const XML_Char *value,
                                           int value_len, const XML_Char *base,
                                           const XML_Char *sysid, const XML_Char *pubid,
                                           const XML_Char *notation) {
    (void)entityName; (void)is_param; (void)value; (void)value_len;
    (void)base; (void)sysid; (void)pubid; (void)notation;
    xml_ctx_t *ctx = (xml_ctx_t *)user;
    ctx->rejected = true;
    XML_StopParser(ctx->parser, XML_FALSE);
}

static int XMLCALL xml_reject_external_entity(XML_Parser p, const XML_Char *context,
                                              const XML_Char *base, const XML_Char *sysid,
                                              const XML_Char *pubid) {
    (void)p; (void)context; (void)base; (void)sysid; (void)pubid;
    return XML_STATUS_ERROR;
}

static void XMLCALL xml_reject_doctype(void *user, const XML_Char *doctypeName,
                                       const XML_Char *sysid, const XML_Char *pubid,
                                       int has_internal_subset) {
    (void)doctypeName; (void)sysid; (void)pubid; (void)has_internal_subset;
    xml_ctx_t *ctx = (xml_ctx_t *)user;
    ctx->rejected = true;
    XML_StopParser(ctx->parser, XML_FALSE);
}

static void XMLCALL xml_start_elem(void *user, const XML_Char *name, const XML_Char **atts) {
    xml_ctx_t *ctx = (xml_ctx_t *)user;
    if (ctx->depth >= LOGANA_STREAM_MAX_DEPTH) {
        ctx->rejected = true;
        XML_StopParser(ctx->parser, XML_FALSE);
        return;
    }
    copy_str_bounded(ctx->tag_stack[ctx->depth], LOGANA_STREAM_MAX_KEY_LEN, name, strlen(name));
    ctx->depth++;
    ctx->text_len = 0;
    ctx->text_buf[0] = '\0';

    if (atts) {
        for (int i = 0; atts[i] && atts[i + 1]; i += 2) {
            record_kv_string(ctx->ev, atts[i], atts[i + 1], strlen(atts[i + 1]));
        }
    }
}

static void XMLCALL xml_char_data(void *user, const XML_Char *s, int len) {
    xml_ctx_t *ctx = (xml_ctx_t *)user;
    if (len <= 0 || ctx->text_len >= sizeof(ctx->text_buf) - 1) return;
    size_t avail = sizeof(ctx->text_buf) - 1 - ctx->text_len;
    size_t take = (size_t)len < avail ? (size_t)len : avail;
    memcpy(ctx->text_buf + ctx->text_len, s, take);
    ctx->text_len += take;
    ctx->text_buf[ctx->text_len] = '\0';
}

static void XMLCALL xml_end_elem(void *user, const XML_Char *name) {
    (void)name;
    xml_ctx_t *ctx = (xml_ctx_t *)user;
    if (ctx->depth == 0) return;
    const char *tag = ctx->tag_stack[ctx->depth - 1];

    char *start = ctx->text_buf;
    size_t len = ctx->text_len;
    while (len > 0 && isspace((unsigned char)*start)) { ++start; --len; }
    while (len > 0 && isspace((unsigned char)start[len - 1])) --len;
    if (len > 0) {
        record_kv_string(ctx->ev, tag, start, len);
    }

    ctx->depth--;
    ctx->text_len = 0;
    ctx->text_buf[0] = '\0';
}

static int parse_xml(const uint8_t *data, size_t len, logana_stream_event_t *ev) {
    XML_Parser parser = XML_ParserCreate("UTF-8");
    if (!parser) return -1;

    xml_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ev = ev;
    ctx.parser = parser;

    XML_SetUserData(parser, &ctx);
    XML_SetEntityDeclHandler(parser, xml_reject_entity_decl);
    XML_SetStartDoctypeDeclHandler(parser, xml_reject_doctype);
    XML_SetExternalEntityRefHandler(parser, xml_reject_external_entity);
    XML_SetElementHandler(parser, xml_start_elem, xml_end_elem);
    XML_SetCharacterDataHandler(parser, xml_char_data);

    enum XML_Status st = XML_Parse(parser, (const char *)data, (int)len, XML_TRUE);
    XML_ParserFree(parser);

    if (st != XML_STATUS_OK || ctx.rejected) return -1;
    return 0;
}

/* ── 3. Protobuf (cwist wire reader — schema-less best-effort) ────────────── */

static int parse_protobuf_buf(const uint8_t *data, size_t len, unsigned depth,
                              const char *prefix, logana_stream_event_t *ev) {
    if (depth > LOGANA_STREAM_MAX_DEPTH) return -1;
    cwist_pb_reader r;
    cwist_pb_reader_init(&r, data, len);

    size_t fields_seen = 0;
    while (r.pos < r.len) {
        if (++fields_seen > LOGANA_STREAM_MAX_FIELDS * 4u) return -1;
        cwist_pb_field f;
        memset(&f, 0, sizeof(f));
        int prc = cwist_pb_read_field(&r, &f);
        if (prc == 0) break;
        if (prc < 0) return -1;

        logana_proto_field_def_t def;
        bool has_def = (depth == 0) && logana_proto_schema_lookup(f.number, &def);

        char key[LOGANA_STREAM_MAX_KEY_LEN];
        if (has_def && def.name[0]) {
            copy_str_bounded(key, sizeof(key), def.name, strlen(def.name));
        } else if (prefix && *prefix) {
            snprintf(key, sizeof(key), "%s.f%u", prefix, f.number);
        } else {
            snprintf(key, sizeof(key), "field_%u", f.number);
        }

        switch (f.wire_type) {
            case CWIST_PB_VARINT: {
                double val = (double)f.varint;
                if (has_def && (def.type == LOGANA_PB_TYPE_SINT32 || def.type == LOGANA_PB_TYPE_SINT64)) {
                    val = (double)cwist_pb_zigzag_decode(f.varint);
                } else if (has_def && def.type == LOGANA_PB_TYPE_BOOL) {
                    val = f.varint ? 1.0 : 0.0;
                }
                add_metric(ev, key, val);
                break;
            }
            case CWIST_PB_64BIT:
                if (f.bytes && f.len == 8) {
                    if (has_def && def.type == LOGANA_PB_TYPE_FIXED64) {
                        add_metric(ev, key, (double)cwist_pb_load64_le(f.bytes));
                    } else {
                        double d = cwist_pb_load_double(f.bytes);
                        if (isfinite(d) && fabs(d) < 1e15) {
                            add_metric(ev, key, d);
                        } else {
                            add_metric(ev, key, (double)cwist_pb_load64_le(f.bytes));
                        }
                    }
                }
                break;
            case CWIST_PB_32BIT:
                if (f.bytes && f.len == 4) {
                    if (has_def && def.type == LOGANA_PB_TYPE_FIXED32) {
                        add_metric(ev, key, (double)cwist_pb_load32_le(f.bytes));
                    } else {
                        float fv = cwist_pb_load_float(f.bytes);
                        if (isfinite(fv) && fabsf(fv) < 1e15f) {
                            add_metric(ev, key, (double)fv);
                        } else {
                            add_metric(ev, key, (double)cwist_pb_load32_le(f.bytes));
                        }
                    }
                }
                break;
            case CWIST_PB_LEN:
                if (f.bytes && f.len > 0) {
                    if ((has_def && def.type == LOGANA_PB_TYPE_STRING) || is_printable_text(f.bytes, f.len)) {
                        if (has_def) {
                            record_kv_string(ev, key, (const char *)f.bytes, f.len);
                        } else if (!ev->message[0]) {
                            copy_str_bounded(ev->message, sizeof(ev->message),
                                             (const char *)f.bytes, f.len);
                        } else if (!ev->service[0] && f.len < sizeof(ev->service)) {
                            copy_str_bounded(ev->service, sizeof(ev->service),
                                             (const char *)f.bytes, f.len);
                        }
                    } else {
                        /* Best-effort nested submessage */
                        (void)parse_protobuf_buf(f.bytes, f.len, depth + 1, key, ev);
                    }
                }
                break;
            default:
                return -1;
        }
    }
    return 0;
}

/* ── 4. Simple Key-Value scanner (no regex, strict bounds) ────────────────── */

static int parse_kv(const uint8_t *data, size_t len, logana_stream_event_t *ev) {
    char buf[LOGANA_STREAM_MAX_PAYLOAD + 1];
    size_t copy_len = len < LOGANA_STREAM_MAX_PAYLOAD ? len : LOGANA_STREAM_MAX_PAYLOAD;
    memcpy(buf, data, copy_len);
    buf[copy_len] = '\0';

    char *p = buf;
    size_t pairs = 0;
    while (*p && pairs < LOGANA_STREAM_MAX_FIELDS) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';')) ++p;
        if (!*p) break;

        char *kstart = p;
        while (*p && *p != '=' && *p != ':' && !isspace((unsigned char)*p)) ++p;
        if (*p != '=' && *p != ':') {
            while (*p && !isspace((unsigned char)*p)) ++p;
            continue;
        }
        size_t klen = (size_t)(p - kstart);
        ++p; /* skip delimiter */

        char *vstart = p;
        size_t vlen = 0;
        if (*p == '"') {
            ++p;
            vstart = p;
            while (*p && *p != '"') ++p;
            vlen = (size_t)(p - vstart);
            if (*p == '"') ++p;
        } else {
            while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ';') ++p;
            vlen = (size_t)(p - vstart);
        }

        if (klen > 0 && klen < LOGANA_STREAM_MAX_KEY_LEN && vlen > 0) {
            char key[LOGANA_STREAM_MAX_KEY_LEN];
            copy_str_bounded(key, sizeof(key), kstart, klen);
            record_kv_string(ev, key, vstart, vlen);
            pairs++;
        }
    }

    if (!ev->message[0]) {
        copy_str_bounded(ev->message, sizeof(ev->message), buf, copy_len);
    }
    return 0;
}

/* ── Entrypoint ───────────────────────────────────────────────────────────── */

int logana_stream_parse_record(const uint8_t *data, size_t len,
                               logana_stream_format_t hint,
                               uint64_t now_ms,
                               logana_stream_event_t *out) {
    if (!data || len == 0 || len > LOGANA_STREAM_MAX_PAYLOAD || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->timestamp_ms = now_ms;
    copy_str_bounded(out->level, sizeof(out->level), "INFO", 4);
    copy_str_bounded(out->service, sizeof(out->service), "stream", 6);

    logana_stream_format_t fmt = (hint == LOGANA_FMT_AUTO) ? logana_stream_detect_format(data, len) : hint;
    out->format = fmt;

    int rc = -1;
    switch (fmt) {
        case LOGANA_FMT_JSON:
            rc = parse_json(data, len, out);
            break;
        case LOGANA_FMT_XML:
            rc = parse_xml(data, len, out);
            break;
        case LOGANA_FMT_PROTOBUF:
            rc = parse_protobuf_buf(data, len, 0, "", out);
            break;
        case LOGANA_FMT_KV:
            rc = parse_kv(data, len, out);
            break;
        default:
            rc = -1;
            break;
    }

    if (rc != 0) return -1;
    if (!out->message[0] && fmt != LOGANA_FMT_PROTOBUF) {
        copy_str_bounded(out->message, sizeof(out->message), (const char *)data, len);
    }
    return 0;
}
