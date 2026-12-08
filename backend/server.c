/* =====================================================================
 * server.c - minimal Linux HTTP/1.1 server for the Sleeping TA dashboard
 *
 *  * one detached thread per connection (pthread_create)
 *  * serves the static frontend from ../frontend
 *  * delegates /api/... requests to api.c (JSON responses)
 *  * port 8081 by default (argv[1] or $PORT may override)
 *
 * Build:  make            (run from the backend/ directory)
 * Run:    ./sleeping-ta-server 8081
 * ===================================================================== */
#define _GNU_SOURCE
#include "api.h"
#include "simulation.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_PORT 8081
#define REQ_MAX      16384
#define BODY_MAX     4096

static char docroot[PATH_MAX];
static int  listen_fd = -1;
static volatile sig_atomic_t stop_requested = 0;

/* ---------------------------------------------------------------------
 * Signal handling: break accept() and shut the simulation down cleanly
 * --------------------------------------------------------------------- */
static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
    if (listen_fd >= 0) shutdown(listen_fd, SHUT_RDWR);
}

/* ---------------------------------------------------------------------
 * Static files
 * --------------------------------------------------------------------- */
static const char *mime_type(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (strcasecmp(dot, ".html") == 0) return "text/html; charset=utf-8";
    if (strcasecmp(dot, ".css")  == 0) return "text/css; charset=utf-8";
    if (strcasecmp(dot, ".js")   == 0) return "text/javascript; charset=utf-8";
    if (strcasecmp(dot, ".json") == 0) return "application/json";
    if (strcasecmp(dot, ".svg")  == 0) return "image/svg+xml";
    if (strcasecmp(dot, ".png")  == 0) return "image/png";
    if (strcasecmp(dot, ".ico")  == 0) return "image/x-icon";
    return "application/octet-stream";
}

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

static void send_simple(int fd, int status, const char *reason,
                        const char *ctype, const char *body, size_t blen)
{
    char header[320];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     status, reason, ctype, blen);
    write_all(fd, header, (size_t)n);
    if (blen) write_all(fd, body, blen);
}

static void send_text(int fd, int status, const char *reason, const char *text)
{
    send_simple(fd, status, reason, "text/plain; charset=utf-8",
                text, strlen(text));
}

static void serve_static(int fd, const char *path)
{
    if (strstr(path, "..")) {
        send_text(fd, 403, "Forbidden", "403 Forbidden\n");
        return;
    }

    char rel[PATH_MAX];
    if (strcmp(path, "/") == 0) {
        snprintf(rel, sizeof(rel), "/index.html");
    } else {
        snprintf(rel, sizeof(rel), "%s", path);
    }

    char full[PATH_MAX];
    int len = snprintf(full, sizeof(full), "%s%s", docroot, rel);
    if (len < 0 || (size_t)len >= sizeof(full)) {
        send_text(fd, 414, "URI Too Long", "414 URI Too Long\n");
        return;
    }

    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_text(fd, 404, "Not Found", "404 Not Found\n");
        return;
    }

    FILE *f = fopen(full, "rb");
    if (!f) {
        send_text(fd, 500, "Internal Server Error", "500 Internal Server Error\n");
        return;
    }

    size_t size = (size_t)st.st_size;
    char *buf = malloc(size ? size : 1);
    if (!buf) {
        fclose(f);
        send_text(fd, 500, "Internal Server Error", "500 Internal Server Error\n");
        return;
    }
    size_t got = fread(buf, 1, size, f);
    fclose(f);

    send_simple(fd, 200, "OK", mime_type(full), buf, got);
    free(buf);
}

/* ---------------------------------------------------------------------
 * One HTTP request per connection
 * --------------------------------------------------------------------- */
