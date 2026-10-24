/*
 * http.c - HTTP/1.1 GET client
 *
 * FIXED (v4.6.0): RPT-§11.5 — the previous implementation had a fake
 * timeout (it decremented a counter once per loop iteration, unrelated to
 * real time), never looked at Content-Length or the connection's FIN, and
 * therefore reported truncated responses as success.  It also parsed the
 * port with a wrapping uint16_t.  This version:
 *   - uses a real wall-clock deadline for every phase;
 *   - sends the request until tcp_send() has accepted all of it;
 *   - parses the Content-Length header and stops exactly at the end of
 *     the body, or (no Content-Length) waits for the peer's FIN;
 *   - returns an error when the body is short of Content-Length or the
 *     connection times out mid-body.
 */

#include "net.h"
#include "log.h"
#include "string.h"
#include "../mem.h"
#include "../perf.h"    /* FIXED (v4.6.0): RPT-§11.5 — real time source */
#include "../sched.h"   /* FIXED (v4.5.2): P2-TCP-CONNSTATE — schedule() */
#include <stdint.h>

static inline uint64_t http_now_ms(void) {
    return perf_get_ticks() * 10;
}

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
    } else if (strncmp(p, "https://", 8) == 0) {
        return -1;   /* no TLS in this stack */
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

    /* Extract port.
     * FIXED (v4.6.0): RPT-§11.5 — the old code accumulated digits into a
     * uint16_t, so ":70000" wrapped to 4464 and connected to the wrong
     * port.  Accumulate in 32 bits and reject out-of-range values. */
    *port = HTTP_DEFAULT_PORT;
    if (*p == ':') {
        p++;
        uint32_t custom_port = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            custom_port = custom_port * 10 + (uint32_t)(*p - '0');
            if (custom_port > 65535) return -1;
            digits++;
            p++;
        }
        if (digits == 0) return -1;
        if (custom_port == 0) return -1;
        *port = (uint16_t)custom_port;
    }

    /* Extract path */
    if (*p == '/') {
        const char *path_start = p;
        int path_len = 0;
        while (*p && path_len < path_size - 1) {
            p++;
            path_len++;
        }
        memcpy(path, path_start, (size_t)path_len);
        path[path_len] = '\0';
    } else if (*p == '\0') {
        path[0] = '/';
        path[1] = '\0';
    } else {
        return -1;
    }

    return 0;
}

/* Case-insensitive prefix match for header names. */
static int http_name_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *b == '\0';
}

/* Find header "name:" inside the header block (NUL-terminated).
 * Returns 1 and copies the trimmed value into out when found. */
static int http_find_header(const char *head, const char *name,
                            char *out, int out_size) {
    const char *line = head;
    int name_len = (int)strlen(name);
    while (line && *line) {
        const char *eol = line;
        while (*eol && *eol != '\r' && *eol != '\n') eol++;
        if ((eol - line) > name_len && line[name_len] == ':' &&
            http_name_eq(line, name)) {
            const char *v = line + name_len + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            int n = 0;
            while (v < eol && n < out_size - 1) out[n++] = *v++;
            while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
            out[n] = '\0';
            return 1;
        }
        line = eol;
        while (*line == '\r' || *line == '\n') line++;
    }
    return 0;
}

