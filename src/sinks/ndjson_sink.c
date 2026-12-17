#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct pvu_ndjson_ctx_s {
    int             fd;
    bool            owns_fd;
    bool            is_socket;
    bool            duplex;
    pthread_mutex_t write_mu;
    pvu_session_t   session;
    pthread_t       reader_thread;
    bool            reader_started;
    atomic_bool     stop_reader;
    pvu_wakeup_t    stop_wakeup;
} pvu_ndjson_ctx_t;

typedef struct pvu_strbuf_s {
    char  *data;
    size_t len;
    size_t cap;
    bool   oom;
} pvu_strbuf_t;

static void pvu_sb_ensure(pvu_strbuf_t *sb, size_t extra)
{
    if (sb->oom) {
        return;
    }
    if (sb->len + extra + 1u <= sb->cap) {
        return;
    }
    size_t new_cap = (sb->cap == 0u) ? 1024u : sb->cap;
    while (new_cap < sb->len + extra + 1u) {
        new_cap *= 2u;
    }
    char *tmp = realloc(sb->data, new_cap);
    if (!tmp) {
        sb->oom = true;
        return;
    }
    sb->data = tmp;
    sb->cap  = new_cap;
}

static void pvu_sb_appendf(pvu_strbuf_t *sb, const char *fmt, ...)
{
    if (sb->oom) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        sb->oom = true;
        return;
    }
    pvu_sb_ensure(sb, (size_t)need);
    if (!sb->oom) {
        (void)vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap2);
        sb->len += (size_t)need;
    }
    va_end(ap2);
}

static void pvu_sb_append_json_str(pvu_strbuf_t *sb, const char *s)
{
    if (!s) {
        pvu_sb_appendf(sb, "null");
        return;
    }
    pvu_sb_appendf(sb, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        unsigned char c = *p;
        switch (c) {
        case '"':  pvu_sb_appendf(sb, "\\\""); break;
        case '\\': pvu_sb_appendf(sb, "\\\\"); break;
        case '\b': pvu_sb_appendf(sb, "\\b"); break;
        case '\f': pvu_sb_appendf(sb, "\\f"); break;
        case '\n': pvu_sb_appendf(sb, "\\n"); break;
        case '\r': pvu_sb_appendf(sb, "\\r"); break;
        case '\t': pvu_sb_appendf(sb, "\\t"); break;
        default:
            if (c < 0x20u) {
                pvu_sb_appendf(sb, "\\u%04x", (unsigned int)c);
            } else {
                pvu_sb_ensure(sb, 1u);
                if (!sb->oom) {
                    sb->data[sb->len++] = (char)c;
                    sb->data[sb->len]   = '\0';
                }
            }
            break;
        }
    }
    pvu_sb_appendf(sb, "\"");
}

static const char *pvu_state_str(pvu_state_t st)
{
    switch (st) {
    case PVU_STATE_IDLE:      return "idle";
    case PVU_STATE_RUNNING:   return "running";
    case PVU_STATE_PAUSED:    return "paused";
    case PVU_STATE_COMPLETED: return "completed";
    case PVU_STATE_CANCELLED: return "cancelled";
    case PVU_STATE_FAILED:    return "failed";
    default:                  return "unknown";
    }
}

static const char *pvu_unit_str(pvu_unit_t u)
{
    switch (u) {
    case PVU_UNIT_BYTES:         return "bytes";
    case PVU_UNIT_DECIMAL_BYTES: return "decimal_bytes";
    case PVU_UNIT_BITS:          return "bits";
    case PVU_UNIT_LINES:         return "lines";
    case PVU_UNIT_ITEMS:         return "items";
    case PVU_UNIT_CUSTOM:        return "custom";
    default:                     return "unknown";
    }
}

static const char *pvu_event_str(pvu_event_type_t ev)
{
    switch (ev) {
    case PVU_EVENT_STARTED:      return "started";
    case PVU_EVENT_PROGRESS:     return "progress";
    case PVU_EVENT_ITEM_ADDED:   return "item_added";
    case PVU_EVENT_ITEM_CLOSED:  return "item_closed";
    case PVU_EVENT_PAUSED:       return "paused";
    case PVU_EVENT_RESUMED:      return "resumed";
    case PVU_EVENT_RATE_CHANGED: return "rate_changed";
    case PVU_EVENT_FINISHED:     return "finished";
    case PVU_EVENT_ERROR:        return "error";
    default:                     return "unknown";
    }
}

static double pvu_safe_double(double v)
{
    return isfinite(v) ? v : 0.0;
}

static void pvu_sb_append_item(pvu_strbuf_t *sb, const pvu_item_snapshot_t *it)
{
    pvu_sb_appendf(sb, "{\"item_id\":%llu,\"label\":", (unsigned long long)it->item_id);
    pvu_sb_append_json_str(sb, it->label ? it->label : "");
    pvu_sb_appendf(sb, ",\"resource_path\":");
    pvu_sb_append_json_str(sb, it->resource_path);
    pvu_sb_appendf(sb,
                   ",\"state\":\"%s\",\"unit\":\"%s\",\"current\":%llu,\"total\":%llu,"
                   "\"initial_offset\":%llu,\"buffered_unconsumed\":%llu,"
                   "\"size_known\":%s,\"percentage\":%.2f,"
                   "\"elapsed_sec\":%.4f,\"paused_sec\":%.4f,"
                   "\"eta_sec\":%.2f,\"fin_timestamp_ms\":%lld,\"eta_valid\":%s,"
                   "\"rate\":%.3f,\"avg_rate\":%.3f,"
                   "\"rate_min\":%.3f,\"rate_max\":%.3f,\"rate_stddev\":%.3f,"
                   "\"os_pid\":%lld,\"os_fd\":%d,\"closed\":%s,"
                   "\"error_code\":%d,\"os_errno\":%d,\"error_message\":",
                   pvu_state_str(it->state),
                   pvu_unit_str(it->unit),
                   (unsigned long long)it->current,
                   (unsigned long long)it->total,
                   (unsigned long long)it->initial_offset,
                   (unsigned long long)it->buffered_unconsumed,
                   it->size_known ? "true" : "false",
                   pvu_safe_double(it->percentage),
                   pvu_safe_double(it->elapsed_sec),
                   pvu_safe_double(it->paused_sec),
                   pvu_safe_double(it->eta_sec),
                   (long long)it->fin_timestamp_ms,
                   it->eta_valid ? "true" : "false",
                   pvu_safe_double(it->rate),
                   pvu_safe_double(it->avg_rate),
                   pvu_safe_double(it->rate_min),
                   pvu_safe_double(it->rate_max),
                   pvu_safe_double(it->rate_stddev),
                   (long long)it->os_pid,
                   (int)it->os_fd,
                   it->closed ? "true" : "false",
                   (int)it->error_code,
                   (int)it->os_errno);
    pvu_sb_append_json_str(sb, it->error_message);
    pvu_sb_appendf(sb, "}");
}