static void handle_connection(int fd)
{
    char req[REQ_MAX + 1];
    size_t used = 0;
    req[0] = '\0';

    while (used < REQ_MAX) {
        ssize_t n = recv(fd, req + used, REQ_MAX - used, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) break;
        used += (size_t)n;
        req[used] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (used == 0) return;

    char *header_end = strstr(req, "\r\n\r\n");
    if (!header_end) {
        send_text(fd, 400, "Bad Request", "400 Bad Request\n");
        return;
    }

    char method[8]  = {0};
    char target[1024] = {0};
    if (sscanf(req, "%7s %1023s", method, target) != 2) {
        send_text(fd, 400, "Bad Request", "400 Bad Request\n");
        return;
    }

    size_t head_len = (size_t)(header_end - req) + 4;

    /* request body (only for POST /api/... requests) */
    static const char *cl_key = "\r\nContent-Length:";
    char *cl = strcasestr(req, cl_key);
    size_t content_length = 0;
    if (cl && (size_t)(cl - req) < head_len) {
        long v = strtol(cl + strlen(cl_key), NULL, 10);
        if (v > 0) content_length = (size_t)v;
    }
    if (content_length >= BODY_MAX) {
        send_text(fd, 413, "Payload Too Large", "413 Payload Too Large\n");
        return;
    }

    char body[BODY_MAX];
    size_t have = used > head_len ? used - head_len : 0;
    if (have > BODY_MAX - 1) have = BODY_MAX - 1;
    if (have) memcpy(body, req + head_len, have);
    while (have < content_length) {
        ssize_t n = recv(fd, body + have, content_length - have, 0);
        if (n <= 0) break;
        have += (size_t)n;
    }
    body[have] = '\0';

    /* split target into path and query string */
    char path[1024];
    snprintf(path, sizeof(path), "%s", target);
    char *query = strchr(path, '?');
    if (query) {
        *query++ = '\0';
    } else {
        query = path + strlen(path);
    }

    if (api_handles(path)) {
        api_dispatch(fd, method, path, query, body);
    } else if (strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) {
        serve_static(fd, path);
    } else {
        send_text(fd, 405, "Method Not Allowed", "405 Method Not Allowed\n");
    }
}

/* ---------------------------------------------------------------------
 * Connection threads
 * --------------------------------------------------------------------- */
typedef struct { int fd; } conn_t;

static void *conn_thread(void *arg)
{
    conn_t *c = arg;
    int fd = c->fd;
    free(c);

    handle_connection(fd);
    close(fd);
    return NULL;
}

/* ---------------------------------------------------------------------
 * Document root: ./frontend, else <exe dir>/../frontend
 * --------------------------------------------------------------------- */
static int resolve_docroot(void)
{
    if (access("frontend/index.html", R_OK) == 0) {
        if (realpath("frontend", docroot)) return 0;
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) *slash = '\0';
        char candidate[PATH_MAX + 16];
        int len = snprintf(candidate, sizeof(candidate), "%s/../frontend", exe);
        if (len > 0 && (size_t)len < sizeof(candidate) && realpath(candidate, docroot)) {
            return 0;
        }
    }
    return -1;
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;

    const char *env_port = getenv("PORT");
    if (env_port && *env_port) port = atoi(env_port);
    if (argc > 1) port = atoi(argv[1]);
    if (port < 1 || port > 65535) port = DEFAULT_PORT;

    if (resolve_docroot() != 0) {
        fprintf(stderr, "[server] warning: frontend/ not found, static files disabled\n");
        docroot[0] = '\0';
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("[server] socket");
        return 1;
    }

    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("[server] bind");
        fprintf(stderr, "[server] port %d is busy - stop the other process or use PORT=8082\n", port);
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 64) != 0) {
        perror("[server] listen");
        close(listen_fd);
        return 1;
    }

    printf("==============================================================\n");
    printf(" Sleeping Teaching Assistant - web simulation\n");
    printf(" Dashboard : http://localhost:%d\n", port);
    printf(" API       : http://localhost:%d/api/status\n", port);
    printf(" Served from: %s\n", docroot[0] ? docroot : "(no static files)");
    printf(" Press Ctrl+C to stop\n");
    printf("==============================================================\n");
    fflush(stdout);

    while (!stop_requested) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(listen_fd, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (stop_requested) break;
            perror("[server] accept");
            continue;
        }

        conn_t *c = malloc(sizeof(*c));
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;

        pthread_t tid;
        if (pthread_create(&tid, NULL, conn_thread, c) != 0) {
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(tid);
    }

    printf("\n[server] shutting down, stopping simulation threads...\n");
    close(listen_fd);
    listen_fd = -1;
    sim_shutdown();
    printf("[server] all threads joined, semaphores destroyed, bye\n");
    return 0;
}
