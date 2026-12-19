/*
 * ipv6.c - IPv6 Protocol Implementation (Simplified)
 *
 * Implements basic IPv6 packet sending/receiving framework,
 * IPv6 address handling, and Neighbor Discovery Protocol (NDP)
 * support (RFC 4861) for address resolution.
 */
#include "net.h"
#include "log.h"
#include "string.h"
#include "../netdev.h"
#include "../mem.h"
#include "../smp.h"
#include "../perf.h"       /* 1.0 S3: uptime ticks for ping RTT/timeout */
#include "../sched.h"      /* 1.0 S3: yield() while waiting for an echo reply */
#include "../include/selftest.h"  /* 1.0 S3: selftest_check() hook */
#include <stdint.h>

/* ================================================================
 * Byte Order Conversion (local, since net.c defines these static)
 * ================================================================ */
static inline uint16_t ntohs(uint16_t n) {
    return ((n & 0xFF) << 8) | ((n & 0xFF00) >> 8);
}

static inline uint16_t htons(uint16_t n) {
    return ntohs(n);
}

/* ================================================================
 * Ethernet Type for IPv6
 * ================================================================ */
#define ETH_IPV6  0x86DD

/* ================================================================
 * ICMPv6 Types
 * ================================================================ */
#define ICMPV6_ECHO_REQUEST      128
#define ICMPV6_ECHO_REPLY        129
#define ICMPV6_ND_ROUTER_SOL     133
#define ICMPV6_ND_ROUTER_ADV     134
#define ICMPV6_ND_NEIGHBOR_SOL   135
#define ICMPV6_ND_NEIGHBOR_ADV   136
#define ICMPV6_ND_REDIRECT       137

/* ================================================================
 * ICMPv6 Option Types (NDP)
 * ================================================================ */
#define NDP_OPT_SOURCE_LLADDR    1
#define NDP_OPT_TARGET_LLADDR    2

/* FIXED (v4.2.2): IPv6 Extension Header numbers */
#define IPV6_EXT_HOP_BY_HOP    0
#define IPV6_EXT_ROUTING      43
#define IPV6_EXT_FRAGMENT     44
#define IPV6_EXT_DEST_OPTS    60

/* FIXED (v4.2.2): Safety limit for extension header chain walking */
#define IPV6_MAX_EXT_HEADERS   8

/* ================================================================
 * NDP Neighbor Solicitation
 * ================================================================ */
struct ndp_neighbor_sol {
    uint32_t reserved;
    uint8_t  target_addr[16];
    /* Options follow */
} __attribute__((packed));

/* NDP Neighbor Advertisement */
struct ndp_neighbor_adv {
    uint8_t  flags;          /* R(outer), S(olicited), O(verride) */
    uint8_t  reserved[3];
    uint8_t  target_addr[16];
    /* Options follow */
} __attribute__((packed));

#define NDP_FLAG_ROUTER    0x80
#define NDP_FLAG_SOLICITED  0x40
#define NDP_FLAG_OVERRIDE   0x20

/* FIXED (v4.2.2): IPv6 Extension Header */
struct ipv6_ext_hdr {
    uint8_t next_header;
    uint8_t hdr_ext_len;   /* length in 8-byte units, not including first 8 bytes */
} __attribute__((packed));

/* ================================================================
 * IPv6 Neighbor Cache
 * ================================================================ */
#define IPV6_NEIGHBOR_CACHE_SIZE  16

struct ipv6_neighbor_entry {
    uint8_t  ip[16];
    uint8_t  mac[6];
    int      age;
    int      valid;
    int      state;   /* 0=incomplete, 1=reachable, 2=stale */
};

static struct ipv6_neighbor_entry ipv6_neighbor_cache[IPV6_NEIGHBOR_CACHE_SIZE];
/* FIXED (v4.5.0): P0-22 — renamed: a static VARIABLE ipv6_neighbor_age
 * collided with the function void ipv6_neighbor_age(void) declared in
 * net.h ("redeclared as different kind of symbol"). */
static int ipv6_neighbor_age_tick = 0;
static spinlock_t ipv6_neighbor_lock;

/* ================================================================
 * IPv6 Interface Configuration
 * ================================================================ */
#define MAX_IPV6_IF 4

struct ipv6_iface {
    int         in_use;
    ipv6_addr_t link_local;
    ipv6_addr_t global;
    uint8_t     mac[6];
    struct net_device *netdev;
};

static struct ipv6_iface ipv6_ifaces[MAX_IPV6_IF];
static int ipv6_iface_count = 0;
static spinlock_t ipv6_iface_lock;

/* ================================================================
 * IPv6 Address Helpers
 * ================================================================ */

/*
 * FIXED (v4.11.0): P1-34 — parse the textual IPv6 address form correctly.
 *
 * The old loop skipped the ':' that terminates a group and then expected a
 * fresh group at the next character.  That worked for the fully expanded
 * form ("0:0:0:0:0:0:0:1") and for a LEADING "::" ("::1"), but for the most
 * common compressed form the second ':' of "::" was left as the first
 * character of the next group, so the digit collector saw zero digits and
 * rejected the address: "2001:db8::1" and "fe80::1" both returned -1
 * (verified at runtime by ping6 in the audit).  "::1" only worked because
 * the whole "::" is consumed at the very start of the string.
 *
 * The parser is now explicit instead of relying on happenstance:
 *   - the leading "::" case is consumed once, before the group loop;
 *   - after a group, ':' followed by ':' is the single legal "::" and any
 *     second "::" in the same address is rejected;
 *   - a single ':' must be followed by another group ("1:" and "1::2:"
 *     are invalid), and "::" compresses at least one group ("1:2:3:4:5:6:7:8::"
 *     is rejected because it would compress zero groups);
 *   - every group has 1..4 hex digits and the total number of explicit
 *     groups is at most 8.
 * The group is assembled in a temporary array, then expanded into the
 * output, which also makes the "::" position bookkeeping obvious.
 */
int ipv6_addr_from_str(const char *str, ipv6_addr_t *addr) {
    if (!str || !addr) return -1;

    uint16_t groups[8];
    int ngroups = 0;
    int compress_at = -1;   /* group index where "::" appears, -1 = none */
    const char *p = str;

    memset(addr, 0, sizeof(*addr));

    /* A leading "::" is the only way the address may start with ':'. */
    if (p[0] == ':') {
        if (p[1] != ':') return -1;
        compress_at = 0;
        p += 2;
        if (*p == '\0') return 0;   /* "::" = all zeroes */
    }

    for (;;) {
        if (ngroups >= 8) return -1;

        uint32_t val = 0;
        int digits = 0;
        while (*p && *p != ':') {
            char c = *p;
            uint32_t nib;
            if (c >= '0' && c <= '9')      nib = (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') nib = (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') nib = (uint32_t)(c - 'A' + 10);
            else return -1;
            if (digits >= 4) return -1;   /* more than 16 bits in a group */
            val = (val << 4) | nib;
            digits++;
            p++;
        }
        if (digits == 0) return -1;
        groups[ngroups++] = (uint16_t)val;

        if (*p == '\0') break;

        /* *p == ':' here. */
        p++;
        if (*p == ':') {
            /* "::" — exactly one per address, and it must compress at
             * least one group. */
            if (compress_at >= 0) return -1;
            compress_at = ngroups;
            p++;
            if (*p == '\0') break;
        } else if (*p == '\0') {
            return -1;   /* trailing single ':' */
        }
    }

    int i;
    if (compress_at < 0) {
        if (ngroups != 8) return -1;   /* must be fully expanded */
        for (i = 0; i < 8; i++) {
            addr->addr[i * 2]     = (uint8_t)(groups[i] >> 8);
            addr->addr[i * 2 + 1] = (uint8_t)(groups[i] & 0xFF);
        }
        return 0;
    }

    int zeros = 8 - ngroups;
    if (zeros < 1) return -1;   /* "::" with all 8 groups explicit */
    for (i = 0; i < compress_at; i++) {
        addr->addr[i * 2]     = (uint8_t)(groups[i] >> 8);
        addr->addr[i * 2 + 1] = (uint8_t)(groups[i] & 0xFF);
    }
    for (i = compress_at; i < ngroups; i++) {
        int out = i + zeros;
        addr->addr[out * 2]     = (uint8_t)(groups[i] >> 8);
        addr->addr[out * 2 + 1] = (uint8_t)(groups[i] & 0xFF);
    }
    return 0;
}

