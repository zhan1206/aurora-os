/*
 * http.c - HTTP Client
 */

#include "net.h"
#include "log.h"
#include "string.h"
#include "../mem.h"
#include "../sched.h"   /* FIXED (v4.5.2): P2-TCP-CONNSTATE — schedule() */
#include <stdint.h>

/* ================================================================
 * Parse URL into hostname, port, and path
 * Format: http://hostname[:port][/path]
 * ================================================================ */
static int http_parse_url(const char *url, char *hostname, int hostname_size,
                           uint16_t *port, char *path, int path_size) {
    if (!url || !hostname || !port || !path) return -1;

    /* Skip "http://" prefix */
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    }

    /* Extract hostname */
    const char *host_start = p;
    const char *host_end = p;
    while (*host_end && *host_end != ':' && *host_end != '/' && *host_end != '\0') {
        host_end++;
    }
    int host_len = (int)(host_end - host_start);
    if (host_len <= 0 || host_len >= hostname_size) return -1;
    memcpy(hostname, host_start, (size_t)host_len);
    hostname[host_len] = '\0';

    p = host_end;

    /* Extract port */
    *port = HTTP_DEFAULT_PORT;
    if (*p == ':') {
        p++;
        uint16_t custom_port = 0;
        while (*p >= '0' && *p <= '9') {
            custom_port = (uint16_t)(custom_port * 10 + (uint16_t)(*p - '0'));
            p++;
        }
        if (custom_port > 0) {
            *port = custom_port;
        }
    }

    /* Extract path */
    if (*p == '/') {
        const char *path_start = p;
        int path_len = 0;
        while (*p && path_len < path_size - 1) {
            p++;
            path_len++;
        }
        if (path_len > 0) {
            memcpy(path, path_start, (size_t)path_len);
            path[path_len] = '\0';
        } else {
            path[0] = '/';
            path[1] = '\0';
        }
    } else {
        path[0] = '/';
        path[1] = '\0';
    }

    return 0;
}

/* ================================================================
 * http_get - Perform HTTP GET request
 * ================================================================ */
