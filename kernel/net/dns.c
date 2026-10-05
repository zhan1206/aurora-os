/*
 * dns.c - DNS Resolver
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
 * static source port made concurrent resolvers' replies ambiguous. */
static uint16_t dns_ephemeral_port_counter = 49152;
static uint16_t dns_ephemeral_port(void) {
    uint16_t p = (uint16_t)__sync_fetch_and_add(&dns_ephemeral_port_counter, 1);
    if (p < 49152 || p >= 65535) p = 49152;
    return p;
}

/* DNS cache */
#define DNS_CACHE_SIZE 16
#define DNS_CACHE_TTL 300  /* FIXED (v4.2.2): TTL ~300 seconds (approximate via counter) */

/* FIXED (v4.2.2): Added age field for LRU eviction and TTL-based expiration.
 * dns_age_counter increments on each dns_cache_lookup; the oldest entry
 * (lowest age) is evicted when the cache is full.  Entries with age
 * difference > DNS_CACHE_TTL are considered stale and invalidated. */
/* FIXED (v4.2.7): BUG-DNS-CACHE-STRING — Added hostname field to prevent
 * hash collision false positives.  Two different domain names with the
 * same hash (e.g. "abc.com" and "xyz.net") would previously return the
 * wrong IP.  Now both hash AND hostname string are compared. */
struct dns_cache_entry {
    uint32_t hash;
    char     hostname[256];
    uint8_t  ip[4];
    int      valid;
    int      age;
};

static struct dns_cache_entry dns_cache[DNS_CACHE_SIZE];
static int dns_age_counter = 0;    /* FIXED (v4.2.2): LRU age counter */
static spinlock_t dns_cache_lock;  /* FIXED (v4.2.2): protect DNS cache from SMP races */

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
    log_printf(LOG_LEVEL_DEBUG, "dns: cache initialized\n");
}

/* FIXED (v4.2.2): Invalidate DNS cache entries whose age has exceeded
 * DNS_CACHE_TTL.  Called before each cache lookup to ensure stale
 * entries are not returned. */
static void dns_cache_age(void) {
    int i;
    spin_lock(&dns_cache_lock);
    for (i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].valid &&
            (dns_age_counter - dns_cache[i].age) > DNS_CACHE_TTL) {
            dns_cache[i].valid = 0;
        }
    }
    spin_unlock(&dns_cache_lock);
}

/* ================================================================
 * Encode hostname into DNS label format
 * "www.example.com" -> 3www7example3com0
 * Returns encoded length, or -1 on buffer overflow
 * ================================================================ */
static int dns_encode_name(uint8_t *out, const char *hostname, int buf_len) {
    const char *p = hostname;
    uint8_t *start = out;
    int pos = 0;

    while (*p) {
        const char *dot = p;
        while (*dot && *dot != '.') dot++;
        int seg_len = (int)(dot - p);
        if (seg_len > 63) seg_len = 63;  /* Max label length */
        /* FIXED (v4.4.5): P2-06 — DNS: add bounds checking to name encoding
         * Without bounds checking, a label with length > remaining buffer size
         * can overflow the encoded name buffer. */
        if (pos + 1 + seg_len + 1 > buf_len) {
            return -1; /* Buffer overflow */
        }
        *out++ = (uint8_t)seg_len;
        memcpy(out, p, (size_t)seg_len);
        out += seg_len;
        pos += 1 + seg_len;
        p = dot;
        if (*p == '.') p++;
    }

    if (pos + 1 > buf_len) return -1;
    *out++ = 0;  /* Terminating zero-length label */
    return (int)(out - start);
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — dns_cache_lookup helper.
 * Looks up a hostname in the DNS cache.  Returns 0 on success
 * with the IP written to ip_out, or -1 on cache miss.
 * ================================================================ */
static int dns_cache_lookup(const char *hostname, uint32_t *ip_out) {
    dns_cache_age();
    dns_age_counter++;

    uint32_t hash = dns_hash(hostname);
    int i;
    spin_lock(&dns_cache_lock);
    for (i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].valid && dns_cache[i].hash == hash &&
            strcmp(dns_cache[i].hostname, hostname) == 0) {
            /* FIXED (v4.3.3): DNS-001 — cache hit */
            *ip_out = ((uint32_t)dns_cache[i].ip[0] << 24) |
                      ((uint32_t)dns_cache[i].ip[1] << 16) |
                      ((uint32_t)dns_cache[i].ip[2] << 8)  |
                      (uint32_t)dns_cache[i].ip[3];
            dns_cache[i].age = dns_age_counter;
            spin_unlock(&dns_cache_lock);
            return 0;
        }
    }
    spin_unlock(&dns_cache_lock);
    return -1;
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — dns_send_query helper.
 * Builds and sends a DNS query for the given hostname.
 * Returns the query ID on success, or -1 on error.
 * ================================================================ */
static int dns_send_query(const char *hostname, uint16_t *src_port_out) {
    int name_max = (int)strlen(hostname) * 2 + 4;
    int pkt_len = (int)sizeof(struct dns_header) + name_max + 4;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dns_header *hdr = (struct dns_header *)pkt;
    {
        uint16_t qid;
        chacha20_random_bytes((uint8_t *)&qid, sizeof(qid));
        if (qid == 0) qid = 1;
        hdr->id = htons(qid);
    }
    hdr->flags = htons(DNS_QRY_STANDARD);
    hdr->qdcount = htons(1);
    hdr->ancount = 0;
    hdr->nscount = 0;
    hdr->arcount = 0;

    uint8_t *q = pkt + sizeof(struct dns_header);
    int name_len = dns_encode_name(q, hostname, name_max + 4);
    if (name_len < 0) { kfree(pkt); return -1; }
    q[name_len] = 0;
    q[name_len + 1] = (uint8_t)DNS_TYPE_A;
    q[name_len + 2] = 0;
    q[name_len + 3] = (uint8_t)DNS_CLASS_IN;

    int total_len = (int)sizeof(struct dns_header) + name_len + 4;
    /* FIXED (v4.5.0): P0-24 — ephemeral source port (per query) */
    uint16_t src_port = dns_ephemeral_port();
    if (src_port_out) *src_port_out = src_port;
    int ret = udp_send(src_port, dns_server_ip, DNS_PORT, pkt, (uint16_t)total_len);
    uint16_t sent_id = ntohs(hdr->id);
    kfree(pkt);

    if (ret < 0) {
        return -1;
    }
    return (int)sent_id;
}

/* ================================================================
 * FIXED (v4.3.3): DNS-001 — dns_check_response helper.
 * Checks for a DNS response matching the given query ID.
 * Parses the answer section for an A record and writes the
 * resolved IP to ip_out.  Returns 0 on success, -1 if no
 * matching response is available yet.
 * ================================================================ */