void ipv6_addr_to_str(const ipv6_addr_t *addr, char *buf, size_t bufsz) {
    if (!addr || !buf || bufsz < 40) return;

    /* Simple hex format: xxxx:xxxx:xxxx:xxxx:xxxx:xxxx:xxxx:xxxx */
    int pos = 0;
    int i;
    for (i = 0; i < 16; i += 2) {
        uint16_t group = ((uint16_t)addr->addr[i] << 8) | addr->addr[i + 1];

        if (pos + 5 < (int)bufsz) {
            if (i > 0) {
                buf[pos++] = ':';
            }
            /* Convert hex */
            const char hex[] = "0123456789abcdef";
            if (group >= 0x1000) {
                buf[pos++] = hex[(group >> 12) & 0xF];
                buf[pos++] = hex[(group >> 8) & 0xF];
                buf[pos++] = hex[(group >> 4) & 0xF];
                buf[pos++] = hex[group & 0xF];
            } else if (group >= 0x100) {
                buf[pos++] = hex[(group >> 8) & 0xF];
                buf[pos++] = hex[(group >> 4) & 0xF];
                buf[pos++] = hex[group & 0xF];
            } else if (group >= 0x10) {
                buf[pos++] = hex[(group >> 4) & 0xF];
                buf[pos++] = hex[group & 0xF];
            } else {
                buf[pos++] = hex[group & 0xF];
            }
        }
    }
    buf[pos] = '\0';
}

/* ================================================================
 * Generate link-local IPv6 address from MAC (EUI-64)
 * ================================================================ */
static void ipv6_gen_link_local(const uint8_t mac[6], ipv6_addr_t *addr) {
    memset(addr, 0, sizeof(*addr));
    addr->addr[0] = 0xFE;
    addr->addr[1] = 0x80;

    /* EUI-64 from MAC: insert 0xFFFE in middle, flip bit 7 of byte 0 */
    addr->addr[8]  = mac[0] ^ 0x02;  /* Flip universal/local bit */
    addr->addr[9]  = mac[1];
    addr->addr[10] = mac[2];
    addr->addr[11] = 0xFF;
    addr->addr[12] = 0xFE;
    addr->addr[13] = mac[3];
    addr->addr[14] = mac[4];
    addr->addr[15] = mac[5];
}

/* ================================================================
 * IPv6 Neighbor Cache
 * ================================================================ */

static struct ipv6_neighbor_entry *ipv6_neighbor_find(const ipv6_addr_t *ip) {
    int i;
    for (i = 0; i < IPV6_NEIGHBOR_CACHE_SIZE; i++) {
        if (ipv6_neighbor_cache[i].valid &&
            memcmp(ipv6_neighbor_cache[i].ip, ip->addr, 16) == 0) {
            ipv6_neighbor_cache[i].age = ++ipv6_neighbor_age_tick;
            return &ipv6_neighbor_cache[i];
        }
    }
    return NULL;
}

static struct ipv6_neighbor_entry *ipv6_neighbor_add(const ipv6_addr_t *ip,
                                                      const uint8_t mac[6]) {
    int target = 0;
    int oldest_age = ipv6_neighbor_cache[0].age;
    int i;

    for (i = 0; i < IPV6_NEIGHBOR_CACHE_SIZE; i++) {
        if (!ipv6_neighbor_cache[i].valid) {
            target = i;
            break;
        }
        if (ipv6_neighbor_cache[i].age < oldest_age) {
            oldest_age = ipv6_neighbor_cache[i].age;
            target = i;
        }
    }

    memcpy(ipv6_neighbor_cache[target].ip, ip->addr, 16);
    memcpy(ipv6_neighbor_cache[target].mac, mac, 6);
    ipv6_neighbor_cache[target].age = ++ipv6_neighbor_age_tick;
    ipv6_neighbor_cache[target].valid = 1;
    ipv6_neighbor_cache[target].state = 1;  /* reachable */
    return &ipv6_neighbor_cache[target];
}

int ndp_lookup(const ipv6_addr_t *ip, uint8_t mac_out[6]) {
    spin_lock(&ipv6_neighbor_lock);
    struct ipv6_neighbor_entry *entry = ipv6_neighbor_find(ip);
    if (entry) {
        memcpy(mac_out, entry->mac, 6);
        spin_unlock(&ipv6_neighbor_lock);
        return 0;
    }
    spin_unlock(&ipv6_neighbor_lock);

    /* Trigger neighbor solicitation */
    ndp_send_solicitation(ip);
    return -1;
}

/* ================================================================
 * FIXED (v4.2.9): BUG-IPV6-NEIGH — IPv6 Neighbor Cache Aging
 *
 * Stale neighbor cache entries were never removed, causing the cache
 * to fill up with outdated entries and preventing new entries from
 * being added.  This function is called from the timer interrupt
 * (via net_poll) to age out entries older than 300 poll cycles.
 * ================================================================ */
void ipv6_neighbor_age(void) {
    spin_lock(&ipv6_neighbor_lock);
    int i;
    for (i = 0; i < IPV6_NEIGHBOR_CACHE_SIZE; i++) {
        if (ipv6_neighbor_cache[i].valid &&
            (ipv6_neighbor_age_tick - ipv6_neighbor_cache[i].age) > 300) {
            ipv6_neighbor_cache[i].valid = 0;
        }
    }
    spin_unlock(&ipv6_neighbor_lock);
}

/* ================================================================
 * NDP: Neighbor Solicitation
 * ================================================================ */
int ndp_send_solicitation(const ipv6_addr_t *target) {
    if (!target) return -1;

    /* Find an active IPv6 interface */
    struct ipv6_iface *iface = NULL;
    int i;
    for (i = 0; i < ipv6_iface_count; i++) {
        if (ipv6_ifaces[i].in_use && ipv6_ifaces[i].netdev) {
            iface = &ipv6_ifaces[i];
            break;
        }
    }
    if (!iface) return -1;

    /* Build Neighbor Solicitation packet */
    int ns_len = (int)sizeof(struct ndp_neighbor_sol);
    /* Option: Source Link-Layer Address */
    int opt_len = 2 + 6;  /* type(1) + length(1) + addr(6) */
    int total = ns_len + opt_len;

    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;
    memset(packet, 0, (size_t)total);

    struct ndp_neighbor_sol *ns = (struct ndp_neighbor_sol *)packet;
    ns->reserved = 0;
    memcpy(ns->target_addr, target->addr, 16);

    /* Source Link-Layer Address option */
    uint8_t *opt = packet + ns_len;
    opt[0] = NDP_OPT_SOURCE_LLADDR;
    opt[1] = 1;  /* Length in units of 8 bytes */
    memcpy(opt + 2, iface->mac, 6);

    /* Multicast solicited-node address: ff02::1:ffxx:xxxx */
    ipv6_addr_t dst;
    memset(&dst, 0, sizeof(dst));
    dst.addr[0] = 0xFF;
    dst.addr[1] = 0x02;
    dst.addr[11] = 0x01;
    dst.addr[12] = 0xFF;
    dst.addr[13] = target->addr[13];
    dst.addr[14] = target->addr[14];
    dst.addr[15] = target->addr[15];

    /* Send via IPv6 with ICMPv6 next header */
    ipv6_send(&dst, IPV6_PROTO_ICMPV6, packet, (uint16_t)total);

    kfree(packet);
    return 0;
}

/* ================================================================
 * IPv6 Packet Sending
 * ================================================================ */
/* FIXED (v4.6.0): RPT-§11.5 — forward declaration: ipv6_send() (below)
 * uses this helper before its definition further down the file. */
