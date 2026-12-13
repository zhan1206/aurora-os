/*
 * dns.c - DNS Resolver
 *
 * FIXED (v4.6.0): RPT-§11.5 — dns_resolve() never bound a receive port,
 * so the answer could never be delivered (the UDP layer had no socket to
 * enqueue into and every lookup timed out); replies were not checked
 * against the server address or the question name (stable cache-poisoning
 * path); and the cache TTL was counted in lookups instead of time (an
 * idle entry never expired).  Both resolver entry points now share one
 * validated query/response path.
 */

#include "net.h"
#include "log.h"
#include "string.h"
#include "../mem.h"
#include "../aslr.h"
#include "../sched.h"      /* FIXED (v4.2.8): BUG-DNS-BUSY — schedule() */
#include "../perf.h"       /* FIXED (v4.3.3): DNS-001 — get_uptime_ms() */
#include "../smp.h"        /* FIXED (v4.5.0): P0-22 — spin_lock etc. */
#include "../include/errno.h" /* FIXED (v4.5.0): P0-22 — EINVAL/ETIMEDOUT */
#include <stdint.h>

/* Byte order conversion */
static inline uint16_t ntohs(uint16_t n) {
    return ((n & 0xFF) << 8) | ((n & 0xFF00) >> 8);
}

static inline uint16_t htons(uint16_t n) {
    return ntohs(n);
}

/* FIXED (v4.3.3): DNS-001 — get_uptime_ms() helper for time-based timeout.
 * PIT timer runs at 100 Hz, so each tick = 10 ms. */
static inline uint64_t get_uptime_ms(void) {
    return perf_get_ticks() * 10;
}

/* FIXED (v4.3.3): DNS-001 — Retry and timeout constants */
#define DNS_MAX_RETRIES 3
#define DNS_TIMEOUT_MS  5000

/* DNS server address */
static uint8_t dns_server_ip[4] = { 8, 8, 8, 8 };  /* Default: Google DNS */

/* Ephemeral source port for DNS queries (non-zero!) */
/* FIXED (v4.5.0): P0-24 — per-query ephemeral source port.  A fixed
 * static source port made concurrent resolvers' replies ambiguous.
 * FIXED (v4.6.0): RPT-§11.5 — wrap the counter inside the ephemeral
 * range.
 * FIXED (v4.11.0): P2-59/§6.B — the comment claimed "pick the next free
 * port" but the generator only incremented a counter; the query path now
 * retries the bind on a port that udp_socket_bind() reports as taken, so
 * the claim is true. */
#define DNS_EPHEMERAL_BASE 49152
#define DNS_EPHEMERAL_END  65535
#define DNS_EPHEMERAL_TRIES 64
static uint16_t dns_ephemeral_port_counter = DNS_EPHEMERAL_BASE;

static uint16_t dns_ephemeral_port(void) {
    uint32_t span = (uint32_t)(DNS_EPHEMERAL_END - DNS_EPHEMERAL_BASE) + 1;
    uint16_t p = (uint16_t)(DNS_EPHEMERAL_BASE +
                            (__sync_fetch_and_add(&dns_ephemeral_port_counter, 1) %
                             span));
    if (p < DNS_EPHEMERAL_BASE) p = DNS_EPHEMERAL_BASE;
    return p;
}

/* DNS cache */
#define DNS_CACHE_SIZE 16
/* FIXED (v4.6.0): RPT-§11.5 — real-time TTL (the old code counted cache
 * lookups, so an idle entry never expired and a busy one expired early). */
#define DNS_CACHE_TTL_MS (300ULL * 1000ULL)   /* 5 minutes */

struct dns_cache_entry {
    uint32_t hash;
    char     hostname[256];
    uint8_t  ip[4];
    int      valid;
    uint64_t inserted_ms;   /* TTL anchor (FIXED (v4.6.0): RPT-§11.5) */
    uint64_t last_used_ms;  /* LRU anchor for eviction */
};

static struct dns_cache_entry dns_cache[DNS_CACHE_SIZE];
static spinlock_t dns_cache_lock;  /* FIXED (v4.2.2): protect DNS cache */

/* Simple hash function for hostname */
static uint32_t dns_hash(const char *hostname) {
    uint32_t hash = 5381;
    int c;
    while ((c = (int)(unsigned char)*hostname++)) {
        hash = ((hash << 5) + hash) + (uint32_t)c;
    }
    return hash;
}

/* ================================================================
 * dns_set_server
 * ================================================================ */
