/* =====================================================================
 * api.c - JSON layer between the HTTP server and the simulation engine
 *
 * Endpoints
 *   GET  /api/health            -> {"ok":true}
 *   GET  /api/status?since=N    -> full state + events with seq > N
 *   POST /api/start             -> {"students":n,"chairs":n,"speed":x}
 *   POST /api/stop
 *   POST /api/reset
 *   POST /api/speed             -> {"speed":x}
 * ===================================================================== */
#define _GNU_SOURCE
#include "api.h"
#include "simulation.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ---------------------------------------------------------------------
 * Tiny growable string builder for JSON output
 * --------------------------------------------------------------------- */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    int    failed;
} sb_t;

static int sb_reserve(sb_t *sb, size_t extra)
{
    if (sb->failed) return -1;
    if (sb->len + extra + 1 <= sb->cap) return 0;

    size_t cap = sb->cap ? sb->cap : 4096;
    while (cap < sb->len + extra + 1) cap *= 2;

    char *p = realloc(sb->data, cap);
    if (!p) {
        sb->failed = 1;
        return -1;
    }
    sb->data = p;
    sb->cap  = cap;
    return 0;
}

static void sb_printf(sb_t *sb, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);

    if (need < 0) {
        sb->failed = 1;
        va_end(ap2);
        return;
    }
    if (sb_reserve(sb, (size_t)need) != 0) {
        va_end(ap2);
        return;
    }
    vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
}

/* JSON string escaping: quotes, backslashes and control characters */
static void sb_json_string(sb_t *sb, const char *s)
{
    sb_printf(sb, "\"");
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"':  sb_printf(sb, "\\\""); break;
        case '\\': sb_printf(sb, "\\\\"); break;
        case '\n': sb_printf(sb, "\\n");  break;
        case '\r': sb_printf(sb, "\\r");  break;
        case '\t': sb_printf(sb, "\\t");  break;
        default:
            if (c < 0x20) sb_printf(sb, "\\u%04x", c);
            else          sb_printf(sb, "%c", c);
        }
    }
    sb_printf(sb, "\"");
}

/* ---------------------------------------------------------------------
 * HTTP response helpers
 * --------------------------------------------------------------------- */
static void write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return;
        }
        p   += n;
        len -= (size_t)n;
    }
}

static void send_payload(int fd, int status, const char *ctype,
                         const char *body, size_t blen)
{
    const char *reason = "OK";
    if (status == 400) reason = "Bad Request";
    else if (status == 404) reason = "Not Found";
    else if (status == 405) reason = "Method Not Allowed";
    else if (status == 409) reason = "Conflict";
    else if (status == 500) reason = "Internal Server Error";

    char header[320];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     status, reason, ctype, blen);
    write_all(fd, header, (size_t)n);
    if (blen) write_all(fd, body, blen);
}

static void send_json(int fd, int status, sb_t *sb)
{
    if (sb->failed) {
        const char *err = "{\"ok\":false,\"error\":\"out of memory\"}";
        send_payload(fd, 500, "application/json", err, strlen(err));
        free(sb->data);
        return;
    }
    send_payload(fd, status, "application/json", sb->data, sb->len);
    free(sb->data);
}

static void send_error(int fd, int status, const char *message)
{
    sb_t sb = {0};
    sb_printf(&sb, "{\"ok\":false,\"error\":");
    sb_json_string(&sb, message);
    sb_printf(&sb, "}");
    send_json(fd, status, &sb);
}

/* ---------------------------------------------------------------------
 * Very small JSON body reader (only flat objects are needed here)
 * --------------------------------------------------------------------- */
static const char *find_key(const char *body, const char *key)
{
    if (!body) return NULL;
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);

    const char *p = strstr(body, pattern);
    if (!p) return NULL;
    p += strlen(pattern);
    while (*p && *p != ':') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static int body_int(const char *body, const char *key, int fallback)
{
    const char *p = find_key(body, key);
    if (!p) return fallback;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return fallback;
    return (int)v;
}

static double body_double(const char *body, const char *key, double fallback)
{
    const char *p = find_key(body, key);
    if (!p) return fallback;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return fallback;
    return v;
}

/* ---------------------------------------------------------------------
 * Handlers
 * --------------------------------------------------------------------- */
static const char *student_state_name(int s)
{
    switch (s) {
    case ST_WAITING: return "waiting";
    case ST_HELP:    return "help";
    default:         return "programming";
    }
}