static void pvu_ndjson_write_all_locked(pvu_ndjson_ctx_t *ctx, const char *buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        ssize_t n;
        if (ctx->is_socket) {
#ifdef MSG_NOSIGNAL
            n = send(ctx->fd, buf + off, len - off, MSG_NOSIGNAL);
#else
            n = send(ctx->fd, buf + off, len - off, 0);
#endif
        } else {
            n = write(ctx->fd, buf + off, len - off);
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
}

static void pvu_ndjson_write_locked(pvu_ndjson_ctx_t *ctx, const char *buf, size_t len)
{
    pthread_mutex_lock(&ctx->write_mu);
    if (ctx->fd >= 0) {
        pvu_ndjson_write_all_locked(ctx, buf, len);
    }
    pthread_mutex_unlock(&ctx->write_mu);
}

static void pvu_ndjson_callback(const pvu_event_t *ev, void *user_data)
{
    pvu_ndjson_ctx_t *ctx = (pvu_ndjson_ctx_t *)user_data;
    if (!ctx || ctx->fd < 0 || !ev || !ev->snapshot) {
        return;
    }

    const pvu_snapshot_t *snap = ev->snapshot;
    pvu_strbuf_t sb = {NULL, 0u, 0u, false};

    pvu_sb_appendf(&sb,
                   "{\"abi\":\"%u.%u\",\"seq\":%llu,\"event\":\"%s\","
                   "\"affected_item_id\":%llu,\"timestamp_ns\":%lld,"
                   "\"wall_time_ms\":%lld,\"session_state\":\"%s\","
                   "\"is_final\":%s,\"cancel_requested\":%s,\"rate_limit\":%.3f,"
                   "\"aggregate\":",
                   PVU_ABI_VERSION_MAJOR,
                   PVU_ABI_VERSION_MINOR,
                   (unsigned long long)snap->sequence_no,
                   pvu_event_str(ev->type),
                   (unsigned long long)ev->affected_item_id,
                   (long long)snap->timestamp_ns,
                   (long long)snap->wall_time_ms,
                   pvu_state_str(snap->session_state),
                   snap->is_final ? "true" : "false",
                   snap->cancel_requested ? "true" : "false",
                   pvu_safe_double(snap->rate_limit));

    pvu_sb_append_item(&sb, &snap->aggregate);
    pvu_sb_appendf(&sb, ",\"items\":[");
    for (size_t i = 0; i < snap->item_count; ++i) {
        if (i > 0u) {
            pvu_sb_appendf(&sb, ",");
        }
        pvu_sb_append_item(&sb, &snap->items[i]);
    }
    pvu_sb_appendf(&sb, "]}\n");

    if (!sb.oom && sb.data && sb.len > 0u) {
        pvu_ndjson_write_locked(ctx, sb.data, sb.len);
    }
    free(sb.data);
}

/* -------------------------------------------------------------------------
 * Minimal JSON Command Parser & Duplex Reader Thread
 * ------------------------------------------------------------------------- */

static const char *pvu_find_json_field(const char *json, const char *key)
{
    if (!json || !key) {
        return NULL;
    }
    size_t key_len = strlen(key);
    const char *p = json;
    bool in_str = false;

    while (*p != '\0') {
        if (*p == '\\' && in_str && p[1] != '\0') {
            p += 2;
            continue;
        }
        if (*p == '"') {
            if (!in_str) {
                if (strncmp(p + 1, key, key_len) == 0 && p[1 + key_len] == '"') {
                    const char *q = p + 2 + key_len;
                    while (*q != '\0' && isspace((unsigned char)*q)) {
                        q++;
                    }
                    if (*q == ':') {
                        q++;
                        while (*q != '\0' && isspace((unsigned char)*q)) {
                            q++;
                        }
                        return q;
                    }
                }
            }
            in_str = !in_str;
        }
        p++;
    }
    return NULL;
}

static bool pvu_json_extract_string(const char *json, const char *key, char *out, size_t out_size)
{
    if (!out || out_size == 0u) {
        return false;
    }
    out[0] = '\0';
    const char *val = pvu_find_json_field(json, key);
    if (!val || *val != '"') {
        return false;
    }
    val++;
    size_t i = 0u;
    while (*val != '\0' && *val != '"') {
        char c = *val++;
        if (c == '\\' && *val != '\0') {
            char esc = *val++;
            switch (esc) {
            case '"':  c = '"'; break;
            case '\\': c = '\\'; break;
            case '/':  c = '/'; break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            default:   c = esc; break;
            }
        }
        if (i + 1u < out_size) {
            out[i++] = c;
        }
    }
    if (*val != '"') {
        out[0] = '\0';
        return false;
    }
    out[i] = '\0';
    return true;
}

static bool pvu_json_extract_double(const char *json, const char *key, double *out_val)
{
    if (!out_val) {
        return false;
    }
    const char *val = pvu_find_json_field(json, key);
    if (!val || *val == '\0') {
        return false;
    }
    char *endptr = NULL;
    errno = 0;
    double d = strtod(val, &endptr);
    if (endptr == val || errno == ERANGE || !isfinite(d)) {
        return false;
    }
    *out_val = d;
    return true;
}

static void pvu_send_cmd_ack(pvu_ndjson_ctx_t *ctx, const char *cmd, pvu_status_t st)
{
    pvu_strbuf_t sb = {NULL, 0u, 0u, false};
    pvu_sb_appendf(&sb, "{\"event\":\"cmd_ack\",\"cmd\":");
    pvu_sb_append_json_str(&sb, cmd ? cmd : "");
    pvu_sb_appendf(&sb, ",\"ok\":%s,\"status\":%d}\n",
                   (st == PVU_OK) ? "true" : "false",
                   (int)st);
    if (!sb.oom && sb.data && sb.len > 0u) {
        pvu_ndjson_write_locked(ctx, sb.data, sb.len);
    }
    free(sb.data);
}

static void pvu_handle_cmd_line(pvu_ndjson_ctx_t *ctx, const char *line)
{
    if (!line || line[0] == '\0') {
        return;
    }
    char cmd[64];
    if (!pvu_json_extract_string(line, "cmd", cmd, sizeof(cmd))) {
        pvu_send_cmd_ack(ctx, "", PVU_ERR_INVALID_ARG);
        return;
    }

    pvu_status_t st = PVU_OK;
    if (strcmp(cmd, "pause") == 0) {
        st = pvu_session_pause(ctx->session);
    } else if (strcmp(cmd, "resume") == 0) {
        st = pvu_session_resume(ctx->session);
    } else if (strcmp(cmd, "cancel") == 0) {
        st = pvu_session_cancel(ctx->session);
    } else if (strcmp(cmd, "set_rate_limit") == 0) {
        double val = 0.0;
        if (!pvu_json_extract_double(line, "value", &val) || val < 0.0) {
            st = PVU_ERR_INVALID_ARG;
        } else {
            st = pvu_session_set_rate_limit(ctx->session, val);
        }
    } else if (strcmp(cmd, "set_emit_interval_ms") == 0) {
        double val = 0.0;
        if (!pvu_json_extract_double(line, "value", &val) || val < 0.0 || val > (double)UINT32_MAX) {
            st = PVU_ERR_INVALID_ARG;
        } else {
            st = pvu_session_set_emit_interval_ms(ctx->session, (uint32_t)val);
        }
    } else if (strcmp(cmd, "snapshot") == 0) {
        pvu_session_emit_snapshot_now(ctx->session);
        st = PVU_OK;
    } else {
        st = PVU_ERR_NOT_SUPPORTED;
    }

    pvu_send_cmd_ack(ctx, cmd, st);
}

static void *pvu_ndjson_reader_main(void *arg)
{
    pvu_ndjson_ctx_t *ctx = (pvu_ndjson_ctx_t *)arg;
    char line_buf[4096];
    size_t line_len = 0u;
    bool overflow   = false;
    int stop_fd     = pvu_wakeup_fd(&ctx->stop_wakeup);

    while (!atomic_load_explicit(&ctx->stop_reader, memory_order_acquire)) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;

        pfds[nfds].fd      = ctx->fd;
        pfds[nfds].events  = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        if (stop_fd >= 0) {
            pfds[nfds].fd      = stop_fd;
            pfds[nfds].events  = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int rc = poll(pfds, nfds, 200);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (nfds == 2 && (pfds[1].revents & POLLIN) != 0) {
            pvu_wakeup_drain(&ctx->stop_wakeup);
            break;
        }
        if (rc == 0) {
            continue;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            char chunk[512];
            ssize_t n = recv(ctx->fd, chunk, sizeof(chunk), 0);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                break;
            }
            if (n == 0) {
                break; /* EOF */
            }
            for (ssize_t i = 0; i < n; ++i) {
                char c = chunk[i];
                if (c == '\n') {
                    if (!overflow) {
                        line_buf[line_len] = '\0';
                        if (line_len > 0u && line_buf[line_len - 1u] == '\r') {
                            line_buf[line_len - 1u] = '\0';
                        }
                        pvu_handle_cmd_line(ctx, line_buf);
                    } else {
                        pvu_send_cmd_ack(ctx, "", PVU_ERR_INVALID_ARG);
                    }
                    line_len = 0u;
                    overflow = false;
                } else if (!overflow) {
                    if (line_len + 1u < sizeof(line_buf)) {
                        line_buf[line_len++] = c;
                    } else {
                        overflow = true;
                    }
                }
            }
        } else if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
    }
    return NULL;
}