void dns_set_server(const uint8_t ip[4]) {
    memcpy(dns_server_ip, ip, 4);
    log_printf(LOG_LEVEL_INFO, "dns: server set to %d.%d.%d.%d\n",
               ip[0], ip[1], ip[2], ip[3]);
}

/* FIXED (v4.2.2): Initialize DNS cache spinlock for SMP safety. */
void dns_init(void) {
    spin_init(&dns_cache_lock);
    memset(dns_cache, 0, sizeof(dns_cache));
    log_printf(LOG_LEVEL_DEBUG, "dns: cache initialized\n");
}

/* FIXED (v4.6.0): RPT-§11.5 — expire entries by wall clock, not lookups. */
static void dns_cache_age(void) {
    uint64_t now = get_uptime_ms();
    spin_lock(&dns_cache_lock);
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].valid &&
            now - dns_cache[i].inserted_ms > DNS_CACHE_TTL_MS) {
            dns_cache[i].valid = 0;
        }
    }
    spin_unlock(&dns_cache_lock);
}

/* ================================================================
 * Encode hostname into DNS label format
 * "www.example.com" -> 3www7example3com0
 * Returns encoded length, or -1 on invalid name / buffer overflow.
 * ================================================================ */
static int dns_encode_name(uint8_t *out, const char *hostname, int buf_len) {
    const char *p = hostname;
    uint8_t *start = out;
    int pos = 0;

    if (!hostname || hostname[0] == '\0') return -1;

    while (*p) {
        const char *dot = p;
        while (*dot && *dot != '.') dot++;
        int seg_len = (int)(dot - p);
        /* FIXED (v4.6.0): RPT-§11.5 — a label longer than 63 bytes is
         * invalid DNS; the old code silently TRUNCATED it, so a long label
         * queried a different name than the caller asked for.  Reject. */
        if (seg_len <= 0 || seg_len > 63) return -1;
        if (pos + 1 + seg_len + 1 > buf_len) return -1;
        *out++ = (uint8_t)seg_len;
        memcpy(out, p, (size_t)seg_len);
        out += seg_len;
        pos += 1 + seg_len;
        p = dot;
        if (*p == '.') p++;
    }
    if (pos + 1 > buf_len) return -1;
    if (pos > 255) return -1;                /* DNS name length limit */
    *out++ = 0;  /* Terminating zero-length label */
    return (int)(out - start);
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — DNS name parser (question-name check).
 *
 * Parses a possibly-compressed name at buf[pos] into out (dotted form)
 * and returns the offset just past the name (or -1 on malformed input).
 * Compression pointers may only point backwards, and the jump count is
 * bounded, so a malicious response cannot create an infinite loop.
 * ================================================================ */
static int dns_parse_name(const uint8_t *buf, int len, int pos,
                          char *out, size_t outsz) {
    int out_pos = 0;
    int jumps = 0;
    int first_end = -1;

    if (!buf || pos < 0 || pos >= len || !out || outsz == 0) return -1;
    out[0] = '\0';

    while (pos < len) {
        uint8_t label_len = buf[pos];

        if ((label_len & 0xC0) == 0xC0) {
            if (pos + 1 >= len) return -1;
            int target = ((label_len & 0x3F) << 8) | buf[pos + 1];
            if (first_end < 0) first_end = pos + 2;
            /* Only backwards pointers are legal; bound the jumps. */
            if (target >= pos || ++jumps > 32) return -1;
            pos = target;
            continue;
        }
        if (label_len & 0xC0) return -1;   /* reserved label types */
        if (label_len == 0) {
            if (first_end < 0) first_end = pos + 1;
            if (out_pos > 0) out[out_pos] = '\0';
            else out[0] = '\0';
            return first_end;
        }
        if (pos + 1 + label_len > len) return -1;
        if (out_pos + (int)label_len + 2 > (int)outsz) return -1;
        if (out_pos > 0) out[out_pos++] = '.';
        memcpy(out + out_pos, buf + pos + 1, label_len);
        out_pos += label_len;
        out[out_pos] = '\0';
        pos += 1 + label_len;
    }
    return -1;
}

/* Case-insensitive DNS name equality (hostnames are ASCII, case-folded). */
static int dns_name_equals(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — dns_cache_lookup helper.
 * Looks up a hostname in the DNS cache.  Returns 0 on success
 * with the IP written to ip_out, or -1 on cache miss.
 * ================================================================ */
static int dns_cache_lookup(const char *hostname, uint32_t *ip_out) {
    dns_cache_age();

    uint32_t hash = dns_hash(hostname);
    uint64_t now = get_uptime_ms();
    spin_lock(&dns_cache_lock);
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].valid && dns_cache[i].hash == hash &&
            strcmp(dns_cache[i].hostname, hostname) == 0) {
            dns_cache[i].last_used_ms = now;
            *ip_out = ((uint32_t)dns_cache[i].ip[0] << 24) |
                      ((uint32_t)dns_cache[i].ip[1] << 16) |
                      ((uint32_t)dns_cache[i].ip[2] << 8)  |
                      (uint32_t)dns_cache[i].ip[3];
            spin_unlock(&dns_cache_lock);
            return 0;
        }
    }
    spin_unlock(&dns_cache_lock);
    return -1;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — build + send a DNS query.
 *
 * Creates a UDP socket, binds it to a fresh ephemeral port and sends the
 * query.  The socket slot is returned via sock_slot_out so the reply can
 * be received (the previous version only called udp_send() without
 * binding, so the reply had nowhere to go and was dropped by
 * udp_handle_packet()).
 * Returns the query ID on success (>= 0), -1 on error.
 * ================================================================ */