static void handle_status(int fd, const char *query)
{
    long since = 0;
    long client_gen = -1;
    if (query) {
        const char *p = strstr(query, "since=");
        if (p) since = strtol(p + 6, NULL, 10);
        p = strstr(query, "gen=");
        if (p) client_gen = strtol(p + 4, NULL, 10);
    }

    sim_view_t *v = malloc(sizeof(*v));
    if (!v) {
        send_error(fd, 500, "out of memory");
        return;
    }
    sim_snapshot(v);

    /* A new run restarts event ids at 1. If the browser is still asking
     * from an older generation, ignore its "since" cursor. */
    if (client_gen >= 0 && client_gen != v->generation) since = 0;

    sb_t sb = {0};
    sb_printf(&sb,
              "{\"ok\":true,\"generation\":%d,\"running\":%s,"
              "\"students\":%d,\"chairs\":%d,\"speed\":%.2f,"
              "\"waiting\":%d,\"freeChairs\":%d,"
              "\"ta\":{\"state\":\"%s\",\"student\":%d},"
              "\"stats\":{\"sessions\":%ld,\"turnedAway\":%ld,"
              "\"events\":%ld,\"uptimeMs\":%ld},",
              v->generation, v->running ? "true" : "false",
              v->students, v->chairs, v->speed,
              v->waiting, v->free_chairs,
              v->ta_state == TA_HELPING ? "helping" : "sleeping",
              v->ta_student,
              v->sessions_completed, v->turned_away,
              v->events_total, v->uptime_ms);

    sb_printf(&sb, "\"studentsState\":[");
    for (int i = 0; i < v->students; i++) {
        sb_printf(&sb, "%s{\"id\":%d,\"state\":\"%s\"}",
                  i ? "," : "", i, student_state_name(v->student_state[i]));
    }
    sb_printf(&sb, "],\"lastSeq\":%ld,\"events\":[", v->events_total);

    int emitted = 0;
    for (int i = 0; i < v->event_count; i++) {
        sim_event_t *e = &v->events[i];
        if (e->seq <= since) continue;
        sb_printf(&sb, "%s{\"seq\":%d,\"time\":\"%s\",\"level\":%d,"
                       "\"student\":%d,\"msg\":",
                  emitted ? "," : "", e->seq, e->time, e->level, e->student);
        sb_json_string(&sb, e->msg);
        sb_printf(&sb, "}");
        emitted++;
    }
    sb_printf(&sb, "]}");

    free(v);
    send_json(fd, 200, &sb);
}

static void handle_start(int fd, const char *body)
{
    int students = body_int(body, "students", 5);
    int chairs   = body_int(body, "chairs", 3);
    double speed = body_double(body, "speed", 1.0);

    if (sim_start(students, chairs, speed) != 0) {
        send_error(fd, 409, "simulation is already running");
        return;
    }

    sb_t sb = {0};
    sb_printf(&sb, "{\"ok\":true,\"message\":\"simulation started\"}");
    send_json(fd, 200, &sb);
}

static void handle_stop(int fd)
{
    sim_stop();
    sb_t sb = {0};
    sb_printf(&sb, "{\"ok\":true,\"message\":\"simulation stopped\"}");
    send_json(fd, 200, &sb);
}

static void handle_reset(int fd)
{
    sim_reset();
    sb_t sb = {0};
    sb_printf(&sb, "{\"ok\":true,\"message\":\"simulation reset\"}");
    send_json(fd, 200, &sb);
}

static void handle_speed(int fd, const char *body)
{
    double speed = body_double(body, "speed", -1.0);
    if (speed < 0) {
        send_error(fd, 400, "missing \"speed\" value");
        return;
    }
    sim_set_speed(speed);

    sb_t sb = {0};
    sb_printf(&sb, "{\"ok\":true,\"speed\":%.2f}", speed);
    send_json(fd, 200, &sb);
}

/* ---------------------------------------------------------------------
 * Router
 * --------------------------------------------------------------------- */
int api_handles(const char *path)
{
    return path && strncmp(path, "/api/", 5) == 0;
}

void api_dispatch(int fd, const char *method, const char *path,
                  const char *query, const char *body)
{
    int is_get  = method && strcmp(method, "GET") == 0;
    int is_post = method && strcmp(method, "POST") == 0;

    if (strcmp(path, "/api/status") == 0 && is_get) {
        handle_status(fd, query ? query : "");
    } else if (strcmp(path, "/api/health") == 0 && is_get) {
        sb_t sb = {0};
        sb_printf(&sb, "{\"ok\":true,\"service\":\"sleeping-ta\"}");
        send_json(fd, 200, &sb);
    } else if (strcmp(path, "/api/start") == 0 && is_post) {
        handle_start(fd, body);
    } else if (strcmp(path, "/api/stop") == 0 && is_post) {
        handle_stop(fd);
    } else if (strcmp(path, "/api/reset") == 0 && is_post) {
        handle_reset(fd);
    } else if (strcmp(path, "/api/speed") == 0 && is_post) {
        handle_speed(fd, body);
    } else if (strcmp(path, "/api/status") == 0 || strcmp(path, "/api/start") == 0 ||
               strcmp(path, "/api/stop")   == 0 || strcmp(path, "/api/reset") == 0 ||
               strcmp(path, "/api/speed")  == 0 || strcmp(path, "/api/health") == 0) {
        send_error(fd, 405, "method not allowed");
    } else {
        send_error(fd, 404, "unknown endpoint");
    }
}