static int ipv6_is_multicast(const uint8_t addr[16]);

int ipv6_send(const ipv6_addr_t *dst, uint8_t next_header,
              const void *data, uint16_t len) {
    if (!dst || !data) return -1;

    /*
     * 1.0 S3: ::1 loopback.  No interface and no Neighbour Discovery are
     * involved: the packet is built with ::1 as source and destination and
     * fed back into the real receive entry (ipv6_input), so a locally sent
     * packet traverses exactly the same path as one received from a wire.
     * This is what makes ping6 ::1 work on a NIC-less boot.
     */
    if (IPV6_IS_LOOPBACK(dst)) {
        if (len > 65535 - (int)sizeof(struct ipv6_hdr)) return -1;
        int total = (int)sizeof(struct ipv6_hdr) + (int)len;
        uint8_t *pkt = (uint8_t *)kmalloc((size_t)total);
        if (!pkt) return -1;

        struct ipv6_hdr *ip6 = (struct ipv6_hdr *)pkt;
        ip6->version_traffic_flow[0] = 0x60;
        ip6->version_traffic_flow[1] = 0x00;
        ip6->version_traffic_flow[2] = 0x00;
        ip6->version_traffic_flow[3] = 0x00;
        ip6->payload_len = htons(len);
        ip6->next_header = next_header;
        ip6->hop_limit = 64;
        memcpy(ip6->src_addr, dst->addr, 16);
        memcpy(ip6->dst_addr, dst->addr, 16);
        memcpy(pkt + sizeof(struct ipv6_hdr), data, (size_t)len);

        int ret = ipv6_input(pkt, total);
        kfree(pkt);
        return ret;
    }

    /* Find an active IPv6 interface */
    struct ipv6_iface *iface = NULL;
    int i;
    for (i = 0; i < ipv6_iface_count; i++) {
        if (ipv6_ifaces[i].in_use && ipv6_ifaces[i].netdev) {
            iface = &ipv6_ifaces[i];
            break;
        }
    }
    if (!iface || !iface->netdev) return -1;

    /*
     * FIXED (v4.6.0): RPT-§11.5 — enforce the link MTU instead of handing
     * an oversized frame to the driver, which silently dropped anything
     * above 1454 bytes of payload (the caller saw "sent").
     */
    if (len > 65535 - (int)sizeof(struct ipv6_hdr)) return -1;
    int total = (int)(sizeof(struct ipv6_hdr) + len);
    if (iface->netdev->mtu > 0 && total > iface->netdev->mtu) {
        return -1;
    }

    /*
     * Resolve the destination MAC.
     *
     * FIXED (1.0): IPv6-NDP-RECURSION — multicast destinations MUST be
     * resolved before NDP is consulted.  The old order called ndp_lookup()
     * unconditionally; on a cache miss that function emits a Neighbor
     * Solicitation addressed to the solicited-node multicast group, which
     * re-enters ipv6_send(), misses the cache again, emits another
     * solicitation...  The neighbour cache never stores multicast entries
     * (NS/NA handling rejects multicast targets), so the recursion had no
     * exit condition: the first non-::1 IPv6 send with a registered
     * interface overflowed the kernel stack.  Multicast needs no
     * resolution at all — it maps directly onto 33:33:xx:xx:xx:xx.
     */
    uint8_t dst_mac[6];
    if (ipv6_is_multicast(dst->addr)) {
        /* IPv6 multicast maps into 33:33:xx:xx:xx:xx (low 32 bits). */
        dst_mac[0] = 0x33;
        dst_mac[1] = 0x33;
        dst_mac[2] = dst->addr[12];
        dst_mac[3] = dst->addr[13];
        dst_mac[4] = dst->addr[14];
        dst_mac[5] = dst->addr[15];
    } else if (ndp_lookup(dst, dst_mac) != 0) {
        /*
         * FIXED (v4.6.0): RPT-§11.5 — for a UNICAST destination with
         * no neighbour entry the old code fabricated a multicast MAC
         * and sent the frame into the void (and, worse, a receiver
         * could see it).  ndp_lookup() already emitted the Neighbor
         * Solicitation; drop this packet and let the retry succeed
         * once the advertisement caches the mapping.
         */
        return -1;
    }

    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct ipv6_hdr *ip6 = (struct ipv6_hdr *)packet;

    /* Version=6, Traffic Class=0, Flow Label=0 */
    ip6->version_traffic_flow[0] = 0x60;
    ip6->version_traffic_flow[1] = 0x00;
    ip6->version_traffic_flow[2] = 0x00;
    ip6->version_traffic_flow[3] = 0x00;

    /* Payload length */
    ip6->payload_len = htons(len);

    ip6->next_header = next_header;
    ip6->hop_limit = 64;

    memcpy(ip6->src_addr, iface->link_local.addr, 16);
    memcpy(ip6->dst_addr, dst->addr, 16);

    memcpy(packet + sizeof(struct ipv6_hdr), data, len);

    /* Send via Ethernet */
    int eth_total = (int)sizeof(struct eth_hdr) + total;
    uint8_t *frame = (uint8_t *)kmalloc((size_t)eth_total);
    if (!frame) {
        kfree(packet);
        return -1;
    }

    struct eth_hdr *eth = (struct eth_hdr *)frame;
    memcpy(eth->dst_mac, dst_mac, 6);
    memcpy(eth->src_mac, iface->mac, 6);
    eth->ethertype = htons(ETH_IPV6);

    memcpy(frame + sizeof(struct eth_hdr), packet, (size_t)total);

    int ret = netdev_send(iface->netdev, frame, eth_total);
    kfree(frame);
    kfree(packet);
    return ret;
}

/* ================================================================
 * IPv6 Packet Receiving / Local Delivery (1.0 backlog S3)
 *
 * Before this item the receive path stopped at protocol handling:
 * ipv6_input() never delivered a payload to an application and
 * ipv6_recv() had ZERO callers (it was a stub returning -1).  A small
 * receive queue now holds every locally addressed upper-layer payload
 * (and every ICMPv6 Echo Reply); ipv6_recv() drains it.  The ping6
 * command and the self-test are the real consumers of that queue.
 *
 * ipv6_input() is the packet-level entry of the receive path: it is what
 * the loopback transmit path calls for ::1, so a packet generated by this
 * stack traverses the same code as one that arrived from a wire.
 * ================================================================ */

#define IPV6_RXQ_SIZE        16
#define IPV6_RXQ_MAX_PAYLOAD 1024

struct ipv6_rx_entry {
    uint16_t    len;
    uint8_t     proto;
    ipv6_addr_t src;
    ipv6_addr_t dst;
    uint8_t     data[IPV6_RXQ_MAX_PAYLOAD];
};

static struct ipv6_rx_entry ipv6_rxq[IPV6_RXQ_SIZE];
static int ipv6_rxq_head;   /* next entry to dequeue */
static int ipv6_rxq_tail;   /* next entry to enqueue */
static int ipv6_rxq_count;
static spinlock_t ipv6_rxq_lock;

/* Counters the self-test reads to prove that the REAL receive path ran:
 * requests that reached the ICMPv6 echo handler, replies the transmit
 * path actually sent, and payloads handed to ipv6_recv(). */
static uint32_t ipv6_stat_echo_requests_rx;
static uint32_t ipv6_stat_echo_replies_tx;
static uint32_t ipv6_stat_echo_replies_rx;
static uint32_t ipv6_stat_local_deliveries;

/* Identifier for the next ping6 round (incremented per ipv6_ping() call so
 * replies to an earlier run can never be mistaken for the current one). */
static uint16_t ipv6_ping_next_id = 0x4155;

static void ipv6_process_packet(struct net_device *netdev,
                               const uint8_t *data, int len,
                               const uint8_t *src_mac);

/* Queue one payload for ipv6_recv().  Best effort: full queue drops the
 * oldest entry (a late echo reply is stale data, this is not a stream). */