/* FIXED (v4.3.9): RUN-03 — Add timeout to HTTP GET to prevent hangs */
int http_get(const char *url, char *response_buf, size_t buf_size, int timeout_ms) {
    if (!url || !response_buf || buf_size == 0) return -1;

    if (timeout_ms <= 0) timeout_ms = 5000;  /* default 5 seconds */

    char hostname[256];
    uint16_t port;
    char path[512];

    if (http_parse_url(url, hostname, (int)sizeof(hostname),
                        &port, path, (int)sizeof(path)) < 0) {
        log_printf(LOG_LEVEL_ERR, "http: failed to parse URL '%s'\n", url);
        return -1;
    }

    log_printf(LOG_LEVEL_DEBUG, "http: GET %s:%d%s\n", hostname, port, path);

    /* Resolve hostname via DNS */
    uint8_t server_ip[4];
    if (dns_query(hostname, server_ip) < 0) {
        log_printf(LOG_LEVEL_ERR, "http: DNS lookup failed for %s\n",
                   hostname);
        return -1;
    }

    /* Create TCP socket and connect */
    int sock = tcp_socket_create();
    if (sock < 0) {
        log_printf(LOG_LEVEL_ERR, "http: failed to create socket\n");
        return -1;
    }

    if (tcp_connect(sock, server_ip, port) < 0) {
        log_printf(LOG_LEVEL_ERR, "http: failed to connect to %d.%d.%d.%d:%d\n",
                   server_ip[0], server_ip[1], server_ip[2], server_ip[3],
                   port);
        tcp_close(sock);
        return -1;
    }

    /* FIXED (v4.3.9): RUN-03 — timeout-aware polling across all phases */
    int timeout_remaining = timeout_ms;

    /* Wait for connection to establish (poll for SYN-ACK) */
    {
        int retry;
        for (retry = 0; retry < 50 && timeout_remaining > 0; retry++) {
            /* FIXED (v4.5.2): P2-TCP-CONNSTATE — yield so the SYN-ACK
             * actually has time to arrive.  A tight net_poll() loop
             * finished in microseconds before the reply came back, so the
             * socket was still SYN_SENT when we fell through to send(). */
            schedule();
            net_poll();
            timeout_remaining--;
            /* FIXED (v4.5.2): P2-TCP-CONNSTATE — wait for the 3-way
             * handshake to complete.  tcp_getpeername() returns the peer
             * regardless of state, so polling it broke out immediately
             * and tcp_send() hit a SYN_SENT socket. */
            if (tcp_is_connected(sock)) {
                break;
            }
        }
        if (timeout_remaining <= 0) {
            log_printf(LOG_LEVEL_ERR, "http: connect timeout\n");
            tcp_close(sock);
            return -1;
        }
    }

    /* Build HTTP request */
    char request[1024];
    int req_len = snprintf(request, sizeof(request),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Connection: close\r\n"
                           "\r\n",
                           path, hostname);

    if (req_len < 0 || req_len >= (int)sizeof(request)) {
        log_printf(LOG_LEVEL_ERR, "http: request too long\n");
        tcp_close(sock);
        return -1;
    }

    /* Send request */
    if (tcp_send(sock, request, req_len) < 0) {
        log_printf(LOG_LEVEL_ERR, "http: failed to send request\n");
        tcp_close(sock);
        return -1;
    }

    /* Receive response */
    size_t total = 0;
    int header_done = 0;
    int retry;

    /* FIXED (v4.2.9): BUG-HTTP-HEADER — Accumulate data across multiple
     * recv() calls so that the \r\n\r\n header delimiter is found even
     * when it spans recv boundaries.  The old code only searched within
     * a single tmp[] buffer.
     * FIXED (v4.5.0): P0-24 — per-request heap buffer instead of a shared
     * static: concurrent callers corrupted each other's header/body data. */
    char *http_buf = (char *)kmalloc(4096);
    if (!http_buf) { tcp_close(sock); return -1; }
    int http_buf_len = 0;

    for (retry = 0; retry < 200 && timeout_remaining > 0; retry++) {
        net_poll();
        timeout_remaining--;

        char tmp[512];
        int n = tcp_recv(sock, tmp, (int)sizeof(tmp));
        if (n < 0) break;
        if (n == 0) {
            /* No data yet, keep polling */
            continue;
        }

        /* Accumulate into http_buf */
        if (http_buf_len + n < 4096) {
            memcpy(http_buf + http_buf_len, tmp, (size_t)n);
            http_buf_len += n;
        } else {
            /* Buffer overflow — truncate */
            http_buf_len = 4096;
        }

        if (!header_done) {
            /* Find end of headers (\r\n\r\n) in accumulated buffer */
            int i;
            int header_end = -1;
            for (i = 0; i < http_buf_len - 3; i++) {
                if (http_buf[i] == '\r' && http_buf[i + 1] == '\n' &&
                    http_buf[i + 2] == '\r' && http_buf[i + 3] == '\n') {
                    header_end = i + 4;
                    break;
                }
            }

            if (header_end >= 0) {
                /* Copy body after headers */
                header_done = 1;
                int body_start = header_end;
                int body_len = http_buf_len - body_start;
                if (body_len > 0 && total < buf_size) {
                    size_t copy = (size_t)body_len;
                    if (total + copy > buf_size) copy = buf_size - total;
                    memcpy(response_buf + total, http_buf + body_start, copy);
                    total += copy;
                }
            }
        } else {
            /* Already past headers, copy body directly */
            if (n > 0 && total < buf_size) {
                size_t copy = (size_t)n;
                if (total + copy > buf_size) copy = buf_size - total;
                memcpy(response_buf + total, tmp, copy);
                total += copy;
            }
        }

        if (header_done && total >= buf_size) break;
    }

    tcp_close(sock);
    kfree(http_buf);   /* FIXED (v4.5.0): P0-24 — per-request buffer */

    if (total > 0) {
        /*
         * FIXED (v4.1.8): Null-terminate the response buffer so the
         * caller can safely use string operations on it.  Without this,
         * the caller would read past the valid data.  (L-14)
         */
        if (total < buf_size) {
            response_buf[total] = '\0';
        } else {
            response_buf[buf_size - 1] = '\0';
        }
        log_printf(LOG_LEVEL_DEBUG, "http: received %u bytes\n",
                   (unsigned int)total);
        return (int)total;
    }

    log_printf(LOG_LEVEL_ERR, "http: no response body\n");
    return -1;
}