static int dns_check_response(int query_id, uint16_t src_port, uint32_t *ip_out) {
    uint8_t rx_buf[512];
    uint8_t src_ip[4];
    uint16_t rx_src_port;

    int rx_len = udp_recvfrom(src_port, rx_buf, (int)sizeof(rx_buf),
                               src_ip, &rx_src_port);
    if (rx_len < (int)sizeof(struct dns_header)) return -1;

    struct dns_header *rx_hdr = (struct dns_header *)rx_buf;
    if (ntohs(rx_hdr->id) != (uint16_t)query_id) return -1;
    if (ntohs(rx_hdr->qdcount) != 1) return -1;

    uint16_t ancount = ntohs(rx_hdr->ancount);
    if (ancount > 32) ancount = 32;
    if (ancount == 0) return -1;

    /* Skip question section */
    int pos = (int)sizeof(struct dns_header);
    int compress_steps = 0;
    while (pos < rx_len && rx_buf[pos] != 0 && compress_steps < 128) {
        if ((rx_buf[pos] & 0xC0) == 0xC0) {
            if (pos + 1 >= rx_len) break;
            uint16_t ptr_offset = (uint16_t)(((rx_buf[pos] & 0x3F) << 8) | rx_buf[pos + 1]);
            if (ptr_offset >= (uint16_t)rx_len) break;
            compress_steps++;
            pos += 2;
            break;
        }
        uint8_t label_len = rx_buf[pos];
        if (pos + 1 + label_len > rx_len) break;
        pos += 1 + label_len;
    }
    pos += 1;
    pos += 4;

    /* Parse answer section for A record */
    int a;
    for (a = 0; a < (int)ancount && pos + 10 <= rx_len; a++) {
        if ((rx_buf[pos] & 0xC0) == 0xC0) {
            pos += 2;
        } else {
            while (pos < rx_len && rx_buf[pos] != 0) {
                if (pos + 1 + rx_buf[pos] > rx_len) break;
                pos += 1 + rx_buf[pos];
            }
            if (pos >= rx_len) break;
            pos += 1;
        }

        if (pos + 10 > rx_len) break;

        uint16_t rtype = ntohs(*(uint16_t *)(rx_buf + pos));
        uint16_t rclass = ntohs(*(uint16_t *)(rx_buf + pos + 2));
        uint16_t rdlen = ntohs(*(uint16_t *)(rx_buf + pos + 8));

        pos += 10;

        if (rtype == DNS_TYPE_A && rclass == DNS_CLASS_IN && rdlen == 4) {
            if (pos + 4 <= rx_len) {
                *ip_out = ((uint32_t)rx_buf[pos] << 24) |
                          ((uint32_t)rx_buf[pos + 1] << 16) |
                          ((uint32_t)rx_buf[pos + 2] << 8) |
                          (uint32_t)rx_buf[pos + 3];
                return 0;
            }
        }
        if ((uint32_t)pos + (uint32_t)rdlen > (uint32_t)rx_len) break;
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
    ip_bytes[0] = (uint8_t)((ip >> 24) & 0xFF);
    ip_bytes[1] = (uint8_t)((ip >> 16) & 0xFF);
    ip_bytes[2] = (uint8_t)((ip >> 8) & 0xFF);
    ip_bytes[3] = (uint8_t)(ip & 0xFF);

    spin_lock(&dns_cache_lock);
    int i;
    int target = 0;
    int oldest_age = dns_cache[0].age;
    for (i = 0; i < DNS_CACHE_SIZE; i++) {
        if (!dns_cache[i].valid) {
            target = i;
            break;
        }
        if (dns_cache[i].age < oldest_age) {
            oldest_age = dns_cache[i].age;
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
    dns_cache[target].age = dns_age_counter;
    dns_cache[target].valid = 1;
    spin_unlock(&dns_cache_lock);
}

/* FIXED (v4.3.3): DNS-001 — Complete DNS resolution with retry and timeout.
 * Previously DNS query busy-looped without yield, blocking the kernel.
 * Now uses schedule() to yield and has proper retry/timeout logic. */
int dns_resolve(const char *hostname, uint32_t *ip_out) {
    if (!hostname || !ip_out) return -EINVAL;

    /* Check LRU cache first */
    if (dns_cache_lookup(hostname, ip_out) == 0) {
        return 0;  /* FIXED (v4.3.3): DNS-001 — cache hit */
    }

    for (int retry = 0; retry < DNS_MAX_RETRIES; retry++) {
        /* Send DNS query */
        uint16_t q_port = 0;   /* FIXED (v4.5.0): P0-24 — per-query port */
        int query_id = dns_send_query(hostname, &q_port);
        if (query_id < 0) {
            continue;
        }
        /* Wait for response with timeout */
        uint64_t start = get_uptime_ms();
        while (get_uptime_ms() - start < DNS_TIMEOUT_MS) {
            schedule();  /* FIXED (v4.3.3): DNS-001 — yield instead of busy-loop */
            if (dns_check_response(query_id, q_port, ip_out) == 0) {
                /* Cache the result */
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
    }

    log_printf(LOG_LEVEL_ERR, "dns: timeout resolving %s\n", hostname);
    return -ETIMEDOUT;
}

/* ================================================================
 * dns_query - Send DNS A record query and parse response
 * ================================================================ */
int dns_query(const char *hostname, uint8_t ip_out[4]) {
    if (!hostname || !ip_out) return -1;

    /* FIXED (v4.2.2): Age out stale entries and increment age counter
     * before cache lookup. */
    dns_cache_age();
    dns_age_counter++;

    /* Check cache */
    uint32_t hash = dns_hash(hostname);
    int i;
    spin_lock(&dns_cache_lock);
    for (i = 0; i < DNS_CACHE_SIZE; i++) {
        /* FIXED (v4.2.7): BUG-DNS-CACHE-STRING — Compare both hash
         * AND hostname string to prevent hash collision false positives. */
        if (dns_cache[i].valid && dns_cache[i].hash == hash &&
            strcmp(dns_cache[i].hostname, hostname) == 0) {
            memcpy(ip_out, dns_cache[i].ip, 4);
            /* FIXED (v4.2.2): Update LRU age on cache hit */
            dns_cache[i].age = dns_age_counter;
            spin_unlock(&dns_cache_lock);
            log_printf(LOG_LEVEL_DEBUG, "dns: cache hit for %s\n", hostname);
            return 0;
        }
    }
    spin_unlock(&dns_cache_lock);

    /* Build DNS query packet */
    int name_max = (int)strlen(hostname) * 2 + 4;  /* Worst case */
    int pkt_len = (int)sizeof(struct dns_header) + name_max + 4;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    /* DNS header */
    struct dns_header *hdr = (struct dns_header *)pkt;
    /*
     * FIXED (v4.2.5): BUG-DNS-ID — DNS query IDs are now generated using
     * the ChaCha20 CSPRNG instead of a predictable incrementing counter.
     * Each query gets a fresh 16-bit random ID, preventing DNS cache
     * poisoning and query correlation attacks.
     */
    {
        uint16_t qid;
        chacha20_random_bytes((uint8_t *)&qid, sizeof(qid));
        if (qid == 0) qid = 1;
        hdr->id = htons(qid);
    }
    hdr->flags = htons(DNS_QRY_STANDARD);
    hdr->qdcount = htons(1);
    hdr->ancount = 0;
    hdr->nscount = 0;
    hdr->arcount = 0;

    /* Question section: encode name */
    uint8_t *q = pkt + sizeof(struct dns_header);
    int name_len = dns_encode_name(q, hostname, name_max + 4);
    if (name_len < 0) { kfree(pkt); return -1; }

    /* QTYPE = A (1), QCLASS = IN (1) */
    q[name_len] = 0;
    q[name_len + 1] = (uint8_t)DNS_TYPE_A;
    q[name_len + 2] = 0;
    q[name_len + 3] = (uint8_t)DNS_CLASS_IN;

    int total_len = (int)sizeof(struct dns_header) + name_len + 4;
    int ret;

    /* Send DNS query via UDP */
    /* FIXED (v4.1.8): Use a real ephemeral source port instead of 0.
     * Port 0 is invalid; the UDP layer would reject it or cause
     * the DNS server to not respond.  (BUG C-8)
     * FIXED (v4.5.0): P0-24 — per-query port (was a fixed static port). */
    uint16_t q_src_port = dns_ephemeral_port();
    /* FIXED (v4.5.2): P2-DNS-SOCKET — bind a UDP socket to the ephemeral
     * port so the reply can be delivered.  udp_send() does not register a
     * socket, so udp_handle_packet() had nothing to enqueue the reply into
     * and every lookup timed out even though the answer came back. */
    int dns_sock = udp_socket_create();
    if (dns_sock >= 0) udp_socket_bind(dns_sock, q_src_port);
    ret = udp_send(q_src_port, dns_server_ip, DNS_PORT, pkt, (uint16_t)total_len);
    /* Save the query ID for matching the response (before kfree) */
    uint16_t sent_id = ntohs(hdr->id);
    kfree(pkt);

    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "dns: failed to send query for %s\n",
                   hostname);
        if (dns_sock >= 0) udp_socket_close(dns_sock);
        return -1;
    }

    /* Wait for response */
    uint8_t rx_buf[512];
    uint8_t src_ip[4];
    uint16_t src_port;
    int retry;

    for (retry = 0; retry < 30; retry++) {
        /* FIXED (v4.2.8): BUG-DNS-BUSY — Yield CPU to other tasks
         * and poll for network packets instead of busy-looping.
         * Without this, the DNS query blocks the entire kernel. */
        schedule();
        net_poll();

        int rx_len = udp_recvfrom(q_src_port, rx_buf, (int)sizeof(rx_buf),
                                   src_ip, &src_port);
        if (rx_len < (int)sizeof(struct dns_header)) continue;

        struct dns_header *rx_hdr = (struct dns_header *)rx_buf;
        /*
         * FIXED (v4.2.5): BUG-DNS-ID — Match against the CSPRNG-generated
         * sent query ID. (L-13)
         */
        if (ntohs(rx_hdr->id) != sent_id) continue;
        if (ntohs(rx_hdr->qdcount) != 1) continue;

        uint16_t ancount = ntohs(rx_hdr->ancount);
        if (ancount > 32) ancount = 32;
        if (ancount == 0) {
            log_printf(LOG_LEVEL_ERR, "dns: no answer for %s\n", hostname);
            if (dns_sock >= 0) udp_socket_close(dns_sock);
            return -1;
        }

        /* Skip question section */
        int pos = (int)sizeof(struct dns_header);
        /*
         * FIXED (v4.1.8): Add compression pointer loop counter and
         * offset validation.  Malicious DNS responses can use self-
         * referencing compression pointers to cause infinite loops.
         * (M-19: DNS compression pointer infinite loop, M-20: bounds)
         */
        int compress_steps = 0;
        while (pos < rx_len && rx_buf[pos] != 0 && compress_steps < 128) {
            if ((rx_buf[pos] & 0xC0) == 0xC0) {
                /* Validate compression pointer offset */
                if (pos + 1 >= rx_len) break;
                uint16_t ptr_offset = (uint16_t)(((rx_buf[pos] & 0x3F) << 8) | rx_buf[pos + 1]);
                if (ptr_offset >= (uint16_t)rx_len) break;
                compress_steps++;
                pos += 2;  /* Compressed name pointer */
                break;
            }
            /* FIXED (v4.2.1): Validate label length to prevent pos from
             * jumping past rx_len and causing out-of-bounds read. (BUG-NET-M9) */
            uint8_t label_len = rx_buf[pos];
            if (pos + 1 + label_len > rx_len) break;
            pos += 1 + label_len;
        }
        pos += 1;  /* Skip terminating zero */
        pos += 4;  /* Skip QTYPE + QCLASS */

        /*
         * Parse answer section for A record.
         *
         * FIXED (v4.1.2): Added bounds check after pos += rdlen to prevent
         * out-of-bounds read on the next iteration.  An attacker-controlled
         * rdlen value could cause pos to exceed rx_len, leading to a buffer
         * over-read (NH10).
         */
        int a;
        for (a = 0; a < (int)ancount && pos + 10 <= rx_len; a++) {
            /* Skip name (might be compressed) */
            if ((rx_buf[pos] & 0xC0) == 0xC0) {
                pos += 2;
            } else {
                while (pos < rx_len && rx_buf[pos] != 0) {
                    if (pos + 1 + rx_buf[pos] > rx_len) break;
                    pos += 1 + rx_buf[pos];
                }
                if (pos >= rx_len) break;
                pos += 1;
            }

            if (pos + 10 > rx_len) break;

            uint16_t rtype = ntohs(*(uint16_t *)(rx_buf + pos));
            uint16_t rclass = ntohs(*(uint16_t *)(rx_buf + pos + 2));
            uint16_t rdlen = ntohs(*(uint16_t *)(rx_buf + pos + 8));

            pos += 10;

            if (rtype == DNS_TYPE_A && rclass == DNS_CLASS_IN && rdlen == 4) {
                if (pos + 4 <= rx_len) {
                    memcpy(ip_out, rx_buf + pos, 4);

                    /* FIXED (v4.2.2): Add to cache with LRU eviction.
                     * If the cache is full, evict the least recently used
                     * entry (lowest age).  Otherwise use the first invalid slot. */
                    spin_lock(&dns_cache_lock);
                    int target = 0;
                    int oldest_age = dns_cache[0].age;
                    for (i = 0; i < DNS_CACHE_SIZE; i++) {
                        if (!dns_cache[i].valid) {
                            target = i;
                            break;
                        }
                        if (dns_cache[i].age < oldest_age) {
                            oldest_age = dns_cache[i].age;
                            target = i;
                        }
                    }
                    /* If no empty slot, target is the LRU entry */
                    dns_cache[target].hash = hash;
                    /* FIXED (v4.2.7): BUG-DNS-CACHE-STRING — Store the
                     * domain name alongside the hash for collision-free lookup. */
                    {
                        int n = (int)strlen(hostname);
                        if (n > 255) n = 255;
                        memcpy(dns_cache[target].hostname, hostname, (size_t)n);
                        dns_cache[target].hostname[n] = '\0';
                    }
                    memcpy(dns_cache[target].ip, ip_out, 4);
                    dns_cache[target].age = dns_age_counter;
                    dns_cache[target].valid = 1;
                    spin_unlock(&dns_cache_lock);

                    log_printf(LOG_LEVEL_DEBUG,
                               "dns: resolved %s -> %d.%d.%d.%d\n",
                               hostname,
                               ip_out[0], ip_out[1], ip_out[2], ip_out[3]);
                    if (dns_sock >= 0) udp_socket_close(dns_sock);
                    return 0;
                }
            }
            /* Advance past the RDATA, but validate against rx_len */
            if ((uint32_t)pos + (uint32_t)rdlen > (uint32_t)rx_len) break;
            pos += rdlen;
        }
    }

    log_printf(LOG_LEVEL_ERR, "dns: timeout for %s\n", hostname);
    if (dns_sock >= 0) udp_socket_close(dns_sock);
    return -1;
}