static void ipv6_local_deliver(uint8_t proto, const uint8_t *src,
                               const uint8_t *dst, const uint8_t *payload,
                               int len) {
    if (!payload || !src || !dst || len < 0 || len > IPV6_RXQ_MAX_PAYLOAD) {
        return;
    }
    spin_lock(&ipv6_rxq_lock);
    if (ipv6_rxq_count >= IPV6_RXQ_SIZE) {
        ipv6_rxq_head = (ipv6_rxq_head + 1) % IPV6_RXQ_SIZE;
        ipv6_rxq_count--;
    }
    struct ipv6_rx_entry *e = &ipv6_rxq[ipv6_rxq_tail];
    e->len = (uint16_t)len;
    e->proto = proto;
    memcpy(e->src.addr, src, 16);
    memcpy(e->dst.addr, dst, 16);
    memcpy(e->data, payload, (size_t)len);
    ipv6_rxq_tail = (ipv6_rxq_tail + 1) % IPV6_RXQ_SIZE;
    ipv6_rxq_count++;
    ipv6_stat_local_deliveries++;
    spin_unlock(&ipv6_rxq_lock);
}

/*
 * ipv6_recv - dequeue one locally delivered upper-layer payload.
 *
 * Returns the number of payload bytes copied into @buf (0 when nothing is
 * queued) and optionally the IPv6 source/destination of the packet.
 * Non-blocking by design: callers poll (see ipv6_ping()).
 */
int ipv6_recv(void *buf, int max_len, ipv6_addr_t *src, ipv6_addr_t *dst) {
    if (!buf || max_len <= 0) return -1;

    spin_lock(&ipv6_rxq_lock);
    if (ipv6_rxq_count <= 0) {
        spin_unlock(&ipv6_rxq_lock);
        return 0;
    }
    struct ipv6_rx_entry *e = &ipv6_rxq[ipv6_rxq_head];
    int n = (int)e->len;
    if (n > max_len) n = max_len;
    memcpy(buf, e->data, (size_t)n);
    if (src) memcpy(src->addr, e->src.addr, 16);
    if (dst) memcpy(dst->addr, e->dst.addr, 16);
    ipv6_rxq_head = (ipv6_rxq_head + 1) % IPV6_RXQ_SIZE;
    ipv6_rxq_count--;
    spin_unlock(&ipv6_rxq_lock);
    return n;
}

/*
 * ipv6_input - packet-level receive entry (no Ethernet header).
 *
 * The ::1 transmit path feeds its own packets through here, and the
 * self-test injects a synthetic Echo Request through the same function;
 * both therefore exercise the real receive path end to end.
 */
int ipv6_input(const uint8_t *data, int len) {
    if (!data || len < (int)sizeof(struct ipv6_hdr)) return -1;
    ipv6_process_packet(NULL, data, len, NULL);
    return 0;
}


/* ================================================================
 * FIXED (v4.2.2): Walk IPv6 Extension Header Chain
 *
 * Walks the extension header chain to find the actual upper-layer
 * protocol. Each extension header has a "next header" field and a
 * "header length" field (hdr_ext_len, in 8-byte units, not including
 * the first 8 bytes of the header).
 *
 * Handles: Hop-by-Hop Options (0), Routing (43), Fragment (44),
 *          Destination Options (60).
 *
 * Parameters:
 *   next_header  - initial next_header value from the IPv6 header
 *   payload      - pointer to payload data; updated on success
 *   payload_len  - remaining payload length; updated on success
 *
 * Returns the actual upper-layer protocol number on success,
 * or -1 on error (malformed header, too many extensions, etc.).
 * ================================================================ */
static int ipv6_walk_headers(uint8_t next_header,
                              const uint8_t **payload, int *payload_len) {
    int ext_count = 0;

    while (ext_count < IPV6_MAX_EXT_HEADERS) {
        /* Check if this is an extension header we need to walk past */
        if (next_header != IPV6_EXT_HOP_BY_HOP &&
            next_header != IPV6_EXT_ROUTING &&
            next_header != IPV6_EXT_FRAGMENT &&
            next_header != IPV6_EXT_DEST_OPTS) {
            /* Not an extension header - this is the upper-layer protocol */
            return (int)next_header;
        }

        /* Need at least 2 bytes for the extension header to read length */
        if (*payload_len < 2) return -1;

        const struct ipv6_ext_hdr *ext =
            (const struct ipv6_ext_hdr *)(*payload);

        /* Total header size: (hdr_ext_len + 1) * 8 bytes */
        int ext_len = (int)(ext->hdr_ext_len + 1) * 8;

        /* Validate: minimum size and must fit within remaining payload */
        if (ext_len < 2 || ext_len > *payload_len) return -1;

        /*
         * FIXED (v4.15.0): P3-17 — this stack has no fragment reassembly.
         * An IPv6 Fragment header (44) is 8 bytes with the fragment offset
         * (in 8-octet units) in the high 13 bits of bytes 2..3 and the
         * M (more-fragments) flag in bit 0.  The old walk skipped the
         * header and delivered every fragment as if it were a complete
         * upper-layer packet.  Accept only a non-fragmented ("atomic")
         * fragment header (offset 0, M=0) and drop anything that would
         * need reassembly.
         */
        if (next_header == IPV6_EXT_FRAGMENT) {
            if (ext_len != 8) return -1;
            uint16_t off_flags = (uint16_t)(((uint16_t)(*payload)[2] << 8) |
                                            (*payload)[3]);
            if ((off_flags >> 3) != 0 || (off_flags & 0x0001u) != 0) {
                return -1;      /* fragmented packet: no reassembly support */
            }
        }

        next_header = ext->next_header;
        *payload += ext_len;
        *payload_len -= ext_len;
        ext_count++;
    }

    /* Too many extension headers - possible infinite loop */
    return -1;
}

/* ================================================================
 * FIXED (v4.3.3): IPV6-001 — Fix ICMPv6 checksum using correct pseudo-header.
 * Previously used multicast address as source in pseudo-header,
 * which didn't match the link-local address in the IPv6 header,
 * causing checksum verification failure.
 *
 * The pseudo-header uses the source and destination addresses as they
 * appear in the IPv6 header of the *outgoing* packet, plus the
 * upper-layer packet length and the Next Header value (58 for ICMPv6).
 * ================================================================ */