static void pvu_ndjson_cleanup(void *user_data)
{
    pvu_ndjson_ctx_t *ctx = (pvu_ndjson_ctx_t *)user_data;
    if (!ctx) {
        return;
    }

    if (ctx->duplex) {
        atomic_store_explicit(&ctx->stop_reader, true, memory_order_release);
        pvu_wakeup_signal(&ctx->stop_wakeup);
        if (ctx->fd >= 0) {
            (void)shutdown(ctx->fd, SHUT_RD);
        }
        if (ctx->reader_started) {
            (void)pthread_join(ctx->reader_thread, NULL);
            ctx->reader_started = false;
        }
        pvu_wakeup_destroy(&ctx->stop_wakeup);
    }

    pthread_mutex_lock(&ctx->write_mu);
    if (ctx->owns_fd && ctx->fd >= 0) {
        (void)close(ctx->fd);
        ctx->fd = -1;
    }
    pthread_mutex_unlock(&ctx->write_mu);

    pthread_mutex_destroy(&ctx->write_mu);
    free(ctx);
}

static int pvu_connect_unix_socket(const char *unix_socket_path, pvu_status_t *out_err)
{
    struct sockaddr_un addr;
    if (strlen(unix_socket_path) >= sizeof(addr.sun_path)) {
        *out_err = PVU_ERR_INVALID_ARG;
        return -1;
    }

    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        *out_err = PVU_ERR_IO;
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, unix_socket_path, strlen(unix_socket_path) + 1u);

    if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        (void)close(sfd);
        *out_err = PVU_ERR_IO;
        return -1;
    }

    *out_err = PVU_OK;
    return sfd;
}

pvu_status_t pvu_sink_ndjson_attach_fd(pvu_session_t session, int fd, uint64_t *out_listener_id)
{
    if (!session || fd < 0) {
        return PVU_ERR_INVALID_ARG;
    }
    pvu_ndjson_ctx_t *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return PVU_ERR_NO_MEMORY;
    }
    if (pthread_mutex_init(&ctx->write_mu, NULL) != 0) {
        free(ctx);
        return PVU_ERR_IO;
    }
    ctx->fd            = fd;
    ctx->owns_fd       = false;
    ctx->is_socket     = false;
    ctx->duplex        = false;
    ctx->session       = session;
    ctx->stop_wakeup.read_fd  = -1;
    ctx->stop_wakeup.write_fd = -1;

    pvu_status_t st = pvu_session_add_listener_ex(session,
                                                  pvu_ndjson_callback,
                                                  ctx,
                                                  pvu_ndjson_cleanup,
                                                  out_listener_id);
    if (st != PVU_OK) {
        pthread_mutex_destroy(&ctx->write_mu);
        free(ctx);
    }
    return st;
}

pvu_status_t pvu_sink_ndjson_attach_socket(pvu_session_t session,
                                           const char *unix_socket_path,
                                           uint64_t *out_listener_id)
{
    if (!session || !unix_socket_path || unix_socket_path[0] == '\0') {
        return PVU_ERR_INVALID_ARG;
    }

    pvu_status_t conn_err = PVU_OK;
    int sfd = pvu_connect_unix_socket(unix_socket_path, &conn_err);
    if (sfd < 0) {
        return conn_err;
    }

    pvu_ndjson_ctx_t *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) {
        (void)close(sfd);
        return PVU_ERR_NO_MEMORY;
    }
    if (pthread_mutex_init(&ctx->write_mu, NULL) != 0) {
        (void)close(sfd);
        free(ctx);
        return PVU_ERR_IO;
    }
    ctx->fd        = sfd;
    ctx->owns_fd   = true;
    ctx->is_socket = true;
    ctx->duplex    = false;
    ctx->session   = session;
    ctx->stop_wakeup.read_fd  = -1;
    ctx->stop_wakeup.write_fd = -1;

    pvu_status_t st = pvu_session_add_listener_ex(session,
                                                  pvu_ndjson_callback,
                                                  ctx,
                                                  pvu_ndjson_cleanup,
                                                  out_listener_id);
    if (st != PVU_OK) {
        pthread_mutex_destroy(&ctx->write_mu);
        (void)close(sfd);
        free(ctx);
    }
    return st;
}

pvu_status_t pvu_sink_ndjson_attach_duplex_socket(pvu_session_t session,
                                                  const char *unix_socket_path,
                                                  uint64_t *out_listener_id)
{
    if (!session || !unix_socket_path || unix_socket_path[0] == '\0') {
        return PVU_ERR_INVALID_ARG;
    }

    pvu_status_t conn_err = PVU_OK;
    int sfd = pvu_connect_unix_socket(unix_socket_path, &conn_err);
    if (sfd < 0) {
        return conn_err;
    }

    pvu_ndjson_ctx_t *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) {
        (void)close(sfd);
        return PVU_ERR_NO_MEMORY;
    }
    if (pthread_mutex_init(&ctx->write_mu, NULL) != 0) {
        (void)close(sfd);
        free(ctx);
        return PVU_ERR_IO;
    }
    if (pvu_wakeup_init(&ctx->stop_wakeup) != PVU_OK) {
        pthread_mutex_destroy(&ctx->write_mu);
        (void)close(sfd);
        free(ctx);
        return PVU_ERR_IO;
    }

    ctx->fd        = sfd;
    ctx->owns_fd   = true;
    ctx->is_socket = true;
    ctx->duplex    = true;
    ctx->session   = session;
    atomic_init(&ctx->stop_reader, false);

    uint64_t lid = 0u;
    pvu_status_t st = pvu_session_add_listener_ex(session,
                                                  pvu_ndjson_callback,
                                                  ctx,
                                                  pvu_ndjson_cleanup,
                                                  &lid);
    if (st != PVU_OK) {
        pvu_wakeup_destroy(&ctx->stop_wakeup);
        pthread_mutex_destroy(&ctx->write_mu);
        (void)close(sfd);
        free(ctx);
        return st;
    }

    if (pthread_create(&ctx->reader_thread, NULL, pvu_ndjson_reader_main, ctx) != 0) {
        (void)pvu_session_remove_listener(session, lid);
        return PVU_ERR_IO;
    }
    ctx->reader_started = true;

    if (out_listener_id) {
        *out_listener_id = lid;
    }
    return PVU_OK;
}
