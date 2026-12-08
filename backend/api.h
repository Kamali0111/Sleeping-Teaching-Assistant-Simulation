/* =====================================================================
 * api.h - HTTP API surface of the Sleeping TA simulation
 * ===================================================================== */
#ifndef API_H
#define API_H

#include <stddef.h>

/* True for every path starting with "/api/" */
int api_handles(const char *path);

/* Dispatch an API request and write a complete HTTP response to fd.
 * method   "GET" or "POST"
 * path     decoded path, e.g. "/api/status"
 * query    query string without '?', may be ""
 * body     request body, may be "" */
void api_dispatch(int fd, const char *method, const char *path,
                  const char *query, const char *body);

#endif /* API_H */