/* Parse a decimal Content-Length.  Returns -1 when absent/invalid. */
static long http_parse_content_length(const char *head) {
    char val[24];
    if (!http_find_header(head, "Content-Length", val, (int)sizeof(val))) {
        return -1;
    }
    long n = 0;
    for (const char *p = val; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        if (n > (long)1e9) return -1;       /* implausible / overflow guard */
        n = n * 10 + (*p - '0');
    }
    return n;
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

    /* FIXED (v4.6.0): RPT-§11.5 — single wall-clock deadline for the whole
     * request (the old `timeout_remaining--` loop was unrelated to time). */
    uint64_t deadline = http_now_ms() + (uint64_t)timeout_ms;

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

    /* Wait for connection to establish (poll for SYN-ACK) */
    {
        int connected = 0;
        while (http_now_ms() < deadline) {
            /* FIXED (v4.5.2): P2-TCP-CONNSTATE — yield so the SYN-ACK
             * actually has time to arrive. */
            schedule();
            net_poll();
            if (tcp_is_connected(sock)) {
                connected = 1;
                break;
            }
            if (tcp_socket_state(sock) < 0) break;   /* socket died */
        }
        if (!connected) {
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
                           "User-Agent: AuroraOS/4.6\r\n"
                           "\r\n",
                           path, hostname);

    if (req_len < 0 || req_len >= (int)sizeof(request)) {
        log_printf(LOG_LEVEL_ERR, "http: request too long\n");
        tcp_close(sock);
        return -1;
    }

    /* Send request — tcp_send() may accept only part of it or return
     * EAGAIN while the congestion/receive window is closed. */
    {
        int sent = 0;
        while (sent < req_len && http_now_ms() < deadline) {
            int n = tcp_send(sock, request + sent, req_len - sent);
            if (n > 0) {
                sent += n;
                continue;
            }
            net_poll();
            schedule();
        }
        if (sent < req_len) {
            log_printf(LOG_LEVEL_ERR, "http: failed to send request\n");
            tcp_close(sock);
            return -1;
        }
    }

    /* Receive response.
     * FIXED (v4.2.9): BUG-HTTP-HEADER — accumulate header bytes across
     * recv() calls.  FIXED (v4.5.0): P0-24 — per-request heap buffer.
     * FIXED (v4.6.0): RPT-§11.5 — parse Content-Length and detect a
     * truncated body instead of returning partial data as success. */
    size_t total = 0;
    int header_done = 0;
    int header_len = 0;
    long content_length = -1;
    int status_ok = 0;
    int done = 0;
    int failed = 0;

    char *head = (char *)kmalloc(4096);
    if (!head) { tcp_close(sock); return -1; }
    head[0] = '\0';

    while (!done && !failed && http_now_ms() < deadline) {
        net_poll();

        char tmp[512];
        int n = tcp_recv(sock, tmp, (int)sizeof(tmp));
        if (n < 0) break;

        if (n == 0) {
            /* No data now.  If the peer closed and no Content-Length was
             * announced, the body is EOF-terminated: we are done. */
            if (header_done && content_length < 0 && tcp_peer_closed(sock)) {
                done = 1;
                continue;
            }
            if (tcp_peer_closed(sock) && header_done &&
                content_length >= 0 && (long)total < content_length) {
                failed = 1;   /* peer closed before the announced length */
                continue;
            }
            if (tcp_socket_state(sock) < 0) break;
            schedule();
            continue;
        }

        if (!header_done) {
            /* Accumulate headers (bounded). */
            if (header_len + n >= 4096) {
                log_printf(LOG_LEVEL_ERR, "http: response header too large\n");
                failed = 1;
                break;
            }
            memcpy(head + header_len, tmp, (size_t)n);
            header_len += n;
            head[header_len] = '\0';

            int hdr_end = -1;
            for (int i = 0; i + 3 < header_len; i++) {
                if (head[i] == '\r' && head[i + 1] == '\n' &&
                    head[i + 2] == '\r' && head[i + 3] == '\n') {
                    hdr_end = i + 4;
                    break;
                }
            }
            if (hdr_end < 0) {
                continue;   /* need more header bytes */
            }

            /* Status line: "HTTP/1.x NNN ..." */
            if (header_len < 12 || strncmp(head, "HTTP/", 5) != 0) {
                log_printf(LOG_LEVEL_ERR, "http: malformed status line\n");
                failed = 1;
                break;
            }
            {
                int code = 0;
                const char *sp = head;
                while (*sp && *sp != ' ') sp++;
                if (*sp == ' ') {
                    sp++;
                    for (int i = 0; i < 3 && sp[i] >= '0' && sp[i] <= '9'; i++) {
                        code = code * 10 + (sp[i] - '0');
                    }
                }
                if (code < 200 || code >= 400) {
                    log_printf(LOG_LEVEL_ERR, "http: server status %d\n", code);
                    failed = 1;
                    break;
                }
                status_ok = 1;
            }

            {
                char te[32];
                if (http_find_header(head, "Transfer-Encoding", te,
                                     (int)sizeof(te)) &&
                    http_name_eq(te, "chunked")) {
                    log_printf(LOG_LEVEL_ERR,
                               "http: chunked responses are not supported\n");
                    failed = 1;
                    break;
                }
            }
            content_length = http_parse_content_length(head);
            header_done = 1;

            /* Copy the body bytes that were buffered after the header. */
            int body_len = header_len - hdr_end;
            if (body_len > 0) {
                size_t copy = (size_t)body_len;
                if (copy > buf_size) copy = buf_size;
                memcpy(response_buf, head + hdr_end, copy);
                total = copy;
            }
            if (content_length >= 0 && (long)total >= content_length) {
                done = 1;
            }
        } else {
            size_t copy = (size_t)n;
            if (copy > buf_size - total) copy = buf_size - total;
            if (copy > 0) {
                memcpy(response_buf + total, tmp, copy);
                total += copy;
            }
            if (content_length >= 0 && (long)total >= content_length) {
                done = 1;
            } else if (total >= buf_size) {
                /* Caller's buffer is full: stop even if the body is longer. */
                done = 1;
            }
        }
    }

    tcp_close(sock);
    kfree(head);

    if (failed) {
        return -1;
    }
    if (!header_done) {
        log_printf(LOG_LEVEL_ERR, "http: no response headers\n");
        return -1;
    }
    if (content_length >= 0 && (long)total < content_length) {
        /* FIXED (v4.6.0): RPT-§11.5 — do not report a truncated body as a
         * successful transfer. */
        log_printf(LOG_LEVEL_ERR, "http: truncated body (%u/%ld bytes)\n",
                   (unsigned)total, content_length);
        return -1;
    }
    if (!status_ok) {
        return -1;
    }

    if (total > 0) {
        /* FIXED (v4.1.8): Null-terminate the response buffer so the caller
         * can safely use string operations on it.  (L-14) */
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