static int dns_send_query(const char *hostname, uint16_t *src_port_out,
                          int *sock_slot_out) {
    if (src_port_out) *src_port_out = 0;
    if (sock_slot_out) *sock_slot_out = -1;

    int name_max = (int)strlen(hostname) * 2 + 4;
    if (name_max > 512) name_max = 512;
    int pkt_len = (int)sizeof(struct dns_header) + name_max + 4;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dns_header *hdr = (struct dns_header *)pkt;
    uint16_t qid;
    if (chacha20_random_bytes((uint8_t *)&qid, sizeof(qid)) != 0 || qid == 0) {
        qid = (uint16_t)(get_uptime_ms() ^ 0x5A5Au);
        if (qid == 0) qid = 1;
    }
    hdr->id = htons(qid);
    hdr->flags = htons(DNS_QRY_STANDARD);
    hdr->qdcount = htons(1);
    hdr->ancount = 0;
    hdr->nscount = 0;
    hdr->arcount = 0;

    uint8_t *q = pkt + sizeof(struct dns_header);
    int name_len = dns_encode_name(q, hostname, name_max + 4);
    if (name_len < 0) {
        kfree(pkt);
        return -1;
    }
    q[name_len] = 0;
    q[name_len + 1] = (uint8_t)DNS_TYPE_A;
    q[name_len + 2] = 0;
    q[name_len + 3] = (uint8_t)DNS_CLASS_IN;

    int total_len = (int)sizeof(struct dns_header) + name_len + 4;

    /* Bind a UDP socket to the ephemeral port BEFORE sending, so the
     * reply is delivered into our queue.
     *
     * FIXED (v4.11.0): P2-59 — udp_socket_bind() now rejects a port that
     * another live socket already owns, so genuinely pick the next free
     * candidate instead of trusting the counter (concurrent resolvers and
     * the fixed DHCP/echo ports make collisions possible). */
    int sock = udp_socket_create();
    if (sock < 0) {
        kfree(pkt);
        return -1;
    }
    uint16_t src_port = 0;
    for (int attempt = 0; attempt < DNS_EPHEMERAL_TRIES; attempt++) {
        uint16_t candidate = dns_ephemeral_port();
        if (udp_socket_bind(sock, candidate) == 0) {
            src_port = candidate;
            break;
        }
    }
    if (src_port == 0) {
        log_printf(LOG_LEVEL_ERR, "dns: no free ephemeral UDP port\n");
        udp_socket_close(sock);
        kfree(pkt);
        return -1;
    }
    if (src_port_out) *src_port_out = src_port;

    int ret = udp_send(src_port, dns_server_ip, DNS_PORT, pkt,
                       (uint16_t)total_len);
    kfree(pkt);

    if (ret < 0) {
        udp_socket_close(sock);
        return -1;
    }
    if (sock_slot_out) *sock_slot_out = sock;
    return (int)qid;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — validate + parse one DNS response.
 *
 * The old code accepted any datagram that arrived on the port with a
 * matching ID: it never checked the source address, the QR bit, the RCODE
 * or the echoed question name, so an off-path attacker had to guess only
 * the (previously predictable) ID to poison the cache.  All of that is
 * checked here before any answer is parsed.
 *
 * Returns 0 and writes the first A record to ip_out on success, -1 when
 * there is no (valid) response available yet.
 * ================================================================ */
static int dns_check_response(int query_id, uint16_t src_port,
                              const char *hostname, uint32_t *ip_out) {
    uint8_t rx_buf[512];
    uint8_t src_ip[4];
    uint16_t rx_src_port;

    if (!hostname || !ip_out) return -1;

    int rx_len = udp_recvfrom(src_port, rx_buf, (int)sizeof(rx_buf),
                               src_ip, &rx_src_port);
    if (rx_len < (int)sizeof(struct dns_header)) return -1;

    /* Source validation: the answer must come from the configured server
     * on port 53. */
    if (memcmp(src_ip, dns_server_ip, 4) != 0) return -1;
    if (rx_src_port != DNS_PORT) return -1;

    struct dns_header *rx_hdr = (struct dns_header *)rx_buf;
    if (ntohs(rx_hdr->id) != (uint16_t)query_id) return -1;

    uint16_t flags = ntohs(rx_hdr->flags);
    if (!(flags & 0x8000)) return -1;          /* QR must be set (response) */
    if ((flags & 0x000F) != 0) {               /* RCODE must be NOERROR */
        log_printf(LOG_LEVEL_DEBUG, "dns: rcode=%u for %s\n",
                   (unsigned)(flags & 0x000F), hostname);
        return -1;
    }
    if (ntohs(rx_hdr->qdcount) != 1) return -1;

    /* Question section: parse the echoed name and compare it, so an
     * injected answer for a different name cannot populate our cache. */
    int pos = (int)sizeof(struct dns_header);
    char qname[256];
    int after_qname = dns_parse_name(rx_buf, rx_len, pos, qname, sizeof(qname));
    if (after_qname < 0) return -1;
    if (!dns_name_equals(qname, hostname)) {
        log_printf(LOG_LEVEL_DEBUG,
                   "dns: response question mismatch ('%s' != '%s')\n",
                   qname, hostname);
        return -1;
    }
    pos = after_qname + 4;   /* skip QTYPE + QCLASS */
    if (pos > rx_len) return -1;

    uint16_t ancount = ntohs(rx_hdr->ancount);
    if (ancount > 32) ancount = 32;

    /* Parse the answer section for an A record. */
    for (int a = 0; a < (int)ancount && pos + 10 <= rx_len; a++) {
        char aname[256];
        int after_name = dns_parse_name(rx_buf, rx_len, pos, aname, sizeof(aname));
        if (after_name < 0) return -1;
        pos = after_name;
        if (pos + 10 > rx_len) return -1;

        uint16_t rtype  = (uint16_t)(((uint16_t)rx_buf[pos] << 8) | rx_buf[pos + 1]);
        uint16_t rclass = (uint16_t)(((uint16_t)rx_buf[pos + 2] << 8) | rx_buf[pos + 3]);
        uint16_t rdlen  = (uint16_t)(((uint16_t)rx_buf[pos + 8] << 8) | rx_buf[pos + 9]);
        pos += 10;
        if (pos + rdlen > rx_len) return -1;

        if (rtype == DNS_TYPE_A && rclass == DNS_CLASS_IN && rdlen == 4) {
            *ip_out = ((uint32_t)rx_buf[pos] << 24) |
                      ((uint32_t)rx_buf[pos + 1] << 16) |
                      ((uint32_t)rx_buf[pos + 2] << 8) |
                      (uint32_t)rx_buf[pos + 3];
            return 0;
        }
        pos += rdlen;
    }
    return -1;
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — dns_cache_insert helper.
 * Inserts a resolved hostname → IP mapping into the DNS cache
 * with LRU eviction if the cache is full.
 * ================================================================ */
static void dns_cache_insert(const char *hostname, uint32_t ip) {
    uint32_t hash = dns_hash(hostname);
    uint8_t ip_bytes[4];
    uint64_t now = get_uptime_ms();
    ip_bytes[0] = (uint8_t)((ip >> 24) & 0xFF);
    ip_bytes[1] = (uint8_t)((ip >> 16) & 0xFF);
    ip_bytes[2] = (uint8_t)((ip >> 8) & 0xFF);
    ip_bytes[3] = (uint8_t)(ip & 0xFF);

    spin_lock(&dns_cache_lock);
    int target = 0;
    uint64_t oldest_used = UINT64_MAX;
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        if (!dns_cache[i].valid) {
            target = i;
            oldest_used = 0;
            break;
        }
        if (dns_cache[i].last_used_ms < oldest_used) {
            oldest_used = dns_cache[i].last_used_ms;
            target = i;
        }
    }
    dns_cache[target].hash = hash;
    {
        int n = (int)strlen(hostname);
        if (n > 255) n = 255;
        memcpy(dns_cache[target].hostname, hostname, (size_t)n);
        dns_cache[target].hostname[n] = '\0';
    }
    memcpy(dns_cache[target].ip, ip_bytes, 4);
    dns_cache[target].inserted_ms = now;
    dns_cache[target].last_used_ms = now;
    dns_cache[target].valid = 1;
    spin_unlock(&dns_cache_lock);
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — Complete DNS resolution with retry and timeout.
 * FIXED (v4.6.0): RPT-§11.5 — each retry gets a fresh bound socket, the
 * wait loop actually polls the network, and the socket is released on
 * every path.
 * ================================================================ */
int dns_resolve(const char *hostname, uint32_t *ip_out) {
    if (!hostname || !ip_out) return -EINVAL;

    /* Check LRU cache first */
    if (dns_cache_lookup(hostname, ip_out) == 0) {
        return 0;  /* FIXED (v4.3.3): DNS-001 — cache hit */
    }

    for (int retry = 0; retry < DNS_MAX_RETRIES; retry++) {
        uint16_t q_port = 0;
        int sock = -1;
        int query_id = dns_send_query(hostname, &q_port, &sock);
        if (query_id < 0 || sock < 0) {
            continue;
        }

        uint64_t start = get_uptime_ms();
        int resolved = 0;
        while (get_uptime_ms() - start < DNS_TIMEOUT_MS) {
            schedule();   /* FIXED (v4.3.3): DNS-001 — yield instead of busy-loop */
            net_poll();   /* FIXED (v4.6.0): RPT-§11.5 — receive packets */
            if (dns_check_response(query_id, q_port, hostname, ip_out) == 0) {
                resolved = 1;
                break;
            }
        }

        udp_socket_close(sock);
        if (resolved) {
            dns_cache_insert(hostname, *ip_out);
            log_printf(LOG_LEVEL_DEBUG,
                       "dns: resolved %s -> %d.%d.%d.%d\n",
                       hostname,
                       (int)((*ip_out >> 24) & 0xFF),
                       (int)((*ip_out >> 16) & 0xFF),
                       (int)((*ip_out >> 8) & 0xFF),
                       (int)(*ip_out & 0xFF));
            return 0;
        }
    }

    log_printf(LOG_LEVEL_ERR, "dns: timeout resolving %s\n", hostname);
    return -ETIMEDOUT;
}

/* ================================================================
 * dns_query - Send DNS A record query and parse response
 *
 * FIXED (v4.6.0): RPT-§11.5 — rewritten on top of the shared, validated
 * query/response helpers above.  The previous copy sent on an unbound
 * port, ignored the response source and question name, and duplicated the
 * whole option/answer parser.
 * ================================================================ */
int dns_query(const char *hostname, uint8_t ip_out[4]) {
    if (!hostname || !ip_out) return -1;

    /* Cache first (dns_cache_lookup refreshes the LRU anchor). */
    uint32_t cached_ip = 0;
    if (dns_cache_lookup(hostname, &cached_ip) == 0) {
        ip_out[0] = (uint8_t)((cached_ip >> 24) & 0xFF);
        ip_out[1] = (uint8_t)((cached_ip >> 16) & 0xFF);
        ip_out[2] = (uint8_t)((cached_ip >> 8) & 0xFF);
        ip_out[3] = (uint8_t)(cached_ip & 0xFF);
        log_printf(LOG_LEVEL_DEBUG, "dns: cache hit for %s\n", hostname);
        return 0;
    }

    uint16_t q_port = 0;
    int sock = -1;
    int query_id = dns_send_query(hostname, &q_port, &sock);
    if (query_id < 0 || sock < 0) {
        log_printf(LOG_LEVEL_ERR, "dns: failed to send query for %s\n", hostname);
        return -1;
    }

    uint32_t ip = 0;
    uint64_t start = get_uptime_ms();
    int resolved = 0;
    while (get_uptime_ms() - start < DNS_TIMEOUT_MS) {
        schedule();
        net_poll();
        if (dns_check_response(query_id, q_port, hostname, &ip) == 0) {
            resolved = 1;
            break;
        }
    }

    udp_socket_close(sock);

    if (!resolved) {
        log_printf(LOG_LEVEL_ERR, "dns: timeout for %s\n", hostname);
        return -1;
    }

    dns_cache_insert(hostname, ip);
    ip_out[0] = (uint8_t)((ip >> 24) & 0xFF);
    ip_out[1] = (uint8_t)((ip >> 16) & 0xFF);
    ip_out[2] = (uint8_t)((ip >> 8) & 0xFF);
    ip_out[3] = (uint8_t)(ip & 0xFF);
    log_printf(LOG_LEVEL_DEBUG,
               "dns: resolved %s -> %d.%d.%d.%d\n",
               hostname, ip_out[0], ip_out[1], ip_out[2], ip_out[3]);
    return 0;
}