static uint16_t ipv6_icmp_checksum(const uint8_t *src_ip, const uint8_t *dst_ip,
                                    const uint8_t *icmp_data, uint16_t icmp_len) {
    uint32_t sum = 0;
    int i;

    /* IPv6 pseudo-header: Source Address (16 bytes) */
    for (i = 0; i < 16; i += 2) {
        sum += ((uint16_t)src_ip[i] << 8) | src_ip[i + 1];
    }
    /* IPv6 pseudo-header: Destination Address (16 bytes) */
    for (i = 0; i < 16; i += 2) {
        sum += ((uint16_t)dst_ip[i] << 8) | dst_ip[i + 1];
    }
    /* IPv6 pseudo-header: Upper-Layer Packet Length (32 bits) */
    sum += (icmp_len >> 16) & 0xFFFF;  /* upper length */
    sum += icmp_len & 0xFFFF;          /* lower length */
    /* IPv6 pseudo-header: Next Header = ICMPv6 (58) */
    sum += (uint32_t)IPV6_PROTO_ICMPV6;

    /* ICMPv6 data (checksum field is zeroed by caller) */
    for (i = 0; i < icmp_len; i += 2) {
        uint16_t word;
        if (i + 1 < icmp_len) {
            word = ((uint16_t)icmp_data[i] << 8) | icmp_data[i + 1];
        } else {
            word = (uint16_t)icmp_data[i] << 8;
        }
        sum += word;
    }

    /* Fold 32-bit sum to 16-bit */
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — ICMPv6 checksum VERIFICATION.
 *
 * The receive path never validated the ICMPv6 checksum, so any forged
 * Neighbor Advertisement (or echo reply) was processed.  Verification is
 * a ones-complement sum over the IPv6 pseudo-header plus the ICMPv6
 * message *including* its checksum field; a valid message folds to 0.
 * Returns 1 when the checksum is valid, 0 when it is not.
 * ================================================================ */
static int ipv6_icmp_verify(const uint8_t *src_ip, const uint8_t *dst_ip,
                            const uint8_t *icmp_data, uint16_t icmp_len) {
    uint32_t sum = 0;
    int i;

    for (i = 0; i < 16; i += 2) {
        sum += ((uint16_t)src_ip[i] << 8) | src_ip[i + 1];
        sum += ((uint16_t)dst_ip[i] << 8) | dst_ip[i + 1];
    }
    sum += (icmp_len >> 16) & 0xFFFF;
    sum += icmp_len & 0xFFFF;
    sum += (uint32_t)IPV6_PROTO_ICMPV6;

    for (i = 0; i < (int)icmp_len; i += 2) {
        uint16_t word;
        if (i + 1 < (int)icmp_len) {
            word = ((uint16_t)icmp_data[i] << 8) | icmp_data[i + 1];
        } else {
            word = (uint16_t)icmp_data[i] << 8;
        }
        sum += word;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (sum == 0xFFFF);
}

/* The link-local address this stack uses as the source of every IPv6
 * packet it sends (first active interface).  NULL when IPv6 has no
 * interface configured. */
static const ipv6_addr_t *ipv6_our_link_local(void) {
    for (int i = 0; i < ipv6_iface_count; i++) {
        if (ipv6_ifaces[i].in_use && ipv6_ifaces[i].netdev) {
            return &ipv6_ifaces[i].link_local;
        }
    }
    return NULL;
}

/* Is this address multicast? */
static int ipv6_is_multicast(const uint8_t addr[16]) {
    return (addr[0] == 0xFF);
}

/* Is this address a valid unicast source for a Neighbor Solicitation /
 * Advertisement (link-local, or unspecified for DAD)? */
static int ipv6_nd_source_ok(const uint8_t addr[16], int allow_unspecified) {
    if (ipv6_is_multicast(addr)) return 0;
    if (allow_unspecified && IPV6_IS_UNSPECIFIED((const ipv6_addr_t *)addr)) {
        return 1;
    }
    return IPV6_IS_LINKLOCAL((const ipv6_addr_t *)addr);
}

static void ipv6_process_packet(struct net_device *netdev,
                               const uint8_t *data, int len,
                               const uint8_t *src_mac) {
    (void)netdev;
    /*
     * 1.0 S3: the loopback/local entry (ipv6_input) has no Ethernet frame
     * and therefore no source MAC.  Use an all-zero address so the
     * neighbour-cache update below can never dereference NULL; the
     * "source is a non-multicast link-local" test keeps it from being
     * cached (the loopback address is not link-local).
     */
    static const uint8_t zero_mac[6] = {0, 0, 0, 0, 0, 0};
    if (!src_mac) src_mac = zero_mac;

    if (len < (int)sizeof(struct ipv6_hdr)) return;

    const struct ipv6_hdr *ip6 = (const struct ipv6_hdr *)data;

    /*
     * FIXED (v4.1.8): Validate IPv6 version field (must be 6).
     * Without this check, non-IPv6 packets could be processed
     * as IPv6, leading to incorrect behavior.  (L-16)
     */
    if ((ip6->version_traffic_flow[0] & 0xF0) != 0x60) return;

    uint16_t payload_len_u16 = ntohs(ip6->payload_len);
    /* FIXED (v4.5.0): P0-22 — int payload_len: ipv6_walk_headers() expects
     * int * (incompatible-pointer-type error with uint16_t *). */
    int payload_len = (int)payload_len_u16;
    int hdr_len = (int)sizeof(struct ipv6_hdr);

    if (payload_len > (uint16_t)(len - hdr_len)) return;

    const uint8_t *payload = data + hdr_len;

    /* Check if packet is for us */
    int for_us = 0;
    int i;

    /*
     * 1.0 S3: the loopback address ::1 is always local, whether or not an
     * interface exists (a NIC-less boot must still answer ping6 ::1).
     *
     * FIXED (v4.15.0): P3-18 — but ::1 is interface-scoped: it is local
     * only on the loopback path (ipv6_input() passes netdev == NULL; the
     * loopback device is named "lo").  A frame arriving on a physical NIC
     * whose destination is ::1 must not be accepted for this host.
     */
    if (memcmp(ip6->dst_addr,
               "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\x01", 16) == 0) {
        if (!netdev || strcmp(netdev->name, "lo") == 0)
            for_us = 1;
    }

    for (i = 0; i < ipv6_iface_count; i++) {
        if (ipv6_ifaces[i].in_use) {
            if (memcmp(ipv6_ifaces[i].link_local.addr, ip6->dst_addr, 16) == 0) {
                for_us = 1;
                break;
            }
        }
    }

    /* Also accept multicast */
    if (ip6->dst_addr[0] == 0xFF) {
        for_us = 1;
    }

    if (!for_us) return;

    /* FIXED (v4.2.2): Walk IPv6 extension header chain to find the
     * actual upper-layer protocol. This replaces the old direct
     * next_header check which could not handle packets with
     * Hop-by-Hop, Routing, Fragment, or Destination Options headers. */
    int actual_proto = ipv6_walk_headers(ip6->next_header, &payload, &payload_len);
    if (actual_proto < 0) return;

    /* Handle ICMPv6 */
    if (actual_proto == IPV6_PROTO_ICMPV6) {
        if (payload_len < 4) return;

        /*
         * FIXED (v4.6.0): RPT-§11.5 — the checksum was never verified, so
         * any on-link attacker could forge Neighbor Advertisements (and
         * echo replies) at will.  Verify it over the pseudo-header before
         * looking at the type.
         */
        if (!ipv6_icmp_verify(ip6->src_addr, ip6->dst_addr, payload,
                              (uint16_t)payload_len)) {
            log_printf(LOG_LEVEL_DEBUG, "ipv6: bad ICMPv6 checksum, dropped\n");
            return;
        }

        uint8_t icmp_type = payload[0];

        switch (icmp_type) {
        case ICMPV6_ECHO_REQUEST: {
            /* 1.0 S3: evidence counter — only reached after the packet was
             * accepted as addressed to us and its checksum verified. */
            ipv6_stat_echo_requests_rx++;

            /* FIXED (v4.6.0): RPT-§11.5 — remember the sender's
             * link-layer address from the frame we just received, so the
             * reply is unicast immediately instead of being dropped while
             * a Neighbour Solicitation is still outstanding. */
            if (ipv6_nd_source_ok(ip6->src_addr, 0) &&
                !(src_mac[0] & 0x01)) {
                ipv6_addr_t peer;
                memcpy(peer.addr, ip6->src_addr, 16);
                spin_lock(&ipv6_neighbor_lock);
                ipv6_neighbor_add(&peer, src_mac);
                spin_unlock(&ipv6_neighbor_lock);
            }

            /*
             * 1.0 S3: the source of the reply is the unicast address the
             * Echo Request was sent TO (RFC 4443 §4.2), which the
             * pseudo-header checksum must use.  For ::1 this is ::1 itself
             * (the loopback path in ipv6_send() puts it in the header); a
             * multicast request falls back to the interface link-local
             * address, which is what ipv6_send() uses for that case.
             */
            ipv6_addr_t reply_src;
            if (!ipv6_is_multicast(ip6->dst_addr)) {
                memcpy(reply_src.addr, ip6->dst_addr, 16);
            } else {
                const ipv6_addr_t *our = ipv6_our_link_local();
                if (!our) break;
                memcpy(reply_src.addr, our->addr, 16);
            }

            /* Build echo reply */
            int reply_len = (int)payload_len;
            uint8_t *reply = (uint8_t *)kmalloc((size_t)reply_len);
            if (!reply) return;
            memcpy(reply, payload, (size_t)reply_len);

            /* Change type to Echo Reply */
            reply[0] = ICMPV6_ECHO_REPLY;
            /* Clear checksum */
            reply[2] = 0;
            reply[3] = 0;

            {
                /* Build destination for reply (remote = original src) */
                ipv6_addr_t reply_dst;
                memcpy(reply_dst.addr, ip6->src_addr, 16);

                uint16_t csum = ipv6_icmp_checksum(reply_src.addr, reply_dst.addr,
                                                    reply, (uint16_t)reply_len);
                reply[2] = (uint8_t)((csum >> 8) & 0xFF);
                reply[3] = (uint8_t)(csum & 0xFF);

                /* 1.0 S3: the reply leaves through the real transmit path
                 * (for ::1 that path loops back through ipv6_input()). */
                if (ipv6_send(&reply_dst, IPV6_PROTO_ICMPV6, reply,
                              (uint16_t)reply_len) >= 0) {
                    ipv6_stat_echo_replies_tx++;
                }
            }

            kfree(reply);
            break;
        }

        /*
         * 1.0 S3: an Echo Reply addressed to us is the answer ping6 is
         * waiting for.  It is counted and handed to the application
         * receive queue, whose only public consumer is ipv6_recv().
         */
        case ICMPV6_ECHO_REPLY: {
            ipv6_stat_echo_replies_rx++;
            ipv6_local_deliver(IPV6_PROTO_ICMPV6, ip6->src_addr,
                               ip6->dst_addr, payload, payload_len);
            break;
        }

        case ICMPV6_ND_NEIGHBOR_SOL: {
            /*
             * FIXED (v4.6.0): RPT-§11.5 — RFC 4861 §7.1.1 validation:
             * ND messages must carry Hop Limit 255 and a non-multicast
             * source (unspecified is only legal for DAD); the solicited
             * target must be a unicast address.  Without this a forged
             * NS could overwrite neighbour entries for arbitrary peers.
             */
            if (ip6->hop_limit != 255) break;
            if (!ipv6_nd_source_ok(ip6->src_addr, 1)) break;
            if (payload_len < (int)sizeof(struct ndp_neighbor_sol)) break;

            const struct ndp_neighbor_sol *ns =
                (const struct ndp_neighbor_sol *)payload;
            if (ipv6_is_multicast(ns->target_addr)) break;

            /* Check if target is our address */
            int target_is_ours = 0;
            for (i = 0; i < ipv6_iface_count; i++) {
                if (ipv6_ifaces[i].in_use &&
                    memcmp(ipv6_ifaces[i].link_local.addr,
                           ns->target_addr, 16) == 0) {
                    target_is_ours = 1;
                    break;
                }
            }

            if (!target_is_ours) break;

            /* Parse Source Link-Layer Address option (length is in 8-byte
             * units and must fit the message). */
            int opt_offset = (int)sizeof(struct ndp_neighbor_sol);
            uint8_t ns_src_mac[6] = {0};
            int has_src_mac = 0;

            if (opt_offset + 8 <= (int)payload_len) {
                const uint8_t *opt = payload + opt_offset;
                if (opt[0] == NDP_OPT_SOURCE_LLADDR && opt[1] == 1) {
                    memcpy(ns_src_mac, opt + 2, 6);
                    has_src_mac = 1;
                }
            }

            /* Update neighbour cache (never for an unspecified/DAD source) */
            if (has_src_mac && !IPV6_IS_UNSPECIFIED((const ipv6_addr_t *)ip6->src_addr)) {
                ipv6_addr_t src_addr;
                memcpy(src_addr.addr, ip6->src_addr, 16);
                spin_lock(&ipv6_neighbor_lock);
                ipv6_neighbor_add(&src_addr, ns_src_mac);
                spin_unlock(&ipv6_neighbor_lock);
            }

            /* Build Neighbor Advertisement */
            int adv_len = (int)sizeof(struct ndp_neighbor_adv);
            int adv_opt_len = 2 + 6;  /* Target Link-Layer Address */
            int adv_total = adv_len + adv_opt_len;

            uint8_t *adv_pkt = (uint8_t *)kmalloc((size_t)adv_total);
            if (!adv_pkt) break;
            memset(adv_pkt, 0, (size_t)adv_total);

            struct ndp_neighbor_adv *na = (struct ndp_neighbor_adv *)adv_pkt;
            na->flags = NDP_FLAG_SOLICITED | NDP_FLAG_OVERRIDE;
            memcpy(na->target_addr, ns->target_addr, 16);

            /* Target Link-Layer Address option */
            uint8_t *adv_opt = adv_pkt + adv_len;
            adv_opt[0] = NDP_OPT_TARGET_LLADDR;
            adv_opt[1] = 1;  /* Length = 1 (8 bytes) */

            /* Find our MAC */
            for (i = 0; i < ipv6_iface_count; i++) {
                if (ipv6_ifaces[i].in_use &&
                    memcmp(ipv6_ifaces[i].link_local.addr,
                           ns->target_addr, 16) == 0) {
                    memcpy(adv_opt + 2, ipv6_ifaces[i].mac, 6);
                    break;
                }
            }

            ipv6_addr_t adv_dst;
            memcpy(adv_dst.addr, ip6->src_addr, 16);

            ipv6_send(&adv_dst, IPV6_PROTO_ICMPV6, adv_pkt, (uint16_t)adv_total);

            kfree(adv_pkt);
            break;
        }

        case ICMPV6_ND_NEIGHBOR_ADV: {
            /*
             * FIXED (v4.6.0): RPT-§11.5 — Neighbor Advertisement validation.
             *
             * The old code cached ANY target/L2-address pair from ANY NA,
             * so a single forged (checksum-valid) NA let an on-link
             * attacker redirect every IPv6 destination — a trivial MITM.
             * RFC 4861 requires Hop Limit 255 for ND; the advertisement
             * must originate from the target address itself (the D-flag
             * router-proxy case is deliberately not accepted: this host is
             * not a router); the target must be unicast; and an existing
             * mapping is only replaced when the Override flag is set.
             */
            if (ip6->hop_limit != 255) break;
            if (!ipv6_nd_source_ok(ip6->src_addr, 0)) break;
            if (payload_len < (int)sizeof(struct ndp_neighbor_adv)) break;

            const struct ndp_neighbor_adv *na =
                (const struct ndp_neighbor_adv *)payload;

            if (ipv6_is_multicast(na->target_addr)) break;
            if (memcmp(na->target_addr, ip6->src_addr, 16) != 0) {
                log_printf(LOG_LEVEL_DEBUG,
                           "ipv6: NA target != source, dropped\n");
                break;
            }

            /* Parse Target Link-Layer Address option */
            uint8_t na_mac[6];
            int have_mac = 0;
            int opt_offset = (int)sizeof(struct ndp_neighbor_adv);
            if (opt_offset + 8 <= (int)payload_len) {
                const uint8_t *opt = payload + opt_offset;
                if (opt[0] == NDP_OPT_TARGET_LLADDR && opt[1] == 1) {
                    memcpy(na_mac, opt + 2, 6);
                    have_mac = 1;
                }
            }
            /* Fall back to the Ethernet frame source when the option is
             * absent (the NA came from that MAC in any case). */
            if (!have_mac && !(src_mac[0] & 0x01)) {
                memcpy(na_mac, src_mac, 6);
                have_mac = 1;
            }
            if (!have_mac) break;

            ipv6_addr_t na_addr;
            memcpy(na_addr.addr, na->target_addr, 16);

            spin_lock(&ipv6_neighbor_lock);
            struct ipv6_neighbor_entry *entry = ipv6_neighbor_find(&na_addr);
            if (entry) {
                if (memcmp(entry->mac, na_mac, 6) != 0) {
                    if (na->flags & NDP_FLAG_OVERRIDE) {
                        memcpy(entry->mac, na_mac, 6);
                    }
                    /* else: keep the already-trusted mapping */
                }
                entry->state = 1;   /* reachable again */
            } else {
                ipv6_neighbor_add(&na_addr, na_mac);
            }
            spin_unlock(&ipv6_neighbor_lock);
            break;
        }

        default:
            break;
        }
    } else {
        /*
         * 1.0 S3: every other upper-layer protocol addressed to one of our
         * addresses is application data.  Hand the payload to the receive
         * queue that ipv6_recv() drains (before this item there was no
         * delivery path at all and ipv6_recv() had no caller).
         */
        ipv6_local_deliver((uint8_t)actual_proto, ip6->src_addr,
                           ip6->dst_addr, payload, payload_len);
    }
}

/*
 * ipv6_handle_packet - Ethernet/IPv6 receive entry used by net.c.
 *
 * Kept as the wire-facing wrapper; the actual packet processing is shared
 * with ipv6_input() (loopback + self-test injection) so both traverse the
 * same code path.
 */
void ipv6_handle_packet(struct net_device *netdev,
                        const uint8_t *data, int len,
                        const uint8_t src_mac[6]) {
    ipv6_process_packet(netdev, data, len, src_mac);
}

/* ================================================================
 * IPv6 Initialization
 * ================================================================ */
void ndp_init(void) {
    /* Already initialized as part of ipv6_init */
}

void ipv6_init(void) {
    log_printf(LOG_LEVEL_INFO, "ipv6: initializing IPv6 stack\n");

    spin_init(&ipv6_neighbor_lock);
    spin_init(&ipv6_iface_lock);
    spin_init(&ipv6_rxq_lock);

    memset(ipv6_neighbor_cache, 0, sizeof(ipv6_neighbor_cache));
    memset(ipv6_ifaces, 0, sizeof(ipv6_ifaces));
    /* 1.0 S3: start with an empty local-delivery queue. */
    memset(ipv6_rxq, 0, sizeof(ipv6_rxq));
    ipv6_rxq_head = ipv6_rxq_tail = ipv6_rxq_count = 0;

    /* Discover network devices and assign link-local addresses */
    struct net_device *netdev = netdev_get_first();
    while (netdev && ipv6_iface_count < MAX_IPV6_IF) {
        /* Skip loopback */
        if (strcmp(netdev->name, "lo") == 0) {
            netdev = netdev->next;
            continue;
        }

        if (ipv6_iface_count < MAX_IPV6_IF) {
            struct ipv6_iface *iface = &ipv6_ifaces[ipv6_iface_count];
            memset(iface, 0, sizeof(*iface));
            iface->in_use = 1;
            iface->netdev = netdev;
            memcpy(iface->mac, netdev->mac, 6);

            /* Generate link-local address from MAC */
            ipv6_gen_link_local(iface->mac, &iface->link_local);

            char addr_str[40];
            ipv6_addr_to_str(&iface->link_local, addr_str, sizeof(addr_str));

            log_printf(LOG_LEVEL_INFO,
                       "ipv6: interface '%s' link-local=%s\n",
                       netdev->name, addr_str);

            ipv6_iface_count++;
        }

        netdev = netdev->next;
    }

    log_printf(LOG_LEVEL_INFO, "ipv6: initialized %d interface(s)\n",
               ipv6_iface_count);
}

/* ================================================================
 * ICMPv6 ping engine (1.0 backlog S3)
 *
 * Sends Echo Requests through ipv6_send() and collects the replies from
 * the local-delivery queue through ipv6_recv().  For ::1 that is a
 * genuine round trip: ipv6_send() loops the packet back through
 * ipv6_input(), the echo handler builds a reply and transmits it, and the
 * reply is delivered to the queue this function drains.  Both the kernel
 * shell `ping6` command and the self-test below call THIS implementation.
 * ================================================================ */

/* Build a 16-byte ICMPv6 Echo message (8-byte header + "AuroraOS") with a
 * correct pseudo-header checksum for the (src, dst) pair the caller will
 * put in the IPv6 header. */
static void ipv6_build_echo_msg(uint8_t msg[16], uint8_t type,
                                uint16_t id, uint16_t seq,
                                const uint8_t *src, const uint8_t *dst) {
    memset(msg, 0, 16);
    msg[0] = type;                       /* type, code = 0 */
    msg[4] = (uint8_t)(id >> 8);
    msg[5] = (uint8_t)(id & 0xFF);
    msg[6] = (uint8_t)(seq >> 8);
    msg[7] = (uint8_t)(seq & 0xFF);
    memcpy(msg + 8, "AuroraOS", 8);
    uint16_t csum = ipv6_icmp_checksum(src, dst, msg, 16);
    msg[2] = (uint8_t)(csum >> 8);
    msg[3] = (uint8_t)(csum & 0xFF);
}

int ipv6_ping(const char *target, int count, struct ipv6_ping_stats *stats) {
    if (!target || !stats) return -1;
    memset(stats, 0, sizeof(*stats));

    ipv6_addr_t dst;
    if (ipv6_addr_from_str(target, &dst) != 0) return -1;
    if (count < 1) count = 1;
    if (count > IPV6_PING_MAX) count = IPV6_PING_MAX;

    /*
     * Source address the send path will put in the IPv6 header: ::1 for a
     * loopback destination, the interface link-local address otherwise.
     * The pseudo-header checksum must agree with that choice.
     */
    ipv6_addr_t src;
    if (IPV6_IS_LOOPBACK(&dst)) {
        memset(&src, 0, sizeof(src));
        src.addr[15] = 1;
    } else {
        const ipv6_addr_t *our = ipv6_our_link_local();
        if (!our) return -1;
        memcpy(&src, our, sizeof(src));
    }

    uint16_t id = ++ipv6_ping_next_id;
    for (int i = 0; i < count; i++) {
        uint8_t msg[16];
        uint16_t seq = (uint16_t)(i + 1);
        ipv6_build_echo_msg(msg, ICMPV6_ECHO_REQUEST, id, seq,
                            src.addr, dst.addr);

        uint64_t start = perf.uptime_ticks;
        stats->transmitted++;
        if (ipv6_send(&dst, IPV6_PROTO_ICMPV6, msg,
                      (uint16_t)sizeof(msg)) < 0) {
            continue;   /* no route/interface: no reply for this one */
        }

        int got = 0;
        uint64_t deadline = start + 100;   /* ~1 s at 100 Hz */
        for (;;) {
            uint8_t rx[64];
            ipv6_addr_t rsrc, rdst;
            int n;
            while ((n = ipv6_recv(rx, (int)sizeof(rx), &rsrc, &rdst)) > 0) {
                if (n >= 8 && rx[0] == ICMPV6_ECHO_REPLY &&
                    rx[4] == (uint8_t)(id >> 8) &&
                    rx[5] == (uint8_t)(id & 0xFF) &&
                    rx[6] == 0 && rx[7] == (uint8_t)(seq & 0xFF)) {
                    got = 1;
                    break;
                }
            }
            if (got) break;
            if (perf.uptime_ticks >= deadline) break;
            if (!IPV6_IS_LOOPBACK(&dst)) net_poll();
            yield();
        }

        if (got) {
            stats->received++;
            stats->got[i] = 1;
            stats->rtt_ms[i] =
                (uint32_t)((perf.uptime_ticks - start) * 10u);
        }
    }
    return stats->received;
}

/* ================================================================
 * Self-test hook (assigned to this branch: int ipv6_selftest(void))
 *
 * (a) ICMPv6 checksum/pseudo-header known-vector checks
 * (b) a synthetic Echo Request injected through the REAL ipv6_input()
 *     path produces a real Echo Reply on the transmit path, and that
 *     reply is delivered to ipv6_recv()
 * (c) ping6 ::1 through the real ping implementation gets replies
 * ================================================================ */
int ipv6_selftest(void) {
    int fails = 0;

#define IPV6_TEST_CHECK(name, cond) do { \
        if (!selftest_check((name), (cond))) fails++; \
    } while (0)

    /* ---- (a) checksum / pseudo-header known vectors ----
     * Computed independently over src || dst || upper-layer length (32-bit)
     * || next header (32-bit) || the 16-byte message. */
    static const uint8_t msg[16] = {
        0x80, 0x00, 0x00, 0x00, 0x12, 0x34, 0x00, 0x01,
        'A',  'u',  'r',  'o',  'r',  'a',  'O',  'S'
    };
    uint8_t lo[16];
    uint8_t ll1[16];
    uint8_t ll2[16];
    memset(lo, 0, sizeof(lo));
    lo[15] = 1;
    memset(ll1, 0, sizeof(ll1));
    ll1[0] = 0xFE; ll1[1] = 0x80; ll1[15] = 1;
    memset(ll2, 0, sizeof(ll2));
    ll2[0] = 0xFE; ll2[1] = 0x80; ll2[15] = 2;

    uint16_t c_lo = ipv6_icmp_checksum(lo, lo, msg, (uint16_t)sizeof(msg));
    uint16_t c_ll = ipv6_icmp_checksum(ll1, ll2, msg, (uint16_t)sizeof(msg));
    IPV6_TEST_CHECK("ipv6: ICMPv6 checksum ::1 known vector (0xF7E4)",
                    c_lo == 0xF7E4);
    IPV6_TEST_CHECK("ipv6: ICMPv6 checksum link-local known vector (0xFAE1)",
                    c_ll == 0xFAE1);

    uint8_t emsg[16];
    memcpy(emsg, msg, sizeof(emsg));
    emsg[2] = (uint8_t)(c_lo >> 8);
    emsg[3] = (uint8_t)(c_lo & 0xFF);
    int ok_valid = ipv6_icmp_verify(lo, lo, emsg, (uint16_t)sizeof(emsg));
    emsg[8] ^= 0x01;   /* one flipped payload bit must fail verification */
    int ok_corrupt = ipv6_icmp_verify(lo, lo, emsg, (uint16_t)sizeof(emsg));
    IPV6_TEST_CHECK("ipv6: checksum verify accepts valid, rejects corrupt",
                    ok_valid && !ok_corrupt);

    /* ---- (b) inject a synthetic Echo Request into ipv6_input() ---- */
    uint8_t pkt[sizeof(struct ipv6_hdr) + 16];
    memset(pkt, 0, sizeof(pkt));
    struct ipv6_hdr *ip6 = (struct ipv6_hdr *)pkt;
    ip6->version_traffic_flow[0] = 0x60;
    ip6->payload_len = htons(16);
    ip6->next_header = IPV6_PROTO_ICMPV6;
    ip6->hop_limit = 64;
    memcpy(ip6->src_addr, lo, 16);
    memcpy(ip6->dst_addr, lo, 16);
    ipv6_build_echo_msg(pkt + sizeof(struct ipv6_hdr), ICMPV6_ECHO_REQUEST,
                        0x5A5A, 1, lo, lo);

    uint32_t req0  = ipv6_stat_echo_requests_rx;
    uint32_t tx0   = ipv6_stat_echo_replies_tx;
    uint32_t del0  = ipv6_stat_local_deliveries;
    int in_ret = ipv6_input(pkt, (int)sizeof(pkt));
    IPV6_TEST_CHECK("ipv6: injected Echo Request entered ipv6_input path",
                    in_ret == 0 && ipv6_stat_echo_requests_rx == req0 + 1);
    IPV6_TEST_CHECK("ipv6: Echo Reply generated and transmitted",
                    ipv6_stat_echo_replies_tx == tx0 + 1);

    uint8_t rx[64];
    ipv6_addr_t rsrc;
    ipv6_addr_t rdst;
    int n = ipv6_recv(rx, (int)sizeof(rx), &rsrc, &rdst);
    int reply_ok = (n >= 8) && rx[0] == ICMPV6_ECHO_REPLY &&
                   rx[4] == 0x5A && rx[5] == 0x5A && rx[7] == 1;
    IPV6_TEST_CHECK("ipv6: Echo Reply delivered to ipv6_recv()",
                    reply_ok && ipv6_stat_local_deliveries > del0);

    /* ---- (c) ping6 ::1 through the real implementation ---- */
    struct ipv6_ping_stats st;
    int replies = ipv6_ping("::1", 4, &st);
    IPV6_TEST_CHECK("ipv6: ping6 ::1 loopback round trip (replies >= 1)",
                    replies >= 1 && st.received == replies);
    IPV6_TEST_CHECK("ipv6: ping6 ::1 transmits and receives 4/4",
                    st.transmitted == 4 && st.received == 4 &&
                    st.got[0] && st.got[3]);

    /* ---- (d) textual address parser (FIXED (v4.11.0): P1-34) ----
     * The compressed "X::Y" form is the one every real address uses; the
     * old parser rejected all of them (the runtime ping6 evidence in the
     * audit: only "::1" and the fully expanded form worked). */
    {
        static const struct {
            const char *text;
            uint8_t     bytes[16];
        } valid[] = {
            { "::1",              { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 } },
            { "0:0:0:0:0:0:0:1",  { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 } },
            { "2001:db8::1",      { 0x20,0x01,0x0d,0xb8,0,0,0,0,
                                    0,0,0,0,0,0,0,1 } },
            { "fe80::1",          { 0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,1 } },
            { "1::",              { 0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0 } },
            { "::",               { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 } },
            { "1:2:3:4:5:6:7:8",  { 0,1,0,2,0,3,0,4,0,5,0,6,0,7,0,8 } },
            { "1:2:3:4:5:6:7::",  { 0,1,0,2,0,3,0,4,0,5,0,6,0,7,0,0 } },
            { "ABCD::EF01",       { 0xab,0xcd,0,0,0,0,0,0,0,0,0,0,0,0,
                                    0xef,0x01 } },
        };
        static const char *invalid[] = {
            "2001:db8:::1",     /* three colons */
            "1::2::3",          /* two "::" */
            ":",                /* bare colon */
            "1:",               /* trailing single colon */
            "1:2:3:4:5:6:7",    /* 7 groups, no "::" */
            "1:2:3:4:5:6:7:8:9",/* 9 groups */
            "12345::1",         /* >4 hex digits in a group */
            "1:2:3:4:5:6:7:8::",/* "::" compresses nothing */
            "g::1",             /* not hex */
            "fe80::1%eth0",     /* zone id is not part of the address */
        };

        int parser_ok = 1;
        ipv6_addr_t parsed;
        for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
            memset(&parsed, 0xFF, sizeof(parsed));
            if (ipv6_addr_from_str(valid[i].text, &parsed) != 0 ||
                memcmp(parsed.addr, valid[i].bytes, 16) != 0) {
                log_printf(LOG_LEVEL_ERR,
                           "ipv6: parser rejected/misparsed '%s'\n",
                           valid[i].text);
                parser_ok = 0;
            }
        }
        IPV6_TEST_CHECK("ipv6: parses compressed/full address forms", parser_ok);

        int reject_ok = 1;
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
            memset(&parsed, 0, sizeof(parsed));
            if (ipv6_addr_from_str(invalid[i], &parsed) == 0) {
                log_printf(LOG_LEVEL_ERR,
                           "ipv6: parser accepted malformed '%s'\n",
                           invalid[i]);
                reject_ok = 0;
            }
        }
        IPV6_TEST_CHECK("ipv6: rejects malformed addresses", reject_ok);

        /* Round trip through the canonical printer. */
        char text[64];
        ipv6_addr_from_str("2001:db8::1", &parsed);
        ipv6_addr_to_str(&parsed, text, sizeof(text));
        ipv6_addr_t reparsed;
        IPV6_TEST_CHECK("ipv6: from_str/to_str/from_str round trip",
                        strcmp(text, "2001:db8:0:0:0:0:0:1") == 0 &&
                        ipv6_addr_from_str(text, &reparsed) == 0 &&
                        memcmp(reparsed.addr, parsed.addr, 16) == 0);
    }

#undef IPV6_TEST_CHECK

    if (fails) {
        log_printf(LOG_LEVEL_ERR, "ipv6_selftest: %d check(s) FAILED\n", fails);
    }
    return fails;
}
