/*
 * net.c - TCP/IP Network Protocol Stack Implementation
 *
 * Implements Ethernet, ARP, IPv4, ICMP, UDP, and TCP layers.
 * Integrates with the VirtIO netdev driver layer.
 */
#include "net.h"
#include "log.h"
#include "string.h"
#include "../include/errno.h"  /* FIXED (v4.3.7): BUG-08 */
#include "../netdev.h"
#include "../smp.h"
#include "../mem.h"
#include "../perf.h"       /* FIXED (v4.3.2): ARP-001 — get_uptime_ms() */
#include "../sched.h"      /* FIXED (v4.3.3): TCP-001 — schedule() */
#include "../aslr.h"      /* FIXED (v4.6.0): RPT-§11.4 — chacha20 CSPRNG for ISNs */
#include "unix.h"
#include "../include/selftest.h"        /* AF_UNIX (v4.2.6) */
#include <stdint.h>

/* FIXED (v4.5.0): P0-22 — Forward declarations.  ipv4_send_raw() and
 * ipv4_reassemble() call these before their later definitions in the
 * file (previously implicit declarations + "conflicting types"). */
static int eth_send(struct net_device *netdev, const uint8_t *dst_mac,
                    uint16_t ethertype, const void *data, int len);
static inline uint64_t get_uptime_ms(void);
/* FIXED (v4.5.2): P2-ARP-PENDING — defined below, used by ipv4_send_raw(). */
static void arp_pending_add(struct net_device *netdev, const uint8_t ip[4],
                            const uint8_t *pkt, uint16_t len);
/* FIXED (v4.11.0): P2-58 — the congestion-control hooks are declared in
 * net.h (tcp_cong_socket_init / set_initial_snd_una / get_rto /
 * start|complete_rtt_measure); net.c is where they are wired in. */

/* FIXED (v4.6.0): RPT-§11.4 — net_poll() reentrancy guard (defined here so
 * net_init() below can reset it; the poll body lives at the end of file). */
static int net_poll_active = 0;

/* ================================================================
 * IPv4 Fragmentation & Reassembly
 * ================================================================ */
/* FIXED (v4.3.4): IPV4-001 — IPv4 fragmentation and reassembly.
 * Previously IPv4 had no fragmentation support — packets larger than
 * MTU were silently dropped or truncated.  Now implements:
 *   - Fragmentation: split large packets into MTU-sized fragments
 *   - Reassembly: collect fragments and rebuild the original datagram
 */

#define IPV4_MAX_FRAG_QUEUES 32     /* FIXED (v4.6.0): RPT-§11.4 — was 16 */
#define IPV4_FRAG_TIMEOUT_MS 30000  /* 30 seconds */
#define MTU_MAX 65536
#define IPV4_MAX_PAYLOAD 65515      /* 65535 - 20-byte IPv4 header */
/* FIXED (v4.6.0): RPT-§4.16 — one bitmap bit per 8-byte fragment unit:
 * 65536 bytes / 8 = 8192 bits = 1024 bytes. */
#define IPV4_FRAG_BITMAP_BYTES (IPV4_MAX_PAYLOAD / 8 / 8 + 1)

/* FIXED (v4.6.0): RPT-§4.16 — Fragment queue entry.
 *
 * The old entry stored the raw fragment bytes INCLUDING each fragment's
 * 20-byte IPv4 header but claimed q->total_len was a payload length, and
 * completed a datagram when received >= total_len.  Both were wrong:
 *   - completion by byte count lets duplicated/overlapping fragments
 *     "cover holes", so an attacker could make a 64-byte datagram
 *     complete while the middle 1.4 KiB still held stale kmalloc garbage
 *     (remote heap-disclosure through the port-7 echo service);
 *   - the buffer was never zeroed and the payload was later parsed as an
 *     IPv4 header, so no fragmented datagram was dispatched correctly.
 * The queue now stores only the PAYLOAD (q->data[0]) and tracks receipt
 * with a bitmap of 8-byte units; the per-datagram identity that the
 * dispatch path needs (protocol, src, dst, payload length) is saved in
 * the queue and handed back with the buffer. */
struct ipv4_frag_entry {
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t id;
    uint8_t  protocol;
    uint8_t  hdr_len;      /* IHL of the datagram (bytes) */
    uint8_t  *data;        /* reassembled PAYLOAD (no IPv4 header) */
    uint16_t total_len;    /* total payload length, 0 until last fragment */
    uint8_t  *bitmap;      /* one bit per received 8-byte payload unit */
    uint64_t timestamp;    /* for timeout / oldest-queue eviction */
    int      in_use;
};

static struct ipv4_frag_entry g_frag_queues[IPV4_MAX_FRAG_QUEUES];

/* ================================================================
 * Byte Order Conversion
 * ================================================================ */
static inline uint16_t ntohs(uint16_t n) {
    return ((n & 0xFF) << 8) | ((n & 0xFF00) >> 8);
}

/* Forward declarations for protocol handlers */
static void icmp_handle_packet(struct net_device *netdev,
                               const uint8_t src_ip[4],
                               const uint8_t *data, int len);
static void udp_handle_packet(const uint8_t src_ip[4],
                              const uint8_t dst_ip[4],
                              const uint8_t *data, int len);
static void tcp_handle_packet(const uint8_t src_ip[4],
                              const uint8_t dst_ip[4],
                              const uint8_t *data, int len);
/* FIXED (v4.11.0): P1-38 — tcp_close(LISTEN) sends RSTs to pending children
 * before the definition of tcp_send_rst() further down. */
static void tcp_send_rst(const uint8_t local_ip[4], uint16_t local_port,
                         const uint8_t peer_ip[4], uint16_t peer_port,
                         uint32_t seq, uint32_t ack, uint8_t flags);
/* FIXED (v4.11.0): P2-1 SMP diagnostic dump (defined after the loopback
 * device state it reports). */
static void tcp_loopback_diag(int cs, int srv, int sent, int got,
                              int want, const char *where);
/* FIXED (v4.11.0): P2-1 SMP diagnostic — loopback FIFO depth, defined with
 * the loopback device further down (file-scope tentative declaration). */
static int loopback_count;

static inline uint16_t htons(uint16_t n) {
    return ntohs(n);
}

static inline uint32_t ntohl(uint32_t n) {
    return ((n & 0xFF) << 24) | ((n & 0xFF00) << 8) |
           ((n & 0xFF0000) >> 8) | ((n & 0xFF000000) >> 24);
}

static inline uint32_t htonl(uint32_t n) {
    return ntohl(n);
}

/* ================================================================
 * Checksum Calculation (RFC 1071)
 * ================================================================ */
static uint16_t checksum_calc(const void *data, int len) {
    uint32_t sum = 0;
    const uint16_t *ptr = (const uint16_t *)data;

    while (len > 1) {
        sum += *ptr++;
        len -= 2;
    }
    /* FIXED (v4.2.7): BUG-TCP-CSUM-ODD — The remaining odd byte must
     * be treated as the high byte of a 16-bit word with a zero low byte
     * (RFC 1071).  Previously it was treated as the low byte, yielding
     * incorrect checksums for odd-length data. */
    if (len > 0) {
        sum += ((uint16_t)*(const uint8_t *)ptr) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static uint16_t ip_checksum(const void *data, int len) {
    return checksum_calc(data, len);
}

/* ================================================================
 * IPv4 Fragmentation & Reassembly Functions
 * ================================================================ */

/* FIXED (v4.3.4): IPV4-001 — Send a raw IPv4 packet (header already built) */
static int ipv4_send_raw(struct net_if *iface, uint8_t *packet,
                          uint16_t total_len, const uint8_t dst_ip[4], uint8_t proto) {
    (void)proto;
    uint8_t dst_mac[6];
    /* FIXED (v4.3.7): BUG-3C — Skip ARP for loopback (127.0.0.0/8).
     * Loopback packets go through the loopback netdev directly and
     * don't need a MAC address. */
    if (dst_ip[0] == 127) {
        memset(dst_mac, 0, 6);
    } else if (dst_ip[0] == 255 && dst_ip[1] == 255 &&
               dst_ip[2] == 255 && dst_ip[3] == 255) {
        /* FIXED (v4.5.1): P2-BROADCAST — 255.255.255.255 is a broadcast;
         * use the broadcast MAC directly instead of ARP'ing for it
         * (DHCP DISCOVER must go out as a broadcast frame). */
        memset(dst_mac, 0xFF, 6);
    } else {
        /* FIXED (v4.5.2): P2-GATEWAY — route off-subnet destinations via
         * the interface gateway.  Previously every unicast ARP'd the
         * destination IP directly, so anything outside 10.0.2.0/24 (e.g.
         * example.com -> 198.18.8.75) never resolved and TCP connect
         * hung.  On-link hosts resolve directly; off-link go via gateway. */
        int on_link =
            ((iface->ip[0] & iface->netmask[0]) == (dst_ip[0] & iface->netmask[0])) &&
            ((iface->ip[1] & iface->netmask[1]) == (dst_ip[1] & iface->netmask[1])) &&
            ((iface->ip[2] & iface->netmask[2]) == (dst_ip[2] & iface->netmask[2])) &&
            ((iface->ip[3] & iface->netmask[3]) == (dst_ip[3] & iface->netmask[3]));
        const uint8_t *next_hop = on_link ? dst_ip : iface->gateway;

        if (arp_lookup(next_hop, dst_mac) != 0) {
            /* FIXED (v4.5.2): P2-ARP-PENDING — arp_lookup() already
             * broadcast a request, but the old code dropped the packet
             * here, so the first unicast to any unresolved host (the DNS
             * query, a TCP SYN) was always lost.  Hold it and resend when
             * the reply arrives.  Report success: the packet is accepted. */
            arp_pending_add(iface->netdev, next_hop, packet, total_len);
            return 0;
        }
    }
    return eth_send(iface->netdev, dst_mac, ETH_IPV4, packet, total_len);
}

/* FIXED (v4.3.4): IPV4-001 — Fragment a large packet */
static int ipv4_fragment_and_send(struct net_if *iface, uint8_t *packet,
                                   uint16_t total_len, const uint8_t dst_ip[4], uint8_t proto) {
    /* FIXED (v4.9.3): NET-FRAG — compare against the interface MTU as an
     * int: the old (uint16_t)iface->mtu cast truncated the loopback MTU
     * 65536 to 0, so every loopback datagram was needlessly "fragmented". */
    if ((int)total_len <= iface->mtu) {
        return ipv4_send_raw(iface, packet, total_len, dst_ip, proto);
    }

    /* Calculate fragment sizes */
    uint16_t hdr_len = 20;  /* standard IPv4 header */
    /* FIXED (v4.9.3): NET-FRAG-ALIGN — every fragment except the last must
     * carry a payload that is a multiple of 8 bytes (RFC 791); the mask was
     * applied to a signed int expression, so guard the degenerate MTUs
     * before using the result. */
    if (iface->mtu <= (int)hdr_len + 7) return -EMSGSIZE;
    uint16_t max_data = (uint16_t)((iface->mtu - hdr_len) & ~7);  /* 8-byte aligned */
    uint16_t data_len = total_len - hdr_len;
    uint16_t offset = 0;
    /* FIXED (v4.6.0): RPT-§11.4 — the fragmentation ID counter was a plain
     * static uint16_t (non-atomic increment): two CPUs could emit two
     * in-flight datagrams with the same (src,id,proto) key, which the peer
     * would splice together during reassembly. */
    static uint16_t frag_id = 0;
    uint16_t id = (uint16_t)__atomic_fetch_add(&frag_id, 1, __ATOMIC_RELAXED);

    struct ipv4_hdr *ip = (struct ipv4_hdr *)packet;

    while (offset < data_len) {
        uint16_t frag_len = (data_len - offset > max_data) ? max_data : (data_len - offset);
        uint8_t more = (offset + frag_len < data_len) ? 1 : 0;  /* MF flag */

        /* Build fragment header */
        uint8_t *frag_pkt = (uint8_t *)kmalloc((size_t)iface->mtu);
        if (!frag_pkt) return -ENOMEM;

        struct ipv4_hdr *frag_ip = (struct ipv4_hdr *)frag_pkt;
        memcpy(frag_ip, ip, hdr_len);
        frag_ip->total_len = htons(hdr_len + frag_len);
        /* FIXED (v4.9.3): NET-FRAG — the flags/offset word is a 16-bit
         * network-order field: MF is bit 13 (0x2000), DF is bit 14 and the
         * fragment offset lives in bits 12:0 in 8-byte units.  The old code
         * used 0x20 for MF and byte-swapped (offset/8)|more as a whole,
         * which put the offset in the wrong byte and set the reserved bit,
         * so no receiver could ever reassemble a fragmented datagram. */
        frag_ip->flags_frag = htons((uint16_t)((more ? 0x2000U : 0U) |
                                               ((offset / 8U) & 0x1FFFU)));
        frag_ip->id = htons(id);
        frag_ip->checksum = 0;
        frag_ip->checksum = ip_checksum(frag_ip, hdr_len);

        /* Copy fragment data */
        memcpy(frag_pkt + hdr_len, packet + hdr_len + offset, frag_len);

        /*
         * Send fragment.  FIXED (v4.15.1): P3-29 — the send result used to be
         * discarded and the function always returned 0, so a full ARP
         * pending queue (or transmit failure) silently lost fragments while
         * the caller believed the datagram was sent.  Stop at the first
         * failure and report it; earlier fragments may already be on the
         * wire, which the peer drops at reassembly timeout.
         */
        int src = ipv4_send_raw(iface, frag_pkt, hdr_len + frag_len, dst_ip, proto);
        kfree(frag_pkt);
        if (src < 0) return src;
        offset += frag_len;
    }
    return 0;
}

/* FIXED (v4.6.0): RPT-§4.16 — Reassemble a fragmented IPv4 datagram.
 *
 * Discipline:
 *  - fragments are stored by PAYLOAD offset (the RFC 791 fragment offset
 *    is measured in 8-byte units from the first payload byte, not from
 *    the start of the IP header);
 *  - receipt is tracked per 8-byte payload unit in q->bitmap, so duplicate
 *    or overlapping fragments cannot inflate a byte counter into
 *    "complete" (the old code counted bytes and could declare a datagram
 *    complete with holes that held stale heap data);
 *  - the buffer is zeroed at allocation, so a hole can never leak heap
 *    contents even if a bug lets a partial datagram through;
 *  - completion requires every bitmap unit of the datagram to be set;
 *  - on completion the queue hands back the payload together with the
 *    saved protocol/src/dst/payload length, so the dispatch path never
 *    parses the buffer as an IPv4 header.
 * Returns 0 when complete, -EAGAIN while more fragments are needed,
 * -1 for malformed/overlapping input (queue dropped), -ENOMEM.
 */
static int ipv4_reassemble(struct ipv4_hdr *ip, uint16_t ip_total_len, int ihl,
                           uint8_t **out_payload, uint16_t *out_payload_len,
                           uint8_t out_src[4], uint8_t out_dst[4],
                           uint8_t *out_protocol) {
    if (!ip || !out_payload || !out_payload_len) return -1;
    if (ihl < (int)sizeof(struct ipv4_hdr) || (int)ip_total_len < ihl) return -1;

    uint16_t frag_off = ntohs(ip->flags_frag);
    uint32_t offset = (uint32_t)(frag_off & 0x1FFF) * 8;
    int      more = (frag_off & 0x2000) != 0;
    uint16_t id = ntohs(ip->id);
    uint16_t payload_len = (uint16_t)((int)ip_total_len - ihl);
    const uint8_t *payload = ((const uint8_t *)ip) + ihl;

    /* RFC 791: every fragment except the last carries a multiple of 8
     * payload bytes, and a fragment without payload is meaningless. */
    if (payload_len == 0) return -1;
    if (more && (payload_len & 7)) return -1;
    if (offset + payload_len > (uint32_t)IPV4_MAX_PAYLOAD) return -1;

    /* Convert src/dst IP to uint32_t for comparison */
    uint32_t src_ip = ((uint32_t)ip->src_ip[0] << 24) | ((uint32_t)ip->src_ip[1] << 16) |
                      ((uint32_t)ip->src_ip[2] << 8)  |  (uint32_t)ip->src_ip[3];
    uint32_t dst_ip = ((uint32_t)ip->dst_ip[0] << 24) | ((uint32_t)ip->dst_ip[1] << 16) |
                      ((uint32_t)ip->dst_ip[2] << 8)  |  (uint32_t)ip->dst_ip[3];

    /* Find an existing fragment queue for this datagram */
    struct ipv4_frag_entry *q = NULL;
    int i;
    for (i = 0; i < IPV4_MAX_FRAG_QUEUES; i++) {
        if (g_frag_queues[i].in_use &&
            g_frag_queues[i].src_ip == src_ip &&
            g_frag_queues[i].dst_ip == dst_ip &&
            g_frag_queues[i].id == id &&
            g_frag_queues[i].protocol == ip->protocol) {
            q = &g_frag_queues[i];
            break;
        }
    }

    if (!q) {
        /* Prefer a free slot; otherwise evict the oldest queue so a burst
         * of unrelated datagrams cannot wedge reassembly forever.
         * FIXED (v4.6.0): RPT-§11.4 — the fixed 16-queue pool had no
         * eviction, so one sender could park every queue for 30 s. */
        int evict = -1;
        uint64_t oldest = UINT64_MAX;
        for (i = 0; i < IPV4_MAX_FRAG_QUEUES; i++) {
            if (!g_frag_queues[i].in_use) {
                q = &g_frag_queues[i];
                break;
            }
            if (g_frag_queues[i].timestamp < oldest) {
                oldest = g_frag_queues[i].timestamp;
                evict = i;
            }
        }
        if (!q) {
            if (evict < 0) return -ENOMEM;
            q = &g_frag_queues[evict];
            kfree(q->data);
            kfree(q->bitmap);
            memset(q, 0, sizeof(*q));
        }
        memset(q, 0, sizeof(*q));
        q->data = (uint8_t *)kmalloc(IPV4_MAX_PAYLOAD);
        q->bitmap = (uint8_t *)kmalloc(IPV4_FRAG_BITMAP_BYTES);
        if (!q->data || !q->bitmap) {
            if (q->data) kfree(q->data);
            if (q->bitmap) kfree(q->bitmap);
            memset(q, 0, sizeof(*q));
            return -ENOMEM;
        }
        memset(q->data, 0, IPV4_MAX_PAYLOAD);
        memset(q->bitmap, 0, IPV4_FRAG_BITMAP_BYTES);
        q->src_ip = src_ip;
        q->dst_ip = dst_ip;
        q->id = id;
        q->protocol = ip->protocol;
        q->hdr_len = (uint8_t)ihl;
        q->in_use = 1;
    } else if (q->hdr_len != (uint8_t)ihl) {
        /* All fragments of a datagram share its header length. */
        goto frag_drop;
    }

    /* Overlapping or conflicting last fragments: RFC 5722 says drop the
     * whole datagram instead of guessing which copy is authentic. */
    if (!more) {
        uint16_t datagram_len = (uint16_t)(offset + payload_len);
        if (q->total_len != 0 && q->total_len != datagram_len) goto frag_drop;
        q->total_len = datagram_len;
    }

    /* Copy the fragment payload at its payload offset and mark its
     * 8-byte units.  Duplicate/overlapping copies are harmless: the
     * bitmap is idempotent. */
    memcpy(q->data + offset, payload, payload_len);
    {
        uint32_t first = offset / 8;
        uint32_t last  = (offset + payload_len + 7) / 8;
        uint32_t max_units = (uint32_t)IPV4_FRAG_BITMAP_BYTES * 8;
        for (uint32_t b = first; b < last && b < max_units; b++) {
            q->bitmap[b / 8] |= (uint8_t)(1u << (b % 8));
        }
    }
    q->timestamp = get_uptime_ms();

    /* Without the last fragment the total length is unknown. */
    if (q->total_len == 0) return -EAGAIN;

    /* Complete only when every 8-byte unit of the datagram is present. */
    {
        uint32_t need = ((uint32_t)q->total_len + 7) / 8;
        for (uint32_t b = 0; b < need; b++) {
            if (!(q->bitmap[b / 8] & (uint8_t)(1u << (b % 8)))) {
                return -EAGAIN;
            }
        }
    }

    *out_payload = q->data;
    *out_payload_len = q->total_len;
    memcpy(out_src, ip->src_ip, 4);
    memcpy(out_dst, ip->dst_ip, 4);
    *out_protocol = q->protocol;

    /* Ownership of the payload buffer moves to the caller. */
    q->data = NULL;
    kfree(q->bitmap);
    q->bitmap = NULL;
    q->in_use = 0;
    return 0;

frag_drop:
    kfree(q->data);
    q->data = NULL;
    kfree(q->bitmap);
    q->bitmap = NULL;
    q->in_use = 0;
    return -1;
}

/* FIXED (v4.3.4): IPV4-001 — Clean up stale fragment queues */
static void ipv4_frag_timeout(void) {
    uint64_t now = get_uptime_ms();
    int i;
    for (i = 0; i < IPV4_MAX_FRAG_QUEUES; i++) {
        if (g_frag_queues[i].in_use &&
            now - g_frag_queues[i].timestamp > IPV4_FRAG_TIMEOUT_MS) {
            /* FIXED (v4.6.0): RPT-§4.16 — clear the slot fully (data and
             * bitmap to NULL) so a later queue reuse or a second timeout
             * pass cannot double-free the buffers. */
            kfree(g_frag_queues[i].data);
            kfree(g_frag_queues[i].bitmap);
            log_printf(LOG_LEVEL_DEBUG, "ipv4: frag timeout id=%u\n",
                       g_frag_queues[i].id);
            memset(&g_frag_queues[i], 0, sizeof(g_frag_queues[i]));
        }
    }
}

static uint16_t tcp_udp_checksum(const uint8_t src_ip[4],
                                  const uint8_t dst_ip[4],
                                  uint8_t protocol,
                                  const void *data, int len) {
    /* Pseudo-header */
    struct {
        uint8_t  src_ip[4];
        uint8_t  dst_ip[4];
        uint8_t  zero;
        uint8_t  protocol;
        uint16_t length;
    } __attribute__((packed)) pseudo;

    memcpy(pseudo.src_ip, src_ip, 4);
    memcpy(pseudo.dst_ip, dst_ip, 4);
    pseudo.zero = 0;
    pseudo.protocol = protocol;
    pseudo.length = htons((uint16_t)len);

    /*
     * FIXED (v4.5.1): P2-CSUM-BYTESEX — accumulate 16-bit words in NETWORK
     * byte order (RFC 1071), not host byte order.  The previous code summed
     * raw host-order words (little-endian on x86), which produced a
     * checksum that no other TCP/IP stack (or QEMU's SLiRP) would accept,
     * so every UDP/TCP datagram the kernel sent was silently dropped —
     * DHCP DISCOVER went out but no OFFER ever came back.
     * Words are assembled big-endian by hand; the folded result is
     * byte-swapped on return so the value is correct ON THE WIRE.
     */
    uint32_t sum = 0;
    /* Pseudo-header: src/dst IP + zero + protocol + length (all network
     * byte order fields, length already htons()'d above). */
    for (int i = 0; i < (int)sizeof(pseudo) / 2; i++) {
        const uint8_t *p = (const uint8_t *)&pseudo + (size_t)i * 2;
        sum += ((uint16_t)p[0] << 8) | (uint16_t)p[1];
    }

    const uint8_t *bp = (const uint8_t *)data;
    int remaining = len;
    while (remaining > 1) {
        sum += ((uint16_t)bp[0] << 8) | (uint16_t)bp[1];
        bp += 2;
        remaining -= 2;
    }
    if (remaining > 0) {
        /* RFC 1071: the trailing odd byte is the high byte of the last
         * 16-bit word (zero low byte). */
        sum += ((uint16_t)*bp) << 8;
    }

    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    /* Convert the big-endian checksum into the stored representation:
     * network byte order means the high byte goes to the first byte. */
    uint16_t csum_be = (uint16_t)(~sum);
    return (uint16_t)(((csum_be & 0xFF) << 8) | ((csum_be >> 8) & 0xFF));
}

/* ================================================================
 * Network Interfaces
 * ================================================================ */
#define MAX_NET_IF 8
static struct net_if net_ifs[MAX_NET_IF];
static int net_if_count = 0;

struct net_if *net_get_interface(int index) {
    if (index < 0 || index >= net_if_count) return NULL;
    return &net_ifs[index];
}

int net_get_interface_count(void) {
    return net_if_count;
}

/*
 * FIXED (v4.7.6): exact-match lookup for "is this address ours?".
 *
 * net_if_find_by_ip() falls back to "any UP interface", which is right for
 * choosing a *route* but catastrophic when answering ARP: any UP NIC would
 * reply for 8.8.8.8 (or any other address on the link), i.e. indiscriminate
 * ARP spoofing.  The REPLY path already used an exact check; the REQUEST
 * path now does too (audit v4.7.5 P1).
 */
static struct net_if *net_if_find_by_ip_exact(const uint8_t ip[4]) {
    for (int i = 0; i < net_if_count; i++) {
        if (memcmp(net_ifs[i].ip, ip, 4) == 0) return &net_ifs[i];
    }
    return NULL;
}

static struct net_if *net_if_find_by_ip(const uint8_t ip[4]) {
    int i;
    for (i = 0; i < net_if_count; i++) {
        if (memcmp(net_ifs[i].ip, ip, 4) == 0) {
            return &net_ifs[i];
        }
    }
    /* FIXED (v4.5.1): P2-IFACE-SEL — skip loopback when picking a
     * fallback interface, so broadcast/unicast to off-subnet hosts
     * (DHCP 255.255.255.255, DNS 8.8.8.8) go out a real NIC (eth0)
     * instead of being swallowed by loopback. */
    for (i = 0; i < net_if_count; i++) {
        if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev &&
            strcmp(net_ifs[i].name, "lo") != 0) {
            return &net_ifs[i];
        }
    }
    /* Fallback: any UP interface (loopback-only system). */
    for (i = 0; i < net_if_count; i++) {
        if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev) {
            return &net_ifs[i];
        }
    }
    return NULL;
}

/* ================================================================
 * Ethernet Layer
 * ================================================================ */
static int eth_send(struct net_device *netdev,
                    const uint8_t *dst_mac,
                    uint16_t ethertype,
                    const void *data, int len) {
    if (!netdev || !data || len <= 0) return -1;

    int total = (int)sizeof(struct eth_hdr) + len;
    if (total > netdev->mtu + 14) return -1;

    uint8_t *frame = (uint8_t *)kmalloc((size_t)total);
    if (!frame) return -1;

    struct eth_hdr *eth = (struct eth_hdr *)frame;
    memcpy(eth->dst_mac, dst_mac, 6);
    memcpy(eth->src_mac, netdev->mac, 6);
    eth->ethertype = htons(ethertype);

    memcpy(frame + sizeof(struct eth_hdr), data, (size_t)len);

    int ret = netdev_send(netdev, frame, total);
    kfree(frame);
    return ret;
}

static int eth_recv(struct net_device *netdev, void *buf, int max_len) {
    if (!netdev || !buf || max_len < (int)sizeof(struct eth_hdr)) return -1;
    return netdev_recv(netdev, buf, max_len);
}

/* ================================================================
 * ARP Cache
 * ================================================================ */
#define ARP_CACHE_SIZE 16

/* FIXED (v4.3.2): ARP-001 — get_uptime_ms() helper for time-based aging.
 * PIT timer runs at 100 Hz, so each tick = 10 ms. */
static inline uint64_t get_uptime_ms(void) {
    return perf_get_ticks() * 10;
}

struct arp_entry {
    uint8_t ip[4];
    uint8_t mac[6];
    int     age;
    int     valid;
    uint64_t age_ms;  /* FIXED (v4.3.2): ARP-001 — time-based aging */
};

static struct arp_entry arp_cache[ARP_CACHE_SIZE];
static int arp_age_counter = 0;
static spinlock_t arp_lock;  /* FIXED (v4.2.1): protect ARP cache (BUG-NET-M6) */

/*
 * FIXED (v4.2.5): BUG-ARP-TOCTOU — arp_cache_find now copies the MAC
 * address into the caller's buffer while holding arp_lock, instead of
 * returning a pointer to the internal cache entry after releasing the
 * lock.  This prevents a TOCTOU race where the entry could be evicted
 * or modified between the lookup and the caller's use of the pointer.
 * Returns 0 on success (MAC copied), -1 if not found.
 */
static int arp_cache_find(const uint8_t ip[4], uint8_t mac_out[6]) {
    int i;
    spin_lock(&arp_lock);
    for (i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && memcmp(arp_cache[i].ip, ip, 4) == 0) {
            arp_cache[i].age = ++arp_age_counter;
            arp_cache[i].age_ms = get_uptime_ms();  /* FIXED (v4.3.2): ARP-001 */
            memcpy(mac_out, arp_cache[i].mac, 6);
            spin_unlock(&arp_lock);
            return 0;
        }
    }
    spin_unlock(&arp_lock);
    return -1;
}

/*
 * FIXED (v4.2.9): BUG-ARP-POINTER — arp_cache_add no longer returns a
 * pointer to an internal cache entry after releasing the lock.  The
 * pointer was already unused by the caller, but the signature invited
 * use-after-free bugs.  Changed to void return.
 */
static void arp_cache_add(const uint8_t ip[4],
                                        const uint8_t mac[6]) {
    /* Find an empty or oldest entry */
    int target = 0;
    int oldest_age = arp_cache[0].age;
    int i;

    /* FIXED (v4.2.1): Protect with arp_lock (BUG-NET-M6) */
    spin_lock(&arp_lock);
    for (i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!arp_cache[i].valid) {
            target = i;
            break;
        }
        if (arp_cache[i].age < oldest_age) {
            oldest_age = arp_cache[i].age;
            target = i;
        }
    }

    memcpy(arp_cache[target].ip, ip, 4);
    memcpy(arp_cache[target].mac, mac, 6);
    arp_cache[target].age = ++arp_age_counter;
    arp_cache[target].age_ms = get_uptime_ms();  /* FIXED (v4.3.2): ARP-001 */
    arp_cache[target].valid = 1;
    spin_unlock(&arp_lock);
}

/*
 * FIXED (v4.1.8): Age out ARP cache entries that haven't been refreshed.
 * Entries older than ARP_CACHE_AGE_THRESHOLD are invalidated.
 * (H-20: ARP cache no aging, stale MACs persist forever)
 *
 * FIXED (v4.3.2): ARP-001 — Time-based ARP cache aging.
 * Entries older than ARP_ENTRY_TIMEOUT_MS (10 minutes) are removed.
 * Called from net_poll() on each poll cycle.
 */
#define ARP_CACHE_AGE_THRESHOLD 300  /* ~5 minutes at 1 poll/sec */
#define ARP_ENTRY_TIMEOUT_MS 600000  /* FIXED (v4.3.2): ARP-001 — 10 minutes */

static void arp_cache_age(void) {
    int i;
    uint64_t now = get_uptime_ms();
    /* FIXED (v4.2.1): Protect with arp_lock (BUG-NET-M6) */
    spin_lock(&arp_lock);
    for (i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && arp_cache[i].age_ms &&
            (now - arp_cache[i].age_ms) > ARP_ENTRY_TIMEOUT_MS) {
            log_printf(LOG_LEVEL_DEBUG, "arp: aging entry %d.%d.%d.%d\n",
                       arp_cache[i].ip[0], arp_cache[i].ip[1],
                       arp_cache[i].ip[2], arp_cache[i].ip[3]);
            memset(&arp_cache[i], 0, sizeof(arp_cache[i]));
        }
    }
    spin_unlock(&arp_lock);
}

/* ================================================================
 * Pending-packet queue for unresolved next hops (P2-ARP-PENDING)
 *
 * FIXED (v4.5.2): When ipv4_send_raw() cannot resolve the destination
 * MAC it used to drop the packet outright, so the first unicast to any
 * host (a DNS query, a TCP SYN) was always lost while arp_lookup()
 * asynchronously broadcast the request.  Instead, hold the built IP
 * packet here and resend it from arp_handle_packet() the moment the
 * reply caches the mapping.
 * ================================================================ */
#define ARP_PEND_MAX         16
#define ARP_PEND_MAX_LEN     1600          /* one MTU-sized Ethernet payload */
#define ARP_PEND_TIMEOUT_MS  5000          /* drop if unresolved for 5 s */

struct arp_pending {
    int                in_use;
    uint8_t            dst_ip[4];
    struct net_device *netdev;
    uint16_t           len;
    uint8_t           *data;       /* built IPv4 packet (no Ethernet header) */
    uint64_t           queued_ms;
};
static struct arp_pending arp_pending[ARP_PEND_MAX];
static spinlock_t arp_pend_lock;

static void arp_pending_add(struct net_device *netdev, const uint8_t ip[4],
                            const uint8_t *pkt, uint16_t len) {
    if (!netdev || !pkt || len == 0 || len > ARP_PEND_MAX_LEN) return;

    uint8_t *copy = (uint8_t *)kmalloc(len);
    if (!copy) return;
    memcpy(copy, pkt, len);

    spin_lock(&arp_pend_lock);
    for (int i = 0; i < ARP_PEND_MAX; i++) {
        if (!arp_pending[i].in_use) {
            arp_pending[i].in_use = 1;
            memcpy(arp_pending[i].dst_ip, ip, 4);
            arp_pending[i].netdev = netdev;
            arp_pending[i].len = len;
            arp_pending[i].data = copy;
            arp_pending[i].queued_ms = get_uptime_ms();
            spin_unlock(&arp_pend_lock);
            return;
        }
    }
    spin_unlock(&arp_pend_lock);
    kfree(copy);
    log_printf(LOG_LEVEL_WARN,
               "arp: pending queue full, dropping packet to %d.%d.%d.%d\n",
               ip[0], ip[1], ip[2], ip[3]);
}

/* Resend every packet queued for this IP once its MAC is known. */
static void arp_pending_flush(const uint8_t ip[4], const uint8_t mac[6]) {
    for (int i = 0; i < ARP_PEND_MAX; i++) {
        struct net_device *nd = NULL;
        uint8_t *data = NULL;
        uint16_t len = 0;

        spin_lock(&arp_pend_lock);
        struct arp_pending *p = &arp_pending[i];
        if (p->in_use && memcmp(p->dst_ip, ip, 4) == 0) {
            nd = p->netdev;
            data = p->data;
            len = p->len;
            memset(p, 0, sizeof(*p));   /* detach: slot freed before send */
        }
        spin_unlock(&arp_pend_lock);

        if (nd && data) {
            eth_send(nd, mac, ETH_IPV4, data, len);
            kfree(data);
        }
    }
}

/* Drop packets that never resolved (called from arp_cache_age()). */
static void arp_pending_age(void) {
    uint64_t now = get_uptime_ms();
    spin_lock(&arp_pend_lock);
    for (int i = 0; i < ARP_PEND_MAX; i++) {
        struct arp_pending *p = &arp_pending[i];
        if (p->in_use && (now - p->queued_ms) > ARP_PEND_TIMEOUT_MS) {
            kfree(p->data);
            memset(p, 0, sizeof(*p));
        }
    }
    spin_unlock(&arp_pend_lock);
}

/* ================================================================
 * Outstanding ARP requests (anti-poisoning bookkeeping)
 *
 * FIXED (v4.6.0): RPT-§11.4 — the reply path used to accept ANY ARP reply
 * and overwrite the cache with attacker-supplied (spa, sha), so a single
 * gratuitous ARP frame let an on-link attacker MITM every IPv4 flow.
 * A reply is now accepted only when it answers a request this host
 * actually broadcast (recorded here), targets one of our addresses, and
 * does not contradict an existing valid mapping.
 * ================================================================ */
#define ARP_OUTSTANDING_MAX 16
#define ARP_OUTSTANDING_TTL_MS 5000   /* matches ARP_PEND_TIMEOUT_MS */

struct arp_outstanding_req {
    int      in_use;
    uint8_t  ip[4];
    uint64_t sent_ms;
};
static struct arp_outstanding_req arp_outstanding[ARP_OUTSTANDING_MAX];

static void arp_outstanding_add(const uint8_t ip[4]) {
    spin_lock(&arp_lock);
    int free_slot = -1;
    for (int i = 0; i < ARP_OUTSTANDING_MAX; i++) {
        if (arp_outstanding[i].in_use &&
            memcmp(arp_outstanding[i].ip, ip, 4) == 0) {
            arp_outstanding[i].sent_ms = get_uptime_ms();
            spin_unlock(&arp_lock);
            return;
        }
        if (!arp_outstanding[i].in_use && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) {
        /* Reuse the oldest entry: dropping a pending record only costs a
         * retransmitted request, never correctness. */
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < ARP_OUTSTANDING_MAX; i++) {
            if (arp_outstanding[i].sent_ms < oldest) {
                oldest = arp_outstanding[i].sent_ms;
                free_slot = i;
            }
        }
    }
    if (free_slot >= 0) {
        arp_outstanding[free_slot].in_use = 1;
        memcpy(arp_outstanding[free_slot].ip, ip, 4);
        arp_outstanding[free_slot].sent_ms = get_uptime_ms();
    }
    spin_unlock(&arp_lock);
}

/* Was a request for this IP broadcast recently?  Consumes the record. */
static int arp_outstanding_claim(const uint8_t ip[4]) {
    uint64_t now = get_uptime_ms();
    int found = 0;
    spin_lock(&arp_lock);
    for (int i = 0; i < ARP_OUTSTANDING_MAX; i++) {
        if (arp_outstanding[i].in_use &&
            memcmp(arp_outstanding[i].ip, ip, 4) == 0) {
            if (now - arp_outstanding[i].sent_ms <= ARP_OUTSTANDING_TTL_MS) {
                found = 1;
            }
            arp_outstanding[i].in_use = 0;
            break;
        }
    }
    spin_unlock(&arp_lock);
    return found;
}

/* Does the cache already hold a DIFFERENT mapping for this IP? */
static int arp_cache_conflicts(const uint8_t ip[4], const uint8_t mac[6]) {
    int conflict = 0;
    spin_lock(&arp_lock);
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && memcmp(arp_cache[i].ip, ip, 4) == 0) {
            if (memcmp(arp_cache[i].mac, mac, 6) != 0) conflict = 1;
            break;
        }
    }
    spin_unlock(&arp_lock);
    return conflict;
}

/* Is this IPv4 address one of our interface addresses? */
static struct net_if *arp_iface_for_ip(const uint8_t ip[4]) {
    for (int i = 0; i < net_if_count; i++) {
        if (net_ifs[i].netdev && memcmp(net_ifs[i].ip, ip, 4) == 0) {
            return &net_ifs[i];
        }
    }
    return NULL;
}

/* Reject bogus / non-unicast sender addresses before touching the cache. */
static int arp_sender_ip_valid(const uint8_t ip[4]) {
    if (ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0) return 0;
    if (ip[0] == 255 && ip[1] == 255 && ip[2] == 255 && ip[3] == 255) return 0;
    if (ip[0] == 127) return 0;                 /* loopback */
    if ((ip[0] & 0xF0) == 0xE0) return 0;       /* multicast 224/4 */
    if (ip[0] >= 240) return 0;                 /* class E / reserved */
    if (arp_iface_for_ip(ip)) return 0;         /* our own address */
    return 1;
}

static void arp_send_request(struct net_if *iface, const uint8_t target_ip[4]) {
    uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
    uint8_t broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    /* FIXED (v4.6.0): RPT-§11.4 — remember what we asked for so replies
     * can be matched against real requests. */
    arp_outstanding_add(target_ip);
    struct eth_hdr *eth = (struct eth_hdr *)packet;
    memcpy(eth->dst_mac, broadcast_mac, 6);
    memcpy(eth->src_mac, iface->mac, 6);
    eth->ethertype = htons(ETH_ARP);

    struct arp_hdr *arp = (struct arp_hdr *)(packet + sizeof(struct eth_hdr));
    arp->htype = htons(ARP_HTYPE_ETH);
    arp->ptype = htons(ETH_IPV4);
    arp->hlen = 6;
    arp->plen = 4;
    arp->oper = htons(ARP_REQUEST);
    memcpy(arp->sha, iface->mac, 6);
    memcpy(arp->spa, iface->ip, 4);
    memset(arp->tha, 0, 6);
    memcpy(arp->tpa, target_ip, 4);

    netdev_send(iface->netdev, packet, sizeof(packet));
}

int arp_lookup(const uint8_t ip[4], uint8_t mac_out[6]) {
    /* FIXED (v4.2.5): BUG-ARP-TOCTOU — arp_cache_find now copies the MAC
     * atomically while holding arp_lock, eliminating the TOCTOU race. */
    if (arp_cache_find(ip, mac_out) == 0) {
        return 0;
    }

    /* Send ARP request on all UP interfaces */
    int i;
    for (i = 0; i < net_if_count; i++) {
        if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev) {
            arp_send_request(&net_ifs[i], ip);
        }
    }

    return -1;
}

static void arp_handle_packet(const uint8_t *data, int len) {
    if (len < (int)sizeof(struct arp_hdr)) return;

    const struct arp_hdr *arp = (const struct arp_hdr *)data;

    if (ntohs(arp->htype) != ARP_HTYPE_ETH) return;
    if (ntohs(arp->ptype) != ETH_IPV4) return;
    if (arp->hlen != 6 || arp->plen != 4) return;

    uint16_t oper = ntohs(arp->oper);

    if (oper == ARP_REQUEST) {
        /* Check if this ARP request is for one of our IPs (exact match) */
        struct net_if *iface = net_if_find_by_ip_exact(arp->tpa);
        if (!iface || !iface->netdev) return;

        /* Send ARP reply */
        uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];

        struct eth_hdr *eth = (struct eth_hdr *)packet;
        memcpy(eth->dst_mac, arp->sha, 6);
        memcpy(eth->src_mac, iface->mac, 6);
        eth->ethertype = htons(ETH_ARP);

        struct arp_hdr *reply = (struct arp_hdr *)(packet + sizeof(struct eth_hdr));
        reply->htype = htons(ARP_HTYPE_ETH);
        reply->ptype = htons(ETH_IPV4);
        reply->hlen = 6;
        reply->plen = 4;
        reply->oper = htons(ARP_REPLY);
        memcpy(reply->sha, iface->mac, 6);
        memcpy(reply->spa, iface->ip, 4);
        memcpy(reply->tha, arp->sha, 6);
        memcpy(reply->tpa, arp->spa, 4);

        netdev_send(iface->netdev, packet, sizeof(packet));
    } else if (oper == ARP_REPLY) {
        /*
         * FIXED (v4.6.0): RPT-§11.4 — validate the reply before it can
         * influence the cache (see the outstanding-request block above):
         *  - the reply must target one of our own IPv4 addresses and our
         *    hardware address;
         *  - the sender IP must be a plausible non-local unicast address;
         *  - it must answer a request we broadcast recently, unless it
         *    merely refreshes an already-trusted identical mapping;
         *  - it must not contradict a different cached mapping.
         * Unsolicited/gratuitous replies that would install a NEW mapping
         * are dropped, so an on-link attacker can no longer poison the
         * cache (and MITM every IPv4 flow) with a single ARP frame.
         */
        struct net_if *iface = arp_iface_for_ip(arp->tpa);
        if (!iface || memcmp(arp->tha, iface->mac, 6) != 0) return;
        if (!arp_sender_ip_valid(arp->spa)) return;
        if (arp_cache_conflicts(arp->spa, arp->sha)) {
            log_printf(LOG_LEVEL_WARN,
                       "arp: ignoring conflicting reply for %d.%d.%d.%d\n",
                       arp->spa[0], arp->spa[1], arp->spa[2], arp->spa[3]);
            return;
        }
        if (!arp_outstanding_claim(arp->spa)) {
            uint8_t cached[6];
            if (arp_cache_find(arp->spa, cached) != 0) {
                log_printf(LOG_LEVEL_DEBUG,
                           "arp: ignoring unsolicited reply for %d.%d.%d.%d\n",
                           arp->spa[0], arp->spa[1], arp->spa[2], arp->spa[3]);
                return;
            }
            if (memcmp(cached, arp->sha, 6) != 0) return;
        }
        /* Cache the (validated) mapping */
        arp_cache_add(arp->spa, arp->sha);
        /* FIXED (v4.5.2): P2-ARP-PENDING — deliver any packets that were
         * queued while this mapping was unresolved. */
        arp_pending_flush(arp->spa, arp->sha);
    }
}

/* ================================================================
 * IPv4 Layer
 * ================================================================ */
/*
 * FIXED (v4.1.8): Use atomic increment for IP ID to prevent
 * duplicate IDs in SMP environments.  (L-12: IP ID非原子递增)
 */
static uint16_t ip_id_counter = 0;

static inline uint16_t ip_id_atomic_inc(void) {
    /* Atomic fetch-and-increment for SMP safety.  (L-12) */
    return (uint16_t)__atomic_fetch_add(&ip_id_counter, 1, __ATOMIC_RELAXED);
}

int ip_send(const uint8_t dst_ip[4], uint8_t protocol,
            const void *data, uint16_t len) {
    if (!data && len > 0) return -1;

    /* FIXED (v4.3.7): BUG-3C — Skip ARP and use loopback for 127.0.0.0/8.
     * Loopback addresses don't need ARP resolution; the packet stays
     * local.  Without this check, arp_lookup() would broadcast an ARP
     * request for 127.0.0.1 on the physical network, which is wrong. */
    int is_loopback = (dst_ip[0] == 127);

    struct net_if *iface = NULL;
    if (is_loopback) {
        /* Find the loopback interface (name "lo") */
        int i;
        for (i = 0; i < net_if_count; i++) {
            if (net_ifs[i].ip[0] == 127 && net_ifs[i].ip[1] == 0 &&
                net_ifs[i].ip[2] == 0 && net_ifs[i].ip[3] == 1) {
                iface = &net_ifs[i];
                break;
            }
        }
    }
    if (!iface) {
        iface = net_if_find_by_ip(dst_ip);
    }
    if (!iface) {
        /* Use first available interface */
        if (net_if_count > 0) {
            iface = &net_ifs[0];
        } else {
            return -1;
        }
    }
    if (!iface->netdev) return -1;

    /*
     * FIXED (v4.11.0): P2-65 — an oversized upper-layer payload used to be
     * silently truncated here while the caller (e.g. the ICMP echo responder
     * or udp_send()) had already computed its checksum over the full-length
     * data, so the receiver was guaranteed a checksum failure.  Reject it
     * with EMSGSIZE instead; callers that can legally shrink their payload
     * (ICMP echo reply) do it themselves and recompute the checksum.
     */
    if (len > (uint16_t)(65535 - sizeof(struct ipv4_hdr))) {
        return -EMSGSIZE;
    }
    int total = (int)(sizeof(struct ipv4_hdr) + len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct ipv4_hdr *ip = (struct ipv4_hdr *)packet;
    ip->version_ihl = 0x45; /* Version 4, IHL = 5 (20 bytes) */
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)total);
    ip->id = htons(ip_id_atomic_inc());
    ip->flags_frag = 0;
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    memcpy(ip->src_ip, iface->ip, 4);
    memcpy(ip->dst_ip, dst_ip, 4);

    ip->checksum = ip_checksum(ip, (int)sizeof(struct ipv4_hdr));

    memcpy(packet + sizeof(struct ipv4_hdr), data, len);

    /* FIXED (v4.3.4): IPV4-001 — Use fragmentation when packet exceeds MTU */
    int ret = ipv4_fragment_and_send(iface, packet, (uint16_t)total, dst_ip, protocol);
    kfree(packet);
    return ret;
}

/* FIXED (v4.5.1): P2-DHCP-SRCIP — send an IPv4 packet with an explicit
 * source IP (DHCP DISCOVER must use 0.0.0.0, not the configured 10.0.2.15). */
int ip_send_src(const uint8_t src_ip[4], const uint8_t dst_ip[4],
                uint8_t protocol, const void *data, uint16_t len) {
    if (!data && len > 0) return -1;

    struct net_if *iface = net_if_find_by_ip(dst_ip);
    if (!iface) {
        if (net_if_count > 0) iface = &net_ifs[0];
        else return -1;
    }
    if (!iface->netdev) return -1;

    /* FIXED (v4.11.0): P2-65 — same oversize rule as ip_send(): reject,
     * never silently truncate (the checksum was computed on full length). */
    if (len > (uint16_t)(65535 - sizeof(struct ipv4_hdr))) {
        return -EMSGSIZE;
    }
    int total = (int)(sizeof(struct ipv4_hdr) + len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct ipv4_hdr *ip = (struct ipv4_hdr *)packet;
    ip->version_ihl = 0x45;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)total);
    ip->id = htons(ip_id_atomic_inc());
    ip->flags_frag = 0;
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    memcpy(ip->src_ip, src_ip, 4);
    memcpy(ip->dst_ip, dst_ip, 4);

    ip->checksum = ip_checksum(ip, (int)sizeof(struct ipv4_hdr));
    memcpy(packet + sizeof(struct ipv4_hdr), data, len);

    int ret = ipv4_fragment_and_send(iface, packet, (uint16_t)total, dst_ip, protocol);
    kfree(packet);
    return ret;
}

static void ip_handle_packet(struct net_device *netdev,
                              const uint8_t *data, int len) {
    if (len < (int)sizeof(struct ipv4_hdr)) return;

    const struct ipv4_hdr *ip = (const struct ipv4_hdr *)data;
    int ihl = (ip->version_ihl & 0x0F) * 4;
    if (ihl < (int)sizeof(struct ipv4_hdr) || ihl > len) return;

    uint16_t total_len = ntohs(ip->total_len);
    if (total_len < (uint16_t)ihl || total_len > (uint16_t)len) return;

    /* Verify checksum */
    uint16_t csum = ip_checksum(ip, ihl);
    if (csum != 0 && csum != 0xFFFF) return;

    /* Check if packet is for us */
    int i;
    int for_us = 0;
    /*
     * FIXED (v4.5.1): P2-IP-BROADCAST — accept limited broadcasts.
     * DHCP replies (OFFER/ACK) are sent to 255.255.255.255 while the
     * client still has no address, so the old exact-match-on-interface-IP
     * test dropped every DHCP reply (RX worked, DHCP still never
     * completed).  Broadcasts are for us, and so are frames addressed to
     * the interface's own subnet broadcast (derived from netmask).
     */
    if (ip->dst_ip[0] == 255 && ip->dst_ip[1] == 255 &&
        ip->dst_ip[2] == 255 && ip->dst_ip[3] == 255) {
        for_us = 1;
    }
    for (i = 0; !for_us && i < net_if_count; i++) {
        if (memcmp(net_ifs[i].ip, ip->dst_ip, 4) == 0) {
            for_us = 1;
            break;
        }
        uint8_t bcast[4];
        for (int b = 0; b < 4; b++) {
            bcast[b] = (uint8_t)(net_ifs[i].ip[b] | ~net_ifs[i].netmask[b]);
        }
        if (net_ifs[i].netmask[0] != 0 || net_ifs[i].netmask[1] != 0 ||
            net_ifs[i].netmask[2] != 0 || net_ifs[i].netmask[3] != 0) {
            if (memcmp(bcast, ip->dst_ip, 4) == 0) {
                for_us = 1;
                break;
            }
        }
    }
    if (!for_us) return;

    /* FIXED (v4.3.4): IPV4-001 — Check for fragments and reassemble */
    {
        uint16_t frag_off = ntohs(ip->flags_frag);
        uint8_t is_frag = (uint8_t)((frag_off & 0x3FFF) != 0);  /* MF=1 or offset>0 */
        if (is_frag) {
            /*
             * FIXED (v4.6.0): RPT-§11.4 — the old dispatch path passed the
             * frame length to the reassembler and then re-interpreted the
             * reassembled buffer as an IPv4 header (which it is not), so
             * no fragmented datagram could ever be delivered.  Feed the
             * reassembler the real IP total length and IHL, and dispatch
             * with the protocol/src/dst/length it hands back.
             */
            uint8_t *reasm_payload = NULL;
            uint16_t reasm_len = 0;
            uint8_t r_src[4], r_dst[4];
            uint8_t r_proto = 0;
            int rc = ipv4_reassemble((struct ipv4_hdr *)ip, total_len, ihl,
                                     &reasm_payload, &reasm_len,
                                     r_src, r_dst, &r_proto);
            if (rc == -EAGAIN) {
                /* Fragment accepted, waiting for more */
                return;
            }
            if (rc != 0 || !reasm_payload) {
                /* Reassembly failed or a malformed/overlapping fragment */
                return;
            }
            switch (r_proto) {
            case IP_PROTO_ICMP:
                icmp_handle_packet(netdev, r_src, reasm_payload, (int)reasm_len);
                break;
            case IP_PROTO_UDP:
                udp_handle_packet(r_src, r_dst, reasm_payload, (int)reasm_len);
                break;
            case IP_PROTO_TCP:
                tcp_handle_packet(r_src, r_dst, reasm_payload, (int)reasm_len);
                break;
            default:
                break;
            }
            kfree(reasm_payload);
            return;
        }
    }

    const uint8_t *payload = data + ihl;
    int payload_len = (int)total_len - ihl;

    switch (ip->protocol) {
    case IP_PROTO_ICMP:
        icmp_handle_packet(netdev, ip->src_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        udp_handle_packet(ip->src_ip, ip->dst_ip, payload, payload_len);
        break;
    case IP_PROTO_TCP:
        tcp_handle_packet(ip->src_ip, ip->dst_ip, payload, payload_len);
        break;
    default:
        break;
    }
}

/* ================================================================
 * ICMP Layer
 * ================================================================ */
/* FIXED (v4.3.7): BUG-3D — ICMP echo reply counter for statistics */
static uint32_t icmp_echo_reply_count = 0;
/* FIXED (v4.5.1): P2-PING — received echo replies (remote answered OUR ping) */
static uint32_t icmp_echo_reply_recv_count = 0;

uint32_t net_icmp_echo_reply_count(void) {
    return icmp_echo_reply_count;
}

uint32_t net_icmp_echo_reply_recv_count(void) {
    return icmp_echo_reply_recv_count;
}

/* FIXED (v4.5.1): P2-PING — send an ICMP Echo Request (ping).
 * The payload carries a "PING" tag plus the sequence number; the reply
 * counter (net_icmp_echo_reply_count) lets the caller detect the
 * answer. */
#define ICMP_PING_PAYLOAD "AURORAPING"
static uint16_t icmp_ping_seq_counter = 0;

int icmp_ping_send(const uint8_t dst_ip[4], uint16_t *seq_out) {
    if (!dst_ip) return -1;

    uint16_t seq = ++icmp_ping_seq_counter;
    if (seq == 0) seq = ++icmp_ping_seq_counter;
    if (seq_out) *seq_out = seq;

    int payload_len = (int)sizeof(ICMP_PING_PAYLOAD) + 2; /* tag + seq */
    int total = (int)sizeof(struct icmp_hdr) + payload_len;

    uint8_t *pkt = (uint8_t *)kmalloc((size_t)total);
    if (!pkt) return -1;
    memset(pkt, 0, (size_t)total);

    struct icmp_hdr *icmp = (struct icmp_hdr *)pkt;
    icmp->type = ICMP_ECHO_REQUEST;
    icmp->code = 0;
    memcpy(pkt + sizeof(struct icmp_hdr), ICMP_PING_PAYLOAD,
           sizeof(ICMP_PING_PAYLOAD) - 1);
    pkt[sizeof(struct icmp_hdr) + sizeof(ICMP_PING_PAYLOAD) - 1] = (uint8_t)(seq >> 8);
    pkt[sizeof(struct icmp_hdr) + sizeof(ICMP_PING_PAYLOAD)] = (uint8_t)(seq & 0xFF);
    icmp->checksum = 0;
    icmp->checksum = checksum_calc(pkt, total);

    int ret = ip_send(dst_ip, IP_PROTO_ICMP, pkt, (uint16_t)total);
    kfree(pkt);
    return ret;
}

static void icmp_handle_packet(struct net_device *netdev,
                                const uint8_t src_ip[4],
                                const uint8_t *data, int len) {
    (void)netdev;
    if (len < (int)sizeof(struct icmp_hdr)) return;

    const struct icmp_hdr *icmp = (const struct icmp_hdr *)data;

    /* Verify checksum */
    uint16_t csum = checksum_calc(data, len);
    if (csum != 0 && csum != 0xFFFF) return;

    if (icmp->type == ICMP_ECHO_REQUEST && icmp->code == 0) {
        /* Send echo reply */
        /* FIXED (v4.3.7): BUG-3D — Track ICMP echo reply count */
        icmp_echo_reply_count++;
        /*
         * FIXED (v4.11.0): P2-65 — an echo reply can only be as large as
         * the largest legal IPv4 payload.  Truncate here (and restart the
         * checksum over the truncated copy) instead of handing ip_send()
         * a length it must silently cut while the checksum still covers
         * the untruncated data.
         */
        int reply_len = len;
        if (reply_len > IPV4_MAX_PAYLOAD) reply_len = IPV4_MAX_PAYLOAD;
        uint8_t *reply = (uint8_t *)kmalloc((size_t)reply_len);
        if (!reply) return;

        memcpy(reply, data, (size_t)reply_len);

        struct icmp_hdr *reply_icmp = (struct icmp_hdr *)reply;
        reply_icmp->type = ICMP_ECHO_REPLY;
        reply_icmp->code = 0;
        reply_icmp->checksum = 0;
        reply_icmp->checksum = checksum_calc(reply, reply_len);

        ip_send(src_ip, IP_PROTO_ICMP, reply, (uint16_t)reply_len);
        kfree(reply);
    } else if (icmp->type == ICMP_ECHO_REPLY && icmp->code == 0) {
        /* FIXED (v4.5.1): P2-PING — a remote host answered our echo
         * request: count it so the ping command can detect the reply. */
        icmp_echo_reply_recv_count++;
    }
}

/* ================================================================
 * UDP Layer
 * ================================================================ */
#define MAX_UDP_SOCKETS 16
#define UDP_RX_QUEUE_SIZE 8   /* FIXED (v4.2.2): circular packet queue */
#define UDP_RX_BUF_SIZE 2048

/* FIXED (v4.2.2): Per-packet structure for circular queue.
 * Each slot holds one received UDP datagram with source address. */
struct udp_pkt {
    /* FIXED (v4.13.0): AUDIT-P2-28 — a datagram larger than the old fixed
     * 2048-byte slot was silently truncated on receipt.  Each queued
     * datagram now owns an exact-size heap buffer (up to the UDP maximum). */
    uint8_t *data;
    int      len;
    uint8_t  src_ip[4];
    uint16_t src_port;
    int      valid;
};

struct udp_socket {
    uint16_t local_port;
    int      in_use;
    /* FIXED (v4.2.2): Circular packet queue replaces single rx_buf.
     * rx_head = next to dequeue, rx_tail = next to enqueue,
     * rx_count = number of packets waiting. */
    struct udp_pkt rx_queue[UDP_RX_QUEUE_SIZE];
    int      rx_head;
    int      rx_tail;
    int      rx_count;
    /* FIXED (v4.5.1): P1-SOCKOPT — per-socket options (real SO_* storage;
     * setsockopt()/getsockopt() read/write these instead of blindly
     * accepting everything). */
    int      so_reuseaddr;
    int      so_keepalive;
    int      so_sndbuf;
    int      so_rcvbuf;
    int      so_error;
};

static struct udp_socket udp_sockets[MAX_UDP_SOCKETS];
static spinlock_t udp_lock;

/* FIXED (v4.5.1): P1-SOCKOPT / P1-UDP-REGISTRY — UDP sockets were never
 * registered in udp_sockets[], so udp_handle_packet()/udp_recvfrom()
 * could never match a bound port (every recvfrom returned "no data").
 * socket() now allocates a slot; the slot index is stored in the fd
 * table entry (bits 32+, see UDP_SOCKET_* in syscall.c) so per-socket
 * options have a stable home. */
int udp_socket_create(void) {
    spin_lock(&udp_lock);
    for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (!udp_sockets[i].in_use) {
            memset(&udp_sockets[i], 0, sizeof(udp_sockets[i]));
            udp_sockets[i].in_use = 1;
            udp_sockets[i].so_sndbuf = 65536;
            udp_sockets[i].so_rcvbuf = 65536;
            spin_unlock(&udp_lock);
            return i;
        }
    }
    spin_unlock(&udp_lock);
    return -1;
}

void udp_socket_close(int slot) {
    if (slot < 0 || slot >= MAX_UDP_SOCKETS) return;
    spin_lock(&udp_lock);
    if (udp_sockets[slot].in_use) {
        /* FIXED (v4.13.0): AUDIT-P2-28 — free queued datagram buffers. */
        for (int i = 0; i < UDP_RX_QUEUE_SIZE; i++) {
            if (udp_sockets[slot].rx_queue[i].data)
                kfree(udp_sockets[slot].rx_queue[i].data);
        }
        memset(&udp_sockets[slot], 0, sizeof(udp_sockets[slot]));
    }
    spin_unlock(&udp_lock);
}

/* FIXED (v4.5.1): P1-UDP-BIND — record the bound port in the registry
 * entry so packet delivery can match it.
 *
 * FIXED (v4.11.0): P2-59 — reject a second binding on a port already owned
 * by another live UDP socket (EADDRINUSE is what the syscall layer reports
 * for a negative return).  Before this, both sockets "owned" the port while
 * udp_handle_packet() delivered every datagram to the first one only, so
 * the second socket was silently deaf for its whole lifetime.  The caller
 * may also call the function again with a different port (DNS picks the
 * first free ephemeral port that way).  Returns 0 on success, -1 on an
 * invalid slot / dead socket / conflicting bind. */
int udp_socket_bind(int slot, uint16_t port) {
    if (slot < 0 || slot >= MAX_UDP_SOCKETS) return -1;
    spin_lock(&udp_lock);
    if (!udp_sockets[slot].in_use) {
        spin_unlock(&udp_lock);
        return -1;
    }
    /* Port 0 means "no port yet" (bind(0) requests kernel assignment, which
     * this stack models as leaving the socket unbound).  It can never
     * conflict with a real port. */
    if (port != 0) {
        for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
            if (i != slot && udp_sockets[i].in_use &&
                udp_sockets[i].local_port == port) {
                spin_unlock(&udp_lock);
                return -1;
            }
        }
    }
    udp_sockets[slot].local_port = port;
    spin_unlock(&udp_lock);
    return 0;
}

int udp_setopt(int slot, int optname, int val) {
    if (slot < 0 || slot >= MAX_UDP_SOCKETS) return -1;
    spin_lock(&udp_lock);
    if (!udp_sockets[slot].in_use) { spin_unlock(&udp_lock); return -1; }
    struct udp_socket *s = &udp_sockets[slot];
    switch (optname) {
        case 2:  s->so_reuseaddr = (val != 0); break;   /* SO_REUSEADDR */
        case 9:  s->so_keepalive = (val != 0); break;   /* SO_KEEPALIVE */
        case 7:  if (val > 0) s->so_sndbuf = val; break;/* SO_SNDBUF */
        case 8:  if (val > 0) s->so_rcvbuf = val; break;/* SO_RCVBUF */
        default: spin_unlock(&udp_lock); return -2;      /* ENOPROTOOPT */
    }
    spin_unlock(&udp_lock);
    return 0;
}

int udp_getopt(int slot, int optname, int *val) {
    if (!val || slot < 0 || slot >= MAX_UDP_SOCKETS) return -1;
    spin_lock(&udp_lock);
    if (!udp_sockets[slot].in_use) { spin_unlock(&udp_lock); return -1; }
    struct udp_socket *s = &udp_sockets[slot];
    int v = 0;
    switch (optname) {
        case 2:  v = s->so_reuseaddr; break;   /* SO_REUSEADDR */
        case 9:  v = s->so_keepalive; break;   /* SO_KEEPALIVE */
        case 7:  v = s->so_sndbuf; break;      /* SO_SNDBUF */
        case 8:  v = s->so_rcvbuf; break;      /* SO_RCVBUF */
        case 4:  v = s->so_error; s->so_error = 0; break; /* SO_ERROR */
        default: spin_unlock(&udp_lock); return -2;       /* ENOPROTOOPT */
    }
    spin_unlock(&udp_lock);
    *val = v;
    return 0;
}

/* FIXED (v4.11.0): §6.B — enforce SO_SNDBUF for a UDP socket identified by
 * its bound source port (an unbound send has no socket to apply the option
 * to and passes through).  Caller must not hold udp_lock. */
static int udp_sndbuf_allows(uint16_t src_port, int len) {
    int allowed = 1;
    spin_lock(&udp_lock);
    for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (udp_sockets[i].in_use && udp_sockets[i].local_port == src_port &&
            udp_sockets[i].so_sndbuf > 0) {
            if (len > udp_sockets[i].so_sndbuf) allowed = 0;
            break;
        }
    }
    spin_unlock(&udp_lock);
    return allowed;
}

int udp_send(uint16_t src_port, const uint8_t dst_ip[4],
             uint16_t dst_port, const void *data, uint16_t len) {
    struct net_if *iface = net_if_find_by_ip(dst_ip);
    if (!iface || !iface->netdev) return -1;

    /* FIXED (v4.11.0): §6.B — SO_SNDBUF is a real limit, not a stored value. */
    if (!udp_sndbuf_allows(src_port, (int)len)) return -EMSGSIZE;

    int total = (int)(sizeof(struct udp_hdr) + len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct udp_hdr *udp = (struct udp_hdr *)packet;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)total);
    udp->checksum = 0;

    memcpy(packet + sizeof(struct udp_hdr), data, len);

    udp->checksum = tcp_udp_checksum(iface->ip, dst_ip, IP_PROTO_UDP,
                                      packet, total);

    int ret = ip_send(dst_ip, IP_PROTO_UDP, packet, (uint16_t)total);
    kfree(packet);
    return ret;
}

/* FIXED (v4.5.1): P2-DHCP-SRCIP — UDP send with an explicit source IP
 * (DHCP DISCOVER must source from 0.0.0.0 before the lease is bound). */
int udp_send_src(const uint8_t src_ip[4], uint16_t src_port,
                 const uint8_t dst_ip[4], uint16_t dst_port,
                 const void *data, uint16_t len) {
    /* FIXED (v4.11.0): §6.B — SO_SNDBUF applies to explicit-source sends too. */
    if (!udp_sndbuf_allows(src_port, (int)len)) return -EMSGSIZE;
    int total = (int)(sizeof(struct udp_hdr) + len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct udp_hdr *udp = (struct udp_hdr *)packet;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)total);
    udp->checksum = 0;
    memcpy(packet + sizeof(struct udp_hdr), data, len);
    udp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_UDP, packet, total);

    int ret = ip_send_src(src_ip, dst_ip, IP_PROTO_UDP, packet, (uint16_t)total);
    kfree(packet);
    return ret;
}

static void udp_handle_packet(const uint8_t src_ip[4],
                               const uint8_t dst_ip[4],
                               const uint8_t *data, int len) {
    if (len < (int)sizeof(struct udp_hdr)) return;

    const struct udp_hdr *udp = (const struct udp_hdr *)data;

    /*
     * FIXED (v4.6.0): RPT-§11.4 — honor the UDP length field.
     *
     * An Ethernet frame carrying a short UDP datagram is padded to the
     * 60-byte minimum, and the IPv4 total length only covers the real
     * datagram, so the padding generally never reaches us.  When a peer
     * deliberately sends a UDP length shorter than the IP payload (or a
     * forged/garbled length), the old code ignored the field entirely and
     * delivered the extra bytes as application data (and computed the
     * checksum over them).  Use the declared length for both the checksum
     * and the delivery, reject truncated datagrams, and never deliver
     * padding.
     */
    uint16_t udp_len = ntohs(udp->length);
    if (udp_len < (uint16_t)sizeof(struct udp_hdr)) return;
    if ((int)udp_len > len) return;   /* datagram claims more than IP carried */

    /*
     * FIXED (v4.1.8): Validate UDP checksum before accepting the packet.
     * A zero checksum means no checksum was computed (allowed in IPv4).
     * (H-19: UDP checksum not validated)
     */
    if (udp->checksum != 0) {
        uint16_t csum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_UDP,
                                         data, (int)udp_len);
        if (csum != 0 && csum != 0xFFFF) {
            return;  /* Checksum mismatch, drop silently */
        }
    }

    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t src_port = ntohs(udp->src_port);
    int data_len = (int)udp_len - (int)sizeof(struct udp_hdr);

    spin_lock(&udp_lock);

    int i;
    for (i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (udp_sockets[i].in_use && udp_sockets[i].local_port == dst_port) {
            struct udp_socket *sock = &udp_sockets[i];

            /*
             * FIXED (v4.11.0): §6.B — SO_RCVBUF is a real limit: a datagram
             * larger than the socket's receive buffer is dropped (as on
             * Linux) instead of being stored regardless of the option.
             */
            if (sock->so_rcvbuf > 0 && data_len > sock->so_rcvbuf) {
                break;
            }

            /* FIXED (v4.2.2): Enqueue into circular packet queue.
             * If the queue is full, drop the oldest packet (head)
             * to make room for the new one. */
            if (sock->rx_count >= UDP_RX_QUEUE_SIZE) {
                /* Drop oldest: advance head, marking slot as free */
                struct udp_pkt *oldp = &sock->rx_queue[sock->rx_head];
                oldp->valid = 0;
                if (oldp->data) { kfree(oldp->data); oldp->data = NULL; }
                sock->rx_head = (sock->rx_head + 1) % UDP_RX_QUEUE_SIZE;
                sock->rx_count--;
            }

            /* Write new packet at tail position.  65535 is the hard UDP
             * payload ceiling; anything larger is a malformed length. */
            if (data_len < 0 || data_len > 65535) break;
            uint8_t *pktbuf = (uint8_t *)kmalloc(data_len > 0 ? (size_t)data_len : 1);
            if (!pktbuf) break;
            int copy_len = data_len;
            if (copy_len > 0) {
                memcpy(pktbuf, data + sizeof(struct udp_hdr), (size_t)copy_len);
            }
            if (sock->rx_queue[sock->rx_tail].data)
                kfree(sock->rx_queue[sock->rx_tail].data);
            sock->rx_queue[sock->rx_tail].data = pktbuf;
            sock->rx_queue[sock->rx_tail].len = copy_len;
            memcpy(sock->rx_queue[sock->rx_tail].src_ip, src_ip, 4);
            sock->rx_queue[sock->rx_tail].src_port = src_port;
            sock->rx_queue[sock->rx_tail].valid = 1;

            sock->rx_tail = (sock->rx_tail + 1) % UDP_RX_QUEUE_SIZE;
            sock->rx_count++;
            break;
        }
    }

    spin_unlock(&udp_lock);
}

int udp_recvfrom(uint16_t port, void *buf, int max_len,
                  uint8_t src_ip[4], uint16_t *src_port) {
    if (!buf || max_len < 0) return -1;

    spin_lock(&udp_lock);

    int i;
    for (i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (udp_sockets[i].in_use && udp_sockets[i].local_port == port &&
            udp_sockets[i].rx_count > 0) {
            struct udp_socket *sock = &udp_sockets[i];

            /* FIXED (v4.2.2): Dequeue from circular packet queue.
             * Read the oldest packet at rx_head, then advance head. */
            struct udp_pkt *pkt = &sock->rx_queue[sock->rx_head];

            int copy_len = pkt->len;
            if (copy_len > max_len) copy_len = max_len;
            if (pkt->data && copy_len > 0)
                memcpy(buf, pkt->data, (size_t)copy_len);
            if (src_ip) memcpy(src_ip, pkt->src_ip, 4);
            if (src_port) *src_port = pkt->src_port;

            /* Mark slot as consumed and advance head */
            pkt->valid = 0;
            if (pkt->data) { kfree(pkt->data); pkt->data = NULL; }
            sock->rx_head = (sock->rx_head + 1) % UDP_RX_QUEUE_SIZE;
            sock->rx_count--;

            spin_unlock(&udp_lock);
            return copy_len;
        }
    }

    spin_unlock(&udp_lock);
    return -1;  /* No data available */
}

/* ================================================================
 * TCP Layer
 * ================================================================ */
/*
 * FIXED (v4.6.0): RPT-§11.4 — receive window grew from 4 KiB to 16 KiB.
 * The old 4096-byte buffer capped the advertised window at 4096 bytes
 * (no window-scale option is negotiated), which throttled every
 * connection to ~4 KiB in flight.  Receive/SEND buffers are now allocated
 * lazily (see tcp_socket_ensure_rx()/ensure_snd()) so half-open
 * SYN_RECEIVED sockets no longer pin 16 KiB each.
 */
#define TCP_RX_BUF_SIZE 16384
#define TCP_SND_BUF_SIZE 8192      /* unacknowledged outbound data kept for retransmit */
#define TCP_MAX_SEGMENT 1460
#define TCP_BACKLOG_MAX 8
#define TCP_MAX_SOCKETS 256        /* hard cap: bounds socket memory under flood */
#define TCP_OOO_MAX 4              /* out-of-order segments kept for SACK */

/* Per-state reaping timeouts (ms).  net_poll() reclaims sockets stuck in
 * any non-ESTABLISHED state so no state can leak connections forever. */
#define TCP_TIMEOUT_SYN_SENT_MS     30000
#define TCP_TIMEOUT_SYN_RECV_MS     30000
#define TCP_TIMEOUT_FIN_WAIT1_MS    60000
#define TCP_TIMEOUT_FIN_WAIT2_MS    60000
#define TCP_TIMEOUT_LAST_ACK_MS     30000
#define TCP_TIMEOUT_TIME_WAIT_MS    30000   /* simplified 2*MSL */
#define TCP_TIMEOUT_CLOSE_WAIT_MS  300000   /* app never closed: reclaim after 5 min */

/* FIXED (v4.11.0): §6.B — SO_KEEPALIVE is now a real option (it used to be
 * stored and never consulted): probe an idle ESTABLISHED connection after
 * two hours without traffic, repeat every 75 s, and abort the connection
 * after 9 unanswered probes.  Defaults follow RFC 1122 / Linux. */
#define TCP_KEEPALIVE_IDLE_MS      7200000ULL
#define TCP_KEEPALIVE_INTERVAL_MS  75000ULL
#define TCP_KEEPALIVE_PROBES       9
/* FIXED (v4.15.0): P3-19 — zero-window persist probe interval. */
#define TCP_PERSIST_INTERVAL_MS    500ULL

/* Out-of-order segment store (receive side of SACK / RFC 2018).  We only
 * advertise SACK blocks for data we actually keep here, never for data we
 * dropped (the old code SACKed segments it had already thrown away, which
 * made senders prune the retransmission queue and leave permanent holes). */
struct tcp_ooo_seg {
    uint32_t seq;
    uint16_t len;
    uint8_t  data[TCP_MAX_SEGMENT];
};

struct tcp_socket {
    struct tcp_socket *next;   /* FIXED (v4.5.1): P2-TCP-DYNAMIC — linked-list link */
    int      id;
    int      in_use;
    int      state;
    uint8_t  local_ip[4];
    uint16_t local_port;
    uint8_t  remote_ip[4];
    uint16_t remote_port;
    uint32_t isn;          /* initial sequence number */
    uint32_t seq_num;      /* next sequence number to send (snd_nxt) */
    uint32_t ack_num;      /* last sequence number acknowledged to the peer */
    uint32_t rcv_nxt;      /* next sequence number expected on recv */
    uint32_t snd_una;      /* FIXED (v4.3.4): TCP-003 — first unacknowledged seq */
    uint32_t snd_max;      /* FIXED (v4.6.0): highest seq ever transmitted */
    uint8_t  *rx_buf;      /* FIXED (v4.5.1): P2-TCP-DYNAMIC — heap-allocated RX buffer */
    int      rx_len;
    uint8_t  *snd_buf;     /* FIXED (v4.6.0): RPT-§11.4 — unacked data (offset 0 = snd_una) */
    int      snd_buf_len;
    /* FIXED (v4.3.4): TCP-002 — SACK state per connection */
    struct tcp_sack_state sack;          /* blocks WE advertise (received OOO data) */
    struct tcp_sack_block peer_sack[TCP_MAX_SACK_BLOCKS]; /* blocks the peer advertised */
    int      peer_sack_n;
    struct tcp_ooo_seg *ooo;             /* lazily allocated OOO segment store */
    int      ooo_count;
    /* Listen backlog for accept() */
    int      backlog;
    int      pending_count;
    int      pending_ids[TCP_BACKLOG_MAX];  /* IDs of pending connections */
    uint64_t state_since_ms;   /* FIXED (v4.6.0): RPT-§11.4 — per-state reap timer */
    uint64_t last_send_ticks;  /* FIXED (v4.5.0): P3-TCP-RTO — uptime ticks of
                                * the last successful transmit (RTO gating). */
    int      need_retransmit;  /* set by the IRQ timer, serviced by net_poll() */
    /* FIXED (v4.11.0): §6.B — SO_KEEPALIVE state machine. */
    uint64_t last_activity_ms; /* last send or receive on this connection */
    uint64_t keepalive_due_ms; /* next probe deadline, 0 = idle timer armed */
    int      keepalive_probes; /* unanswered probes in the current idle period */
    int      need_keepalive;   /* set by the IRQ timer, serviced by net_poll() */
    /* FIXED (v4.15.0): P3-19 — zero-window persist timer (RFC 1122 4.2.2.17). */
    uint64_t persist_due_ms;   /* next persist probe deadline, 0 = disarmed */
    int      need_persist;     /* set by the IRQ timer, serviced by net_poll() */
    uint16_t peer_window;      /* FIXED (v4.6.0): RPT-§11.4 — peer's advertised window */
    uint16_t peer_mss;         /* FIXED (v4.6.0): RPT-§11.4 — negotiated peer MSS */
    uint32_t last_peer_ack;    /* last ACK number from the peer (dup-ACK detection) */
    int      dup_acks;
    int      fin_received;     /* the peer's FIN has been consumed */
    int      fin_sent;         /* our FIN has been transmitted */
    /* FIXED (v4.11.0): P1-39 — FIN retransmission bookkeeping.  The FIN
     * consumes one sequence number but is not stored in snd_buf, so the
     * old retransmit path could never re-send it: a single lost FIN left
     * the active closer stuck in FIN_WAIT1/LAST_ACK until the 60 s reaper.
     * fin_seq is the sequence number the FIN occupies, fin_acked is set
     * when the peer's ACK covers it. */
    uint32_t fin_seq;
    int      fin_acked;
    /* FIXED (v4.9.3): NET-SHUTDOWN — half-close direction state.
     *   shut_rd: SHUT_RD was requested: received data is ACKed/discarded and
     *            read() returns EOF.
     *   shut_wr: SHUT_WR was requested: the FIN has been queued and further
     *            writes fail with EPIPE. */
    int      shut_rd;
    int      shut_wr;
    /* FIXED (v4.5.1): P1-SOCKOPT — per-socket options (see udp_socket). */
    int      so_reuseaddr;
    int      so_keepalive;
    int      so_sndbuf;
    int      so_rcvbuf;
    int      so_error;
    int      tcp_nodelay;
};

/* FIXED (v4.5.1): P2-TCP-DYNAMIC — dynamic pool replaces the fixed
 * tcp_sockets[16] array; sockets are kmalloc'd on demand and freed on
 * close, removing the 16-connection ceiling. */
static struct tcp_socket *tcp_sockets_head = NULL;
static spinlock_t tcp_lock;
static int tcp_next_id = 1;
static int tcp_socket_count = 0;   /* FIXED (v4.6.0): RPT-§11.4 — hard cap */
static int syn_rate_count = 0;  /* FIXED (v4.2.9): BUG-SYN-FLOOD — per-poll-window SYN counter */

/* ================================================================
 * FIXED (v4.11.0): P1-35 — deferred TCP transmit queue.
 *
 * tcp_lock used to be held across the whole synchronous transmit path
 * (tcp_xmit -> ip_send -> driver).  With virtio-net that path busy-waits
 * on the device for up to the driver's 5-second timeout, so a single slow
 * TX stalled every TCP socket on every CPU for seconds (every ACK, every
 * close, every send).  A socket's segment is now FULLY BUILT under
 * tcp_lock (all socket fields read, checksum over the private packet
 * copy, sequence bookkeeping done), queued on this small lock-protected
 * FIFO, and the actual device send runs in tcp_tx_flush() after the
 * caller drops tcp_lock.  The queued frame owns its bytes, so it can be
 * transmitted safely even if the socket is closed in the meantime, and
 * the FIFO keeps wire order identical to the old synchronous order.
 *
 * tcp_xmit() is only ever called with tcp_lock held, so tcp_lock ->
 * tcp_txq_lock is the only nesting order; tcp_tx_flush() takes just the
 * queue lock and never tcp_lock, and it performs the I/O after releasing
 * even that. */
struct tcp_tx_frame {
    struct tcp_tx_frame *next;
    uint8_t   remote_ip[4];
    uint16_t  len;
    uint8_t   data[];          /* flexible array member: TCP header + payload */
};

#define TCP_TXQ_MAX_FRAMES 256   /* bounds transient kmalloc under a TX burst */

static struct tcp_tx_frame *tcp_txq_head = NULL;
static struct tcp_tx_frame *tcp_txq_tail = NULL;
static int tcp_txq_count = 0;
static spinlock_t tcp_txq_lock;

/* FIXED (v4.11.0): P2-1 SMP regression diagnostic — when the loopback
 * self-test runs it turns on segment-level tracing (tx frames, rx segments,
 * delivery decisions) at INFO level so a serial boot log identifies exactly
 * where the loopback byte path loses a segment on -smp >1.  Off otherwise. */
static int tcp_diag_trace = 0;

/* Queue one fully-built TCP segment for transmission.  Caller holds
 * tcp_lock.  Takes ownership of `pkt` on success; the caller keeps
 * ownership on failure.  Returns 0 on success, -ENOMEM when the queue (or
 * the frame descriptor) cannot accept it.
 *
 * FIXED (v4.12.0): §8 #7 — control segments get a small guaranteed reserve.
 *
 * The queue is bounded at TCP_TXQ_MAX_FRAMES to cap transient kmalloc under a
 * TX burst.  A data burst can legitimately fill it, and when the FIN of a
 * close() hit that condition tcp_send_packet() dropped the FIN *and* left
 * fin_sent == 0.  Two consequences followed: the peer never saw a FIN (the
 * close fell back to the 60 s reaper instead of the FIN_WAIT state machine),
 * and the v4.11.0 FIN retransmission could not arm because it is gated on
 * fin_sent.  A 16-frame reserve for pure control segments (FIN/RST/SYN with no
 * payload) makes that outcome unreachable unless 272 control segments are
 * simultaneously outstanding, which the reaper bounds.  Data segments still
 * respect the original limit, so the memory bound is unchanged in the
 * direction that matters. */
#define TCP_TXQ_CTRL_RESERVE 16

static int tcp_txq_push(const uint8_t remote_ip[4],
                        const uint8_t *pkt, int len, int is_control) {
    int ret = -ENOMEM;
    if (!pkt || len <= 0) return -EINVAL;
    int limit = TCP_TXQ_MAX_FRAMES +
                (is_control ? TCP_TXQ_CTRL_RESERVE : 0);
    spin_lock(&tcp_txq_lock);
    if (tcp_txq_count < limit) {
        struct tcp_tx_frame *f =
            (struct tcp_tx_frame *)kmalloc(sizeof(*f) + (size_t)len);
        if (f) {
            f->next = NULL;
            memcpy(f->remote_ip, remote_ip, 4);
            f->len = (uint16_t)len;
            memcpy(f->data, pkt, (size_t)len);
            if (tcp_txq_tail) tcp_txq_tail->next = f;
            else tcp_txq_head = f;
            tcp_txq_tail = f;
            tcp_txq_count++;
            ret = 0;
        }
    }
    spin_unlock(&tcp_txq_lock);
    return ret;
}

/* Transmit every queued segment outside tcp_lock.  Returns the number of
 * frames the device rejected (0 = all sent), -1 when the queue was empty
 * and nothing was attempted.  Called from task context only. */
static int tcp_tx_flush(void) {
    int attempted = 0;
    int failed = 0;
    for (;;) {
        struct tcp_tx_frame *f;
        spin_lock(&tcp_txq_lock);
        f = tcp_txq_head;
        if (f) {
            tcp_txq_head = f->next;
            if (!tcp_txq_head) tcp_txq_tail = NULL;
            tcp_txq_count--;
        }
        spin_unlock(&tcp_txq_lock);
        if (!f) break;
        attempted++;
        if (tcp_diag_trace) {
            /* Parse the built header so the trace shows sequence numbers and
             * flags, not just lengths: the loopback regression is about a
             * segment that never becomes visible to the peer. */
            struct tcp_hdr *th = (struct tcp_hdr *)f->data;
            uint16_t dof = ntohs(th->data_offset_flags);
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: tx frame len=%d sp=%u dp=%u seq=%u ack=%u "
                       "fl=%02x q=%d\n",
                       (int)f->len,
                       (unsigned)ntohs(th->src_port),
                       (unsigned)ntohs(th->dst_port),
                       (unsigned)ntohl(th->seq_num),
                       (unsigned)ntohl(th->ack_num),
                       (unsigned)(dof & 0x3F), tcp_txq_count);
        }
        if (ip_send(f->remote_ip, IP_PROTO_TCP, f->data, f->len) < 0) {
            failed++;
        }
        kfree(f);
    }
    if (attempted == 0) return -1;
    return failed;
}

/* TCP sequence-number arithmetic (RFC 1982 serial number comparison):
 * a plain "<" breaks across the 32-bit wrap.  Every comparison of
 * sequence numbers/ACKs below uses these helpers.
 * FIXED (v4.6.0): RPT-§11.4 — sequence numbers were compared directly. */
static inline int seq_lt(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}
static inline int seq_gt(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}
static inline int seq_le(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) <= 0;
}
static inline int seq_ge(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) >= 0;
}

/* FIXED (v4.11.0): §6.B — SO_SNDBUF/SO_RCVBUF were stored and never
 * consulted.  They now bound the socket's send queue and receive window
 * (capped by the fixed per-socket buffers the stack actually allocates). */
static inline int tcp_snd_cap(const struct tcp_socket *s) {
    int cap = TCP_SND_BUF_SIZE;
    if (s->so_sndbuf > 0 && s->so_sndbuf < cap) cap = s->so_sndbuf;
    return cap;
}

static inline int tcp_rcv_cap(const struct tcp_socket *s) {
    int cap = TCP_RX_BUF_SIZE;
    if (s->so_rcvbuf > 0 && s->so_rcvbuf < cap) cap = s->so_rcvbuf;
    return cap;
}

/* Allocate a zeroed socket and link it into the pool.  Buffers are
 * allocated on demand; caller must hold tcp_lock. */
static struct tcp_socket *tcp_socket_alloc(void) {
    if (tcp_socket_count >= TCP_MAX_SOCKETS) return NULL;
    struct tcp_socket *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->in_use = 1;
    s->peer_mss = TCP_MAX_SEGMENT;
    s->peer_window = TCP_RX_BUF_SIZE;
    s->next = tcp_sockets_head;
    tcp_sockets_head = s;
    tcp_socket_count++;
    return s;
}

/* Allocate the receive buffer when a connection becomes established. */
static int tcp_socket_ensure_rx(struct tcp_socket *s) {
    if (s->rx_buf) return 0;
    s->rx_buf = (uint8_t *)kmalloc(TCP_RX_BUF_SIZE);
    return s->rx_buf ? 0 : -1;
}

/* Allocate the retransmission buffer on the first send. */
static int tcp_socket_ensure_snd(struct tcp_socket *s) {
    if (s->snd_buf) return 0;
    s->snd_buf = (uint8_t *)kmalloc(TCP_SND_BUF_SIZE);
    return s->snd_buf ? 0 : -1;
}

/* Is this socket id present in any listener's accept backlog?  Used so a
 * freed socket can never be dequeued by accept() later.
 * Caller must hold tcp_lock. */
static void tcp_pending_ids_remove(int id) {
    struct tcp_socket *l;
    for (l = tcp_sockets_head; l; l = l->next) {
        if (!l->in_use || l->state != TCP_LISTEN) continue;
        for (int i = 0; i < l->pending_count; i++) {
            if (l->pending_ids[i] == id) {
                for (int j = i; j < l->pending_count - 1; j++) {
                    l->pending_ids[j] = l->pending_ids[j + 1];
                }
                l->pending_count--;
                i--;
            }
        }
    }
}

/* Unlink and free a socket (and all its buffers, congestion slot and any
 * stale accept-backlog reference).  Caller must hold tcp_lock. */
static void tcp_socket_free(struct tcp_socket *s) {
    if (!s) return;
    struct tcp_socket **pp = &tcp_sockets_head;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp) *pp = s->next;

    tcp_pending_ids_remove(s->id);

    /* Release the per-socket congestion-control state. */
    tcp_cong_socket_free(s->id);

    if (s->rx_buf) kfree(s->rx_buf);
    if (s->snd_buf) kfree(s->snd_buf);
    if (s->ooo) kfree(s->ooo);
    s->in_use = 0;
    kfree(s);
    if (tcp_socket_count > 0) tcp_socket_count--;
}

/* Change state and arm the per-state reap timer.
 * FIXED (v4.6.0): RPT-§11.4 — every transition now records its time so
 * net_poll() can age out ANY stuck state, not just SYN_RECEIVED/TIME_WAIT. */
static void tcp_set_state(struct tcp_socket *s, int state) {
    s->state = state;
    s->state_since_ms = get_uptime_ms();
    /* FIXED (v4.11.0): §6.B — a fresh state is also fresh activity, so a
     * connection created before setsockopt(SO_KEEPALIVE) does not start its
     * idle timer from uptime 0 (which would probe immediately). */
    s->last_activity_ms = s->state_since_ms;
    s->keepalive_due_ms = 0;
    s->keepalive_probes = 0;
}

/* ================================================================
 * M2: RFC 5961 §3.2 blind-reset defence.
 *
 * Before this, every state handler did
 *
 *     if (flags & TCP_RST) { tcp_socket_free(sock); ... }
 *
 * so a single spoofed RST that guessed only the 4-tuple (no sequence
 * number) tore the connection down.  RFC 5961 requires the RST to be
 * validated against the receive window:
 *
 *   SEG.SEQ == RCV.NXT                       -> accept, reset the connection
 *   RCV.NXT < SEG.SEQ < RCV.NXT + RCV.WND     -> drop + send a challenge ACK
 *   anything else                            -> drop silently (blind reset)
 *
 * Returns 1 = accept the reset, 0 = drop, -1 = drop + challenge ACK.
 * ================================================================ */
static int tcp_rst_verdict(struct tcp_socket *s, uint32_t seg_seq,
                           int seg_len) {
    uint32_t wnd = (uint32_t)(tcp_rcv_cap(s) - (s->rx_buf ? s->rx_len : 0));
    if (wnd == 0) wnd = 1;

    /* A RST consumes no sequence space; seg_len is accepted for symmetry
     * with the data path and only documents the caller's segment. */
    (void)seg_len;

    if (seg_seq == s->rcv_nxt) return 1;

    if (seq_gt(seg_seq, s->rcv_nxt) && seq_lt(seg_seq, s->rcv_nxt + wnd)) {
        return -1;
    }
    return 0;
}

/* Wake everyone waiting on a socket's readiness (M1).  Declared in net.h. */
void net_poll_wakeup_all(void);

/* Free the socket only if it can no longer be referenced by a live path.
 * A socket in CLOSED state may still be found by id until tcp_close()/
 * net_poll() drops it, so callers free explicitly instead. */

/*
 * FIXED (v4.1.8): ISN randomness.
 * FIXED (v4.6.0): RPT-§11.4 — the old generator mixed only 16 TSC bits
 * into a fixed 0x10000 step, so the ISN had at most 16 bits of entropy
 * (and consecutive sockets differed by a predictable stride), allowing
 * off-path blind injection into a forged 4-tuple.  Use the kernel CSPRNG
 * for the full 32-bit ISN instead.
 */
static uint32_t tcp_get_iss(void) {
    uint32_t rnd = 0;
    if (chacha20_random_bytes((uint8_t *)&rnd, sizeof(rnd)) != 0 || rnd == 0) {
        uint32_t tsc_low, tsc_high;
        asm volatile ("rdtsc" : "=a"(tsc_low), "=d"(tsc_high));
        uint64_t mix = ((uint64_t)tsc_high << 32) | tsc_low;
        mix ^= mix >> 33;
        mix *= 0xff51afd7ed558ccdULL;
        mix ^= mix >> 33;
        rnd = (uint32_t)mix;
        if (rnd == 0) rnd = 0x9e3779b9u;
    }
    return rnd;
}

static struct tcp_socket *tcp_find_socket(int id) {
    struct tcp_socket *s;
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use && s->id == id) {
            return s;
        }
    }
    return NULL;
}

/* FIXED (v4.5.1): P1-SOCKOPT — TCP option accessors (return -2 for
 * unknown optname so the syscall layer can map it to ENOPROTOOPT). */
int tcp_setopt(int id, int optname, int val) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(id);
    if (!s) { spin_unlock(&tcp_lock); return -1; }
    switch (optname) {
        case 2:  s->so_reuseaddr = (val != 0); break;   /* SO_REUSEADDR */
        case 9:  s->so_keepalive = (val != 0); break;   /* SO_KEEPALIVE */
        case 7:  if (val > 0) s->so_sndbuf = val; break;/* SO_SNDBUF */
        case 8:  if (val > 0) s->so_rcvbuf = val; break;/* SO_RCVBUF */
        case 1:  s->tcp_nodelay = (val != 0); break;    /* TCP_NODELAY */
        default: spin_unlock(&tcp_lock); return -2;      /* ENOPROTOOPT */
    }
    spin_unlock(&tcp_lock);
    return 0;
}

int tcp_getopt(int id, int optname, int *val) {
    if (!val) return -1;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(id);
    if (!s) { spin_unlock(&tcp_lock); return -1; }
    int v = 0;
    switch (optname) {
        case 2:  v = s->so_reuseaddr; break;   /* SO_REUSEADDR */
        case 9:  v = s->so_keepalive; break;   /* SO_KEEPALIVE */
        case 7:  v = s->so_sndbuf; break;      /* SO_SNDBUF */
        case 8:  v = s->so_rcvbuf; break;      /* SO_RCVBUF */
        case 4:  v = s->so_error; s->so_error = 0; break; /* SO_ERROR */
        case 1:  v = s->tcp_nodelay; break;    /* TCP_NODELAY */
        default: spin_unlock(&tcp_lock); return -2;       /* ENOPROTOOPT */
    }
    spin_unlock(&tcp_lock);
    *val = v;
    return 0;
}

static struct tcp_socket *tcp_find_by_addr(const uint8_t src_ip[4],
                                            uint16_t src_port,
                                            const uint8_t dst_ip[4],
                                            uint16_t dst_port) {
    struct tcp_socket *s;
    /* P2-1 (1.0): exact local address first, wildcard (0.0.0.0) second, so a
     * connection created by a wildcard listener before its local address was
     * known still receives the peer's segments. */
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use &&
            memcmp(s->local_ip, dst_ip, 4) == 0 &&
            s->local_port == dst_port &&
            memcmp(s->remote_ip, src_ip, 4) == 0 &&
            s->remote_port == src_port) {
            return s;
        }
    }
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use &&
            s->local_ip[0] == 0 && s->local_ip[1] == 0 &&
            s->local_ip[2] == 0 && s->local_ip[3] == 0 &&
            s->local_port == dst_port &&
            memcmp(s->remote_ip, src_ip, 4) == 0 &&
            s->remote_port == src_port) {
            return s;
        }
    }
    return NULL;
}

/* ================================================================
 * TCP transmit
 *
 * FIXED (v4.6.0): RPT-§11.4 — split into a single segment builder plus
 * two entry points:
 *   - tcp_send_packet(): normal send at snd_nxt, advances the send head;
 *   - tcp_retransmit_segment(): explicit sequence number, never advances.
 * Options: MSS + SACK-permitted in SYN segments, SACK blocks on ACKs that
 * cover out-of-order data we actually stored.  The advertised window is
 * the real free receive-buffer space (0 when full), so a sender is never
 * told that dropped data was accepted.
 * ================================================================ */
static int tcp_xmit(struct tcp_socket *sock, uint32_t seq, uint8_t flags,
                    const void *data, int data_len, int advance) {
    if (data_len < 0 || data_len > TCP_MAX_SEGMENT) return -1;

    struct net_if *iface = net_if_find_by_ip(sock->remote_ip);
    if (!iface || !iface->netdev) {
        int i;
        for (i = 0; i < net_if_count; i++) {
            if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev &&
                strcmp(net_ifs[i].name, "lo") != 0) {
                iface = &net_ifs[i];
                break;
            }
        }
    }
    if (!iface || !iface->netdev) return -1;

    uint8_t tcp_opts[40];
    int opt_len = 0;

    if (flags & TCP_SYN) {
        /* FIXED (v4.6.0): RPT-§11.4 — MSS negotiation (was absent, so
         * every segment was blindly assumed to be 1460 bytes). */
        tcp_opts[opt_len++] = TCP_OPT_MSS;
        tcp_opts[opt_len++] = 4;
        tcp_opts[opt_len++] = (uint8_t)(TCP_MAX_SEGMENT >> 8);
        tcp_opts[opt_len++] = (uint8_t)(TCP_MAX_SEGMENT & 0xFF);
        /* SACK-permitted (RFC 2018): we can receive out-of-order data */
        tcp_opts[opt_len++] = TCP_OPT_SACK_PERM;
        tcp_opts[opt_len++] = 2;
    }
    if ((flags & TCP_ACK) && !(flags & TCP_SYN) &&
        sock->sack.num_blocks > 0) {
        int sack_len = tcp_write_sack(tcp_opts, &sock->sack);
        if (sack_len > 0 && sack_len <= (int)sizeof(tcp_opts)) opt_len = sack_len;
    }
    /* Pad options to a 4-byte boundary (at most 2 NOPs here). */
    while (opt_len > 0 && (opt_len & 3) != 0 && opt_len < (int)sizeof(tcp_opts)) {
        tcp_opts[opt_len++] = TCP_OPT_NOP;
    }
    if ((opt_len & 3) != 0 || opt_len > 40) return -1;

    int data_offset_words = 5 + opt_len / 4;
    int total = (int)(sizeof(struct tcp_hdr) + opt_len + data_len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct tcp_hdr *tcp = (struct tcp_hdr *)packet;
    tcp->src_port = htons(sock->local_port);
    tcp->dst_port = htons(sock->remote_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(sock->ack_num);
    tcp->data_offset_flags = htons((uint16_t)((data_offset_words << 12) | flags));
    /* Free receive space, capped to the 16-bit window field.  Before the
     * connection is established no rx buffer exists, advertise the full
     * default window. */
    {
        int window = tcp_rcv_cap(sock) - (sock->rx_buf ? sock->rx_len : 0);
        if (window < 0) window = 0;
        if (window > 65535) window = 65535;
        tcp->window = htons((uint16_t)window);
    }
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;

    if (opt_len > 0) {
        memcpy(packet + sizeof(struct tcp_hdr), tcp_opts, (size_t)opt_len);
    }
    if (data_len > 0 && data) {
        memcpy(packet + sizeof(struct tcp_hdr) + opt_len, data, (size_t)data_len);
    }

    tcp->checksum = tcp_udp_checksum(iface->ip, sock->remote_ip,
                                      IP_PROTO_TCP, packet, total);

    /*
     * FIXED (v4.11.0): P1-35 — do NOT transmit while tcp_lock is held.
     * Hand the fully built (fields copied, checksum final) segment to the
     * deferred queue; tcp_tx_flush() sends it after the caller unlocks.
     * FIXED (v4.12.0): §8 #7 — pure control segments may draw on the reserve.
     */
    int is_control = (data_len == 0) && (flags & (TCP_FIN | TCP_RST | TCP_SYN)) != 0;
    int ret = tcp_txq_push(sock->remote_ip, packet, total, is_control);
    kfree(packet);

    if (ret >= 0) {
        uint32_t consumed = (uint32_t)data_len;
        if (flags & TCP_SYN) consumed++;
        if (flags & TCP_FIN) consumed++;
        if (advance) sock->seq_num += consumed;
        if (seq_gt(seq + consumed, sock->snd_max)) sock->snd_max = seq + consumed;
        if (flags & TCP_FIN) {
            sock->fin_sent = 1;
            /* FIXED (v4.11.0): P1-39 — remember where the FIN sits so it
             * can be retransmitted on RTO. */
            sock->fin_seq = seq + (uint32_t)data_len;
            sock->fin_acked = 0;
        }
        /*
         * FIXED (v4.7.6): only data/SYN/FIN starts the RTO clock.
         *
         * A pure ACK (data_len == 0, no SYN/FIN) used to refresh
         * last_send_ticks as well.  While the peer keeps sending, our ACKs
         * kept pushing the deadline forward, so unacknowledged data could
         * never reach the RTO gate and only 3-dup-ACK could recover it
         * (audit v4.7.5 P1).
         */
        if (data_len > 0 || (flags & (TCP_SYN | TCP_FIN))) {
            sock->last_send_ticks = perf.uptime_ticks;
            /* FIXED (v4.11.0): §6.B — real traffic resets SO_KEEPALIVE's
             * idle timer (a keepalive probe itself is a bare ACK and must
             * not reset it, or the probe counter would never advance). */
            sock->last_activity_ms = get_uptime_ms();
            sock->keepalive_probes = 0;
            sock->keepalive_due_ms = 0;
        }
        /*
         * FIXED (v4.11.0): P2-58 — start an RTT sample on the first
         * transmission of new data.  The retransmission timer now derives
         * its timeout from the resulting RFC 6298 RTO instead of the fixed
         * 1 second it used while the RTT machinery was dead code.
         */
        if (data_len > 0 && advance) {
            tcp_cong_start_rtt_measure(sock->id, seq);
        }
    }
    return ret;
}

/* Normal send: transmit at snd_nxt and advance it. */
static int tcp_send_packet(struct tcp_socket *sock, uint8_t flags,
                            const void *data, int data_len) {
    return tcp_xmit(sock, sock->seq_num, flags, data, data_len, 1);
}

/* Retransmit already-buffered data starting at snd_una.  Does not move
 * snd_nxt, does not append to the send buffer.
 * FIXED (v4.6.0): RPT-§11.4 — this is what makes the retransmission
 * queue (and therefore the congestion window) real instead of dead code. */
static int tcp_retransmit_snd_una(struct tcp_socket *sock) {
    if (sock->snd_buf_len <= 0 || !sock->snd_buf) {
        /* Nothing buffered: retransmit a bare segment (e.g. the SYN or a
         * FIN) if the state machine needs it. */
        return -1;
    }
    int seg = sock->snd_buf_len;
    if (seg > (int)sock->peer_mss) seg = (int)sock->peer_mss;
    if (seg > TCP_MAX_SEGMENT) seg = TCP_MAX_SEGMENT;
    return tcp_xmit(sock, sock->snd_una, TCP_PSH | TCP_ACK,
                    sock->snd_buf, seg, 0);
}

int tcp_socket_create(void) {
    spin_lock(&tcp_lock);

    struct tcp_socket *s = tcp_socket_alloc();
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    int id = tcp_next_id++;
    if (tcp_next_id <= 0) tcp_next_id = 1;

    s->id = id;
    tcp_set_state(s, TCP_CLOSED);
    /* FIXED (v4.5.1): P1-SOCKOPT — sensible option defaults */
    s->so_sndbuf = TCP_SND_BUF_SIZE;
    s->so_rcvbuf = TCP_RX_BUF_SIZE;

    spin_unlock(&tcp_lock);
    return id;
}

int tcp_bind(int sock, uint16_t port) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /*
     * FIXED (v4.11.0): P2-61 — binding did not check for an existing owner
     * of the port, so a second bind()/listen() on the same port silently
     * created a second (deaf) listener: tcp_find_listener() only ever
     * returns the first one.  Report a conflict (the syscall layer maps a
     * negative return to EADDRINUSE).  A socket may of course be re-bound
     * to the port it already owns. */
    if (port != 0) {
        for (struct tcp_socket *o = tcp_sockets_head; o; o = o->next) {
            if (!o->in_use || o == s) continue;
            if (o->local_port == port && o->state != TCP_CLOSED) {
                spin_unlock(&tcp_lock);
                return -1;   /* EADDRINUSE */
            }
        }
    }

    s->local_port = port;

    /*
     * P2-1 (1.0): bind(port) is INADDR_ANY, not "the first non-loopback
     * address".
     *
     * v4.5.2 pinned a bound socket to the first non-loopback UP interface so
     * that accepted sockets would match the destination address of the real
     * NIC (10.0.2.15).  That made a listener unreachable through any *other*
     * local address — most visibly through 127.0.0.1: a guest client that
     * connected to 127.0.0.1:7 completed the handshake and then had its final
     * ACK answered with a RST, because the accepted socket claimed to be
     * listening on 10.0.2.15 and the ACK (dst 127.0.0.1) matched no socket.
     * connect() reported ECONNREFUSED (-111) while the very same server was
     * reachable from the host through hostfwd.
     *
     * A bound socket now carries the wildcard address; the accepted socket
     * takes the destination address of the SYN it was created for (see
     * tcp_rx), which is exactly how a wildcard listener learns which local
     * address the peer reached.  tcp_find_by_addr() also matches wildcard
     * sockets so a connection created before the address was known still
     * receives its segments.
     */
    memset(s->local_ip, 0, 4);

    spin_unlock(&tcp_lock);
    return 0;
}

/* Is this 4-tuple already used by a live connection?  Used to avoid
 * handing out a colliding ephemeral port.  Caller must hold tcp_lock. */
static int tcp_tuple_in_use(uint16_t local_port, const uint8_t remote_ip[4],
                            uint16_t remote_port) {
    struct tcp_socket *s;
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use && s->state != TCP_CLOSED &&
            s->local_port == local_port &&
            s->remote_port == remote_port &&
            memcmp(s->remote_ip, remote_ip, 4) == 0) {
            return 1;
        }
    }
    return 0;
}

int tcp_connect(int sock, const uint8_t dst_ip[4], uint16_t dst_port) {
    if (!dst_ip) return -1;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    if (s->state != TCP_CLOSED) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /* Set local IP */
    struct net_if *iface = net_if_find_by_ip(dst_ip);
    if (!iface) {
        int i;
        for (i = 0; i < net_if_count; i++) {
            if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev &&
                strcmp(net_ifs[i].name, "lo") != 0) {
                iface = &net_ifs[i];
                break;
            }
        }
    }
    if (!iface) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    memcpy(s->local_ip, iface->ip, 4);
    if (s->local_port == 0) {
        /* FIXED (v4.6.0): RPT-§11.4 — ephemeral port allocation skipped
         * ports already used for the same 4-tuple (a collision made the
         * reply match an unrelated socket). */
        uint16_t candidate = 0;
        for (int attempt = 0; attempt < 4096; attempt++) {
            candidate = (uint16_t)(49152 + ((sock * 4096 + attempt) % 16384));
            if (!tcp_tuple_in_use(candidate, dst_ip, dst_port)) break;
            candidate = 0;
        }
        if (candidate == 0) {
            spin_unlock(&tcp_lock);
            return -1;   /* ephemeral port space exhausted */
        }
        s->local_port = candidate;
    }
    memcpy(s->remote_ip, dst_ip, 4);
    s->remote_port = dst_port;

    s->isn = tcp_get_iss();
    s->seq_num = s->isn;
    s->ack_num = 0;
    s->rcv_nxt = 0;
    s->snd_una = s->isn;    /* FIXED (v4.3.4): TCP-003 — init snd_una */
    s->snd_max = s->isn;
    s->last_peer_ack = 0;
    s->dup_acks = 0;
    s->peer_window = 0;
    s->peer_mss = TCP_MAX_SEGMENT;
    s->fin_received = 0;
    s->fin_sent = 0;
    s->shut_rd = 0;   /* FIXED (v4.9.3): NET-SHUTDOWN */
    s->shut_wr = 0;
    s->snd_buf_len = 0;
    s->rx_len = 0;
    s->ooo_count = 0;
    s->sack.num_blocks = 0;
    s->peer_sack_n = 0;
    tcp_set_state(s, TCP_SYN_SENT);

    /* FIXED (v4.2.1): Send SYN while holding tcp_lock to prevent
     * SMP race — tcp_send_packet accesses sock fields that another
     * CPU could modify if we release the lock first.  (BUG-NET-H2)
     * FIXED (v4.5.0): P3-TCP-SYN — propagate SYN send failure instead of
     * swallowing it and returning success (audit finding).
     * FIXED (v4.6.0): RPT-§11.4 — reset the state under the lock; the old
     * code wrote s->state after spin_unlock(), racing with a concurrent
     * net_poll() that could have freed the socket (UAF write).
     * FIXED (v4.11.0): P1-35 — the segment is built here but transmitted
     * after the unlock.  FIXED (v4.11.0): P2-58 — congestion state (and its
     * initial RTO) now exists before the SYN, so a lost SYN is retransmitted
     * with real RFC 6298 exponential backoff. */
    tcp_cong_socket_init(s->id);
    tcp_cong_set_initial_snd_una(s->id, s->isn);
    int syn_ret = tcp_send_packet(s, TCP_SYN, NULL, 0);
    if (syn_ret < 0) {
        tcp_set_state(s, TCP_CLOSED);
        spin_unlock(&tcp_lock);
        return -1;
    }
    spin_unlock(&tcp_lock);

    /*
     * FIXED (v4.11.0): P1-35 follow-up (SMP) — transmit the SYN outside the
     * lock, but do NOT judge connect() by the device result any more.
     *
     * The old code called tcp_tx_flush() and, when its GLOBAL failure count
     * was non-zero, re-locked and forced THIS socket back to CLOSED.  Two
     * problems on SMP: (a) a frame belonging to some other socket could fail
     * and fail an unrelated connect(); (b) between the unlock and this check
     * the peer's SYN-ACK can already be processed by net_poll() on another
     * CPU (established the connection), and the rollback then overwrote a
     * live ESTABLISHED socket with CLOSED — the handshake test passes but
     * the very next send() reports EAGAIN / the socket is torn down, which
     * is exactly the SMP-only loopback regression this was hiding behind.
     * A rejected SYN is not fatal: it is still on the wire queue's account
     * only as a drop, and the retransmit timer owns SYN recovery (P1-39),
     * so report success and let the state machine make progress.
     */
    (void)tcp_tx_flush();
    return 0;
}

/* FIXED (v4.6.0): RPT-§11.4 — send() now really honors the congestion
 * window and keeps a retransmission queue.
 *
 * Before this change tcp_send() transmitted one segment immediately and
 * forgot it, so a lost segment was never retransmitted and the whole
 * tcp_cong.c cwnd machinery was bookkeeping that no send path consulted
 * (the audit called both reliability pillars dead code — accurate).  Now:
 *   - the caller's bytes are copied into a per-socket send buffer that
 *     stays allocated until the peer ACKs them (snd_una advances in
 *     tcp_handle_packet);
 *   - the segment size is bounded by the negotiated MSS;
 *   - how much may be in flight is bounded by
 *     min(cwnd, peer advertised window) - in-flight bytes, so cwnd
 *     actually constrains transmission;
 *   - the retransmit timer (tcp_retransmit_timer + net_poll) re-sends
 *     from snd_una when an ACK times out, and 3 duplicate ACKs trigger an
 *     immediate retransmit (fast retransmit).
 */
int tcp_send(int sock, const void *data, int len) {
    if (len < 0) return -1;
    if (len == 0) return 0;
    if (!data) return -1;

    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /* FIXED (v4.9.3): NET-SHUTDOWN — after shutdown(SHUT_WR) the send
     * direction is closed: further writes must fail with EPIPE (POSIX). */
    if (s->shut_wr) {
        spin_unlock(&tcp_lock);
        return -EPIPE;
    }

    /* FIXED (v4.2.9): BUG-HTTP-HANDSHAKE — Only allow send() in
     * ESTABLISHED or CLOSE_WAIT states.  Return -EAGAIN so the caller
     * can retry after the 3-way handshake completes. */
    if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) {
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: send sock=%d EAGAIN state=%d\n", sock, s->state);
        }
        spin_unlock(&tcp_lock);
        return -EAGAIN;
    }

    if (tcp_socket_ensure_snd(s) < 0) {
        spin_unlock(&tcp_lock);
        return -ENOMEM;
    }

    int send_len = len;
    if (send_len > (int)s->peer_mss) send_len = (int)s->peer_mss;
    if (send_len > TCP_MAX_SEGMENT) send_len = TCP_MAX_SEGMENT;
    /* FIXED (v4.11.0): §6.B — SO_SNDBUF really bounds the queued bytes. */
    if (send_len > tcp_snd_cap(s) - s->snd_buf_len) {
        send_len = tcp_snd_cap(s) - s->snd_buf_len;
    }
    if (send_len <= 0) {
        spin_unlock(&tcp_lock);
        return -EAGAIN;   /* send buffer full: retry after ACKs arrive */
    }

    /* Congestion window + peer receive window bound the in-flight data. */
    if (s->peer_window == 0) {
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: send sock=%d EAGAIN zero peer window\n", sock);
        }
        spin_unlock(&tcp_lock);
        return -EAGAIN;   /* peer advertised a zero window */
    }
    {
        uint32_t eff_win = tcp_cong_get_effective_window(s->id, s->peer_window);
        uint32_t in_flight = s->seq_num - s->snd_una;
        uint32_t avail = (eff_win > in_flight) ? (eff_win - in_flight) : 0;
        if (avail == 0) {
            if (tcp_diag_trace) {
                log_printf(LOG_LEVEL_INFO,
                           "tcpdiag: send sock=%d EAGAIN cwnd=%u in_flight=%u\n",
                           sock, (unsigned)eff_win, (unsigned)in_flight);
            }
            spin_unlock(&tcp_lock);
            return -EAGAIN;   /* cwnd exhausted: wait for ACKs */
        }
        if ((uint32_t)send_len > avail) send_len = (int)avail;
    }

    memcpy(s->snd_buf + s->snd_buf_len, data, (size_t)send_len);
    int ret = tcp_xmit(s, s->seq_num, TCP_PSH | TCP_ACK,
                       s->snd_buf + s->snd_buf_len, send_len, 1);
    if (ret < 0) {
        spin_unlock(&tcp_lock);
        return ret;
    }
    s->snd_buf_len += send_len;
    {
        int trace_sndbuf = s->snd_buf_len;   /* read under the lock */
        spin_unlock(&tcp_lock);
        /* FIXED (v4.11.0): P1-35 — the device sees the segment only now that
         * tcp_lock is released.  A device-level failure is not fatal: the
         * segment is in snd_buf and the RTO retransmission path owns it. */
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: send sock=%d req=%d took=%d snd_buf_len=%d\n",
                       sock, len, send_len, trace_sndbuf);
        }
    }
    (void)tcp_tx_flush();
    return send_len;
}

int tcp_recv(int sock, void *buf, int max_len) {
    if (!buf || max_len <= 0) return -1;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /* FIXED (v4.9.3): NET-SHUTDOWN — after shutdown(SHUT_RD) the receive
     * direction is closed: read() returns EOF (0).  Buffered bytes were
     * discarded by tcp_shutdown(). */
    if (s->shut_rd) {
        spin_unlock(&tcp_lock);
        return 0;
    }

    if (s->rx_len <= 0) {
        int trace_state = s->state;
        int trace_fin = s->fin_received;
        spin_unlock(&tcp_lock);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: recv sock=%d no data state=%d fin=%d\n",
                       sock, trace_state, trace_fin);
        }
        /* No buffered data.  A peer FIN also yields 0 here; callers that
         * need to distinguish EOF use tcp_peer_closed(). */
        return 0;
    }

    int copy_len = s->rx_len;
    if (copy_len > max_len) copy_len = max_len;
    memcpy(buf, s->rx_buf, (size_t)copy_len);

    /* Remove copied data from buffer */
    if (copy_len < s->rx_len) {
        int remaining = s->rx_len - copy_len;
        memmove(s->rx_buf, s->rx_buf + copy_len, (size_t)remaining);
        s->rx_len = remaining;
    } else {
        s->rx_len = 0;
    }

    spin_unlock(&tcp_lock);
    if (tcp_diag_trace) {
        log_printf(LOG_LEVEL_INFO, "tcpdiag: recv sock=%d got=%d\n",
                   sock, copy_len);
    }
    return copy_len;
}

/* FIXED (v4.6.0): RPT-§11.4 — close() releases the socket in EVERY state.
 *
 * The old implementation returned -1 for everything except ESTABLISHED
 * and CLOSE_WAIT, so a socket closed while in SYN_SENT / SYN_RECEIVED /
 * FIN_WAIT1 / FIN_WAIT2 / LAST_ACK / TIME_WAIT could never be freed
 * (kmalloc exhaustion from local programs or from induced traffic).  Now
 * the half-open and terminal states are torn down immediately, while
 * ESTABLISHED/CLOSE_WAIT send our FIN and let the state machine finish;
 * net_poll() reaps any state that stops making progress.
 */
int tcp_close(int sock) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    switch (s->state) {
    case TCP_CLOSED:
    case TCP_SYN_SENT:
    case TCP_SYN_RECEIVED:
    case TCP_TIME_WAIT:
        tcp_socket_free(s);
        spin_unlock(&tcp_lock);
        return 0;

    case TCP_LISTEN: {
        /*
         * FIXED (v4.11.0): P1-38 — closing a listener leaked every child
         * that had completed its handshake but was never accepted.  The
         * child sockets are ESTABLISHED (so the state reaper has no
         * timeout for them), stay linked in the socket pool forever and
         * are only reachable through this listener's pending_ids[], which
         * was simply freed here.  A remote peer could open connections,
         * never have them accepted, close the listener's owner process
         * and leak up to TCP_MAX_SOCKETS (~6 MiB) this way.
         *
         * Snapshot the ids first: tcp_socket_free() calls
         * tcp_pending_ids_remove(), which mutates every listener's array
         * (including this one) and would invalidate an in-place walk.
         * Each child is detached RST'd: a SYN_RECEIVED peer is still in
         * SYN_SENT, so it needs RST+ACK acknowledging its SYN; an
         * ESTABLISHED peer gets an in-window RST.  The RSTs are sent after
         * the lock is dropped (P1-35: no I/O under tcp_lock).
         */
        struct tcp_close_rst {
            uint8_t  local_ip[4];
            uint8_t  peer_ip[4];
            uint16_t local_port;
            uint16_t peer_port;
            uint32_t seq;
            uint32_t ack;
            uint8_t  flags;
        } rsts[TCP_BACKLOG_MAX];
        int nrst = 0;
        int child_ids[TCP_BACKLOG_MAX];
        int nchild = 0;

        for (int i = 0; i < s->pending_count && i < TCP_BACKLOG_MAX; i++) {
            child_ids[nchild++] = s->pending_ids[i];
        }
        s->pending_count = 0;

        for (int i = 0; i < nchild; i++) {
            struct tcp_socket *child = tcp_find_socket(child_ids[i]);
            if (!child) continue;
            if (nrst < TCP_BACKLOG_MAX && child->state != TCP_CLOSED) {
                struct tcp_close_rst *r = &rsts[nrst++];
                memcpy(r->local_ip, child->local_ip, 4);
                memcpy(r->peer_ip, child->remote_ip, 4);
                r->local_port = child->local_port;
                r->peer_port  = child->remote_port;
                if (child->state == TCP_SYN_RECEIVED) {
                    /* Abort the peer's in-progress handshake. */
                    r->seq   = 0;
                    r->ack   = child->rcv_nxt;
                    r->flags = TCP_RST | TCP_ACK;
                } else {
                    /* In-order RST for a fully established peer: its receive
                     * window starts at our SND.NXT (RFC 5961 §3.2 accepts a
                     * RST whose SEG.SEQ == RCV.NXT), so use seq_num, not
                     * rcv_nxt (which is the peer's sequence space). */
                    r->seq   = child->seq_num;
                    r->ack   = 0;
                    r->flags = TCP_RST;
                }
            }
            tcp_socket_free(child);
        }
        tcp_socket_free(s);
        spin_unlock(&tcp_lock);

        for (int i = 0; i < nrst; i++) {
            tcp_send_rst(rsts[i].local_ip, rsts[i].local_port,
                         rsts[i].peer_ip, rsts[i].peer_port,
                         rsts[i].seq, rsts[i].ack, rsts[i].flags);
        }
        return 0;
    }

    case TCP_ESTABLISHED:
        tcp_set_state(s, TCP_FIN_WAIT1);
        /* FIXED (v4.11.0): P1-35 — build under the lock, transmit after it. */
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        (void)tcp_tx_flush();
        return 0;

    case TCP_CLOSE_WAIT:
        tcp_set_state(s, TCP_LAST_ACK);
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        (void)tcp_tx_flush();
        return 0;

    case TCP_FIN_WAIT1:
    case TCP_FIN_WAIT2:
    case TCP_LAST_ACK:
    default:
        /* Already closing: leave it to the state machine / reaper. */
        spin_unlock(&tcp_lock);
        return 0;
    }
}

/* FIXED (v4.6.0): RPT-§11.4 — lifecycle queries used by poll()/EOF
 * detection; they never extend an id's lifetime. */
int tcp_peer_closed(int id) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(id);
    int closed = (s && (s->fin_received ||
                        s->state == TCP_CLOSE_WAIT ||
                        s->state == TCP_LAST_ACK)) ? 1 : 0;
    spin_unlock(&tcp_lock);
    return closed;
}

int tcp_socket_state(int id) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(id);
    int st = s ? s->state : -1;
    spin_unlock(&tcp_lock);
    return st;
}

/* ================================================================
 * P2-1 (1.0): real guest-local TCP round trip over 127.0.0.1.
 *
 * The 1.0 acceptance report recorded that connect(127.0.0.1:7) failed with
 * -111 while the host reached the same server through hostfwd.  The cause
 * was not the loopback device (it existed and carried the SYN): the accepted
 * socket copied the listener's pinned 10.0.2.15 address, so the client's
 * final ACK matched no socket and was answered with a RST.
 *
 * This self-test is the regression: it opens a real listening socket, a real
 * client socket, connects to 127.0.0.1, completes the three-way handshake
 * through the loopback netdev (net_poll() drives the receive path), and
 * echoes a byte string back through the same path.  No synthetic injection
 * and no test-only hooks: every packet goes through ip_send()/ipv4_input()/
 * tcp_rx() exactly as an application's would.
 * ================================================================ */
#define LOOPBACK_TEST_PORT   47200
#define LOOPBACK_MSG         "aurora-loopback"
#define LOOPBACK_ROUNDS      64

int tcp_loopback_selftest(void) {
    const uint8_t lo[4] = { 127, 0, 0, 1 };
    const char *msg = LOOPBACK_MSG;
    int msglen = (int)strlen(msg);
    /* FIXED (v4.11.0): P2-1 SMP regression — trace the byte path so a failed
     * run's serial log pinpoints the loss (tx queue / rx / delivery). */
    tcp_diag_trace = 1;

    int ls = tcp_socket_create();
    if (ls < 0) {
        tcp_diag_trace = 0;
        selftest_check("P2-1: create the loopback listener socket", 0);
        return 0;
    }
    if (tcp_bind(ls, LOOPBACK_TEST_PORT) != 0 || tcp_listen(ls, 4) != 0) {
        tcp_close(ls);
        tcp_diag_trace = 0;
        selftest_check("P2-1: bind+listen on 127.0.0.1 port", 0);
        return 0;
    }
    selftest_check("P2-1: bind+listen accepts any local address (INADDR_ANY)",
                   1);

    int cs = tcp_socket_create();
    if (cs < 0) {
        tcp_close(ls);
        tcp_diag_trace = 0;
        selftest_check("P2-1: create the loopback client socket", 0);
        return 0;
    }

    /* connect() only queues the SYN; drive the loopback receive path until
     * the handshake finishes (bounded, never a busy hang). */
    if (tcp_connect(cs, lo, LOOPBACK_TEST_PORT) != 0) {
        tcp_close(cs);
        tcp_close(ls);
        tcp_diag_trace = 0;
        selftest_check("P2-1: connect(127.0.0.1) queues the SYN", 0);
        return 0;
    }

    int srv = -1;
    uint8_t peer_ip[4];
    uint16_t peer_port = 0;
    for (int i = 0; i < LOOPBACK_ROUNDS; i++) {
        net_poll();
        if (srv < 0) srv = tcp_accept(ls, peer_ip, &peer_port);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: hs loop %d srv=%d cs_state=%d np_active=%d\n",
                       i, srv, tcp_socket_state(cs), net_poll_active);
        }
        if (srv >= 0 && tcp_socket_state(cs) == TCP_ESTABLISHED) break;
    }
    int established = (srv >= 0 && tcp_socket_state(cs) == TCP_ESTABLISHED);
    selftest_check("P2-1: guest TCP loopback handshake to 127.0.0.1",
                   established);
    if (!established) {
        tcp_diag_trace = 0;
        tcp_close(cs);
        tcp_close(ls);
        return 0;
    }
    {
        uint8_t local_ip[4] = { 0, 0, 0, 0 };
        uint16_t local_port = 0;
        int named = (tcp_getsockname(srv, local_ip, &local_port) == 0);
        selftest_check("P2-1: accepted socket is bound to the reached "
                       "address (127.0.0.1:port)",
                       named && local_ip[0] == 127 && local_ip[1] == 0 &&
                       local_ip[2] == 0 && local_ip[3] == 1 &&
                       local_port == LOOPBACK_TEST_PORT);
    }
    selftest_check("P2-1: server sees the loopback peer (127.0.0.1:ephemeral)",
                   peer_ip[0] == 127 && peer_ip[1] == 0 && peer_ip[2] == 0 &&
                   peer_ip[3] == 1 && peer_port != 0);

    /* Client -> server bytes really traverse the loopback path. */
    int sent = tcp_send(cs, msg, msglen);
    char buf[64];
    int got = -1;
    for (int i = 0; i < LOOPBACK_ROUNDS; i++) {
        net_poll();
        got = tcp_recv(srv, buf, (int)sizeof(buf) - 1);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: data loop %d got=%d np_active=%d lo_q=%d\n",
                       i, got, net_poll_active, loopback_count);
        }
        if (got > 0) break;
    }
    int inbound_ok = (sent == msglen && got == msglen &&
                      memcmp(buf, msg, (size_t)msglen) == 0);
    if (!inbound_ok) {
        tcp_loopback_diag(cs, srv, sent, got, msglen, "data");
    }
    selftest_check("P2-1: client bytes arrive intact at the loopback server",
                   inbound_ok);

    /* Server -> client echo (the shape every same-machine client uses). */
    int echoed = -1;
    if (inbound_ok) {
        if (tcp_send(srv, buf, got) == got) {
            for (int i = 0; i < LOOPBACK_ROUNDS; i++) {
                net_poll();
                echoed = tcp_recv(cs, buf, (int)sizeof(buf) - 1);
                if (tcp_diag_trace) {
                    log_printf(LOG_LEVEL_INFO,
                               "tcpdiag: echo loop %d got=%d np_active=%d "
                               "lo_q=%d\n",
                               i, echoed, net_poll_active, loopback_count);
                }
                if (echoed > 0) break;
            }
        }
        if (echoed == msglen) buf[echoed] = '\0';
    }
    if (!(inbound_ok && echoed == msglen &&
          memcmp(buf, msg, (size_t)msglen) == 0)) {
        tcp_loopback_diag(cs, srv, got, echoed, msglen, "echo");
    }
    tcp_diag_trace = 0;
    selftest_check("P2-1: loopback echo returns to the client intact",
                   inbound_ok && echoed == msglen &&
                   memcmp(buf, msg, (size_t)msglen) == 0);

    tcp_close(cs);
    tcp_close(srv);
    tcp_close(ls);
    return 0;
}

/* ================================================================
 * M2: RFC 5961 blind-reset acceptance test.
 *
 * Drives the real receive path with a synthetic segment, exactly what an
 * off-path attacker can send.  Two checks: a forged RST outside the
 * receive window must leave the connection alone; an in-window RST must
 * still tear it down (the defence must not break legitimate resets).
 * ================================================================ */
int tcp_rst_selftest(void) {
    const uint8_t lo[4] = { 127, 0, 0, 1 };

    int id = tcp_test_open_established(41001, 41002, 1000, 5000);
    if (id < 0) {
        selftest_check("M2: create established test connection", 0);
        return 0;
    }

    /* Blind reset: random sequence, far outside [RCV.NXT, RCV.NXT+WND). */
    (void)tcp_test_inject(lo, 41002, lo, 41001, 0xDEADBEEFu, 0,
                          TCP_RST, NULL, 0);
    selftest_check("M2: out-of-window RST does not reset the connection",
                   tcp_socket_state(id) == TCP_ESTABLISHED);

    /* Legitimate reset: SEG.SEQ == RCV.NXT. */
    (void)tcp_test_inject(lo, 41002, lo, 41001, 1000, 0, TCP_RST, NULL, 0);
    selftest_check("M2: in-window RST still resets the connection",
                   tcp_socket_state(id) == -1);
    return 0;
}

/* ================================================================
 * M1: readiness probes for poll()/epoll().
 *
 * The socket layers deliberately do not know about POLLIN/POLLOUT: they
 * report a small neutral bitmask and syscall.c maps it.  The probes only
 * read state, they never consume data, so a level-triggered epoll_wait can
 * call them any number of times.
 * ================================================================ */
short tcp_poll_ready(int id) {
    short rev = 0;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(id);
    if (!s) {
        spin_unlock(&tcp_lock);
        return NET_POLL_HUP | NET_POLL_ERR;
    }

    switch (s->state) {
    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
    case TCP_FIN_WAIT1:
    case TCP_FIN_WAIT2:
        break;
    /* FIXED (v4.13.0): AUDIT-P2-27 — a listening socket / a handshake in
     * progress is NOT "hangup": poll() reported POLLHUP on every listening
     * fd.  LISTEN becomes readable (accept() can succeed), the transient
     * SYN_SENT / SYN_RECEIVED states report no event. */
    case TCP_LISTEN:
        rev |= NET_POLL_IN;
        break;
    case TCP_SYN_SENT:
    case TCP_SYN_RECEIVED:
        break;
    case TCP_TIME_WAIT:
    case TCP_LAST_ACK:
    case TCP_CLOSED:
        rev |= NET_POLL_HUP;
        break;
    default:
        rev |= NET_POLL_HUP;
        break;
    }

    if (s->rx_len > 0) rev |= NET_POLL_IN;
    if (s->fin_received || s->state == TCP_CLOSE_WAIT) rev |= NET_POLL_IN;
    if (s->state == TCP_ESTABLISHED) {
        int used = s->snd_buf ? s->snd_buf_len : 0;
        if (used < tcp_snd_cap(s)) rev |= NET_POLL_OUT;
    }
    spin_unlock(&tcp_lock);
    return rev;
}

short udp_poll_ready(uint16_t port) {
    short rev = 0;
    /*
     * FIXED (v4.11.0): P2-60 — the readiness probe used to read the shared
     * UDP registry without udp_lock while udp_socket_close() memsets the
     * same entry: a poll() could observe a half-cleared socket (stale
     * in_use with rx_count 0, or a port torn between the two fields).  The
     * probe only has to be consistent with the delivery path, so take the
     * same lock it takes.
     */
    spin_lock(&udp_lock);
    for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (udp_sockets[i].in_use && udp_sockets[i].local_port == port) {
            if (udp_sockets[i].rx_count > 0) rev |= NET_POLL_IN;
            rev |= NET_POLL_OUT;
            break;
        }
    }
    spin_unlock(&udp_lock);
    return rev;
}

/* ================================================================
 * M1: readiness wakeups.
 *
 * epoll_wait() parks the calling task on this list instead of re-scanning
 * every 10 ms.  Anything that can make a socket readable/writable calls
 * net_poll_wakeup_all(); the waiter re-probes its interest list and goes
 * back to sleep only if nothing is ready (no busy polling).
 * ================================================================ */
#define NET_MAX_POLL_WAITERS 32
static struct net_poll_waiter {
    struct task_struct *task;
    int used;
} net_poll_waiters[NET_MAX_POLL_WAITERS];
static spinlock_t net_poll_waiter_lock = { 0 };

void net_poll_wakeup_all(void) {
    spin_lock(&net_poll_waiter_lock);
    for (int i = 0; i < NET_MAX_POLL_WAITERS; i++) {
        if (net_poll_waiters[i].used && net_poll_waiters[i].task &&
            net_poll_waiters[i].task->state == TASK_BLOCKED) {
            task_wakeup(net_poll_waiters[i].task);
        }
    }
    spin_unlock(&net_poll_waiter_lock);
}

/* Register the current task as a readiness waiter.  Returns 0 on success,
 * -1 when the table is full (the caller then degrades to a timed wait).
 *
 * FIXED (v4.11.0): P2-64 — the table used to store a bare task pointer.
 * net_poll_wakeup_all() dereferences it from arbitrary contexts (including
 * net_poll() of another task) and a waiter that died without deregistering
 * — or a task being freed between registration and wakeup — could be
 * dereferenced after release.  Hold a real reference (task_get/task_put)
 * for as long as the entry is live, so the task_struct cannot be freed
 * while it is reachable from this table.  The reference is dropped outside
 * the table lock (task_put() may run the whole task_free() teardown). */
int net_poll_waiter_add(struct task_struct *t) {
    int ok = -1;
    if (!t) return -1;
    task_get(t);
    spin_lock(&net_poll_waiter_lock);
    for (int i = 0; i < NET_MAX_POLL_WAITERS; i++) {
        if (!net_poll_waiters[i].used) {
            net_poll_waiters[i].task = t;
            net_poll_waiters[i].used = 1;
            ok = 0;
            break;
        }
    }
    spin_unlock(&net_poll_waiter_lock);
    if (ok != 0) task_put(t);   /* table full: undo the reference */
    return ok;
}

void net_poll_waiter_remove(struct task_struct *t) {
    struct task_struct *held = NULL;
    if (!t) return;
    spin_lock(&net_poll_waiter_lock);
    for (int i = 0; i < NET_MAX_POLL_WAITERS; i++) {
        if (net_poll_waiters[i].used && net_poll_waiters[i].task == t) {
            net_poll_waiters[i].used = 0;
            net_poll_waiters[i].task = NULL;
            held = t;
        }
    }
    spin_unlock(&net_poll_waiter_lock);
    if (held) task_put(held);
}

/* ================================================================
 * M2 selftest hooks.
 *
 * They drive the real receive path (tcp_handle_packet) with a synthetic
 * segment, so the acceptance test exercises the same window check a remote
 * attacker would hit — no test-only copy of the logic.
 * ================================================================ */
int tcp_test_open_established(uint16_t local_port, uint16_t remote_port,
                              uint32_t rcv_nxt, uint32_t snd_nxt) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_socket_alloc();
    if (!s) { spin_unlock(&tcp_lock); return -1; }
    s->id = tcp_next_id++;
    if (tcp_next_id <= 0) tcp_next_id = 1;
    s->local_ip[0] = 127; s->local_ip[1] = 0;
    s->local_ip[2] = 0;   s->local_ip[3] = 1;
    s->remote_ip[0] = 127; s->remote_ip[1] = 0;
    s->remote_ip[2] = 0;   s->remote_ip[3] = 1;
    s->local_port  = local_port;
    s->remote_port = remote_port;
    s->isn = snd_nxt - 1;
    s->seq_num = snd_nxt;
    s->snd_una = snd_nxt;
    s->snd_max = snd_nxt;
    s->rcv_nxt = rcv_nxt;
    s->ack_num = rcv_nxt;
    s->peer_window = TCP_RX_BUF_SIZE;
    s->peer_mss = TCP_MAX_SEGMENT;
    if (tcp_socket_ensure_rx(s) < 0) {
        int id = s->id;
        tcp_socket_free(s);
        spin_unlock(&tcp_lock);
        (void)id;
        return -1;
    }
    tcp_set_state(s, TCP_ESTABLISHED);
    tcp_cong_socket_init(s->id);
    tcp_cong_set_initial_snd_una(s->id, s->snd_una);
    int id = s->id;
    spin_unlock(&tcp_lock);
    return id;
}

int tcp_test_inject(const uint8_t src_ip[4], uint16_t src_port,
                    const uint8_t dst_ip[4], uint16_t dst_port,
                    uint32_t seq, uint32_t ack, uint8_t flags,
                    const void *payload, int payload_len) {
    int total = (int)sizeof(struct tcp_hdr) + payload_len;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)total);
    if (!pkt) return -1;
    struct tcp_hdr *tcp = (struct tcp_hdr *)pkt;
    memset(tcp, 0, sizeof(*tcp));
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num  = htonl(seq);
    tcp->ack_num  = htonl(ack);
    tcp->data_offset_flags = htons((uint16_t)((5u << 12) | flags));
    tcp->window   = htons(65535);
    if (payload_len > 0 && payload) {
        memcpy(pkt + sizeof(struct tcp_hdr), payload, (size_t)payload_len);
    }
    tcp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_TCP, pkt, total);
    tcp_handle_packet(src_ip, dst_ip, pkt, total);
    kfree(pkt);
    return 0;
}


int tcp_listen(int sock, int backlog) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /*
     * FIXED (v4.11.0): P2-61 — refuse a second listener on the same local
     * port.  tcp_find_listener() returns exactly one socket, so the second
     * listener would never be found for an incoming SYN (silently deaf for
     * its whole life).  sys_tcp_listen() maps the failure to EADDRINUSE.
     */
    if (s->local_port != 0) {
        for (struct tcp_socket *o = tcp_sockets_head; o; o = o->next) {
            if (!o->in_use || o == s) continue;
            if (o->state == TCP_LISTEN && o->local_port == s->local_port) {
                spin_unlock(&tcp_lock);
                return -1;   /* EADDRINUSE */
            }
        }
    }

    if (backlog < 0) backlog = 0;
    if (backlog > TCP_BACKLOG_MAX) backlog = TCP_BACKLOG_MAX;
    /* FIXED (v4.6.0): RPT-§11.4 — listen(fd, 0) used to set backlog 0,
     * and the SYN path rejects when pending_count >= backlog, so NO
     * connection could ever be accepted.  Treat 0 as "one pending
     * connection" (the minimum useful backlog) instead. */
    if (backlog == 0) backlog = 1;
    s->backlog = backlog;
    s->pending_count = 0;
    tcp_set_state(s, TCP_LISTEN);

    spin_unlock(&tcp_lock);
    return 0;
}

/* FIXED (v4.3.3): TCP-001 — Accept only ESTABLISHED sockets.
 * Previously accept could return SYN_RECEIVED sockets, where tcp_send
 * is disabled, causing immediate send failure after accept.
 * Now waits for the handshake to complete with a timeout and yields
 * the CPU instead of busy-looping.  Returns -EAGAIN when no pending
 * connections are available (non-blocking). */
int tcp_accept(int sock, uint8_t remote_ip[4], uint16_t *remote_port) {
    int accepted_id = -1;

    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -EINVAL;  /* FIXED (v4.3.3): TCP-001 — return proper errno */
    }

    if (s->state != TCP_LISTEN) {
        spin_unlock(&tcp_lock);
        return -EINVAL;  /* FIXED (v4.3.3): TCP-001 — return proper errno */
    }

    /*
     * FIXED (v4.6.0): RPT-§11.4 — skip stale backlog entries.  A child
     * socket freed by net_poll()/RST left its id in pending_ids[], so the
     * old accept() dequeued a dead id and reported ECONNRESET instead of
     * accepting the next live connection.
     */
    while (s->pending_count > 0) {
        int id = s->pending_ids[0];
        s->pending_count--;
        for (int i = 0; i < s->pending_count; i++) {
            s->pending_ids[i] = s->pending_ids[i + 1];
        }
        struct tcp_socket *accepted = tcp_find_socket(id);
        if (!accepted) continue;
        if (accepted->state == TCP_CLOSED) {
            tcp_socket_free(accepted);
            continue;
        }
        accepted_id = id;
        break;
    }

    if (accepted_id < 0) {
        spin_unlock(&tcp_lock);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: accept sock=%d EAGAIN (no pending)\n", sock);
        }
        return -EAGAIN;  /* FIXED (v4.3.3): TCP-001 — Return EAGAIN instead of blocking */
    }

    /* FIXED (v4.3.3): TCP-001 — Release lock before waiting for ESTABLISHED.
     * We cannot hold the spinlock while calling schedule(). */
    spin_unlock(&tcp_lock);

    /* FIXED (v4.3.3): TCP-001 — Wait for the handshake to complete.
     * The accepted socket may still be in SYN_RECEIVED state.
     * Wait up to 30 seconds for it to reach ESTABLISHED. */
    {
        uint64_t start = get_uptime_ms();
        int established = 0;
        while (get_uptime_ms() - start < 30000) {  /* 30s timeout */
            spin_lock(&tcp_lock);
            struct tcp_socket *accepted = tcp_find_socket(accepted_id);
            if (accepted && accepted->state == TCP_ESTABLISHED) {
                /* Copy remote address while under lock */
                if (remote_ip) memcpy(remote_ip, accepted->remote_ip, 4);
                if (remote_port) *remote_port = accepted->remote_port;
                established = 1;
                spin_unlock(&tcp_lock);
                break;
            }
            if (!accepted || accepted->state == TCP_CLOSED) {
                /* Socket was closed or invalidated */
                spin_unlock(&tcp_lock);
                return -ECONNRESET;
            }
            spin_unlock(&tcp_lock);
            /* FIXED (v4.5.2): P2-TCP-ACCEPT-POLL — poll the network here so
             * the handshake ACK is actually processed.  schedule() alone just
             * yields; with no other task reliably calling net_poll() the
             * accepted socket stayed in SYN_RECEIVED and accept() timed out. */
            net_poll();
            schedule();
        }

        if (!established) {
            /* Timeout — close the socket */
            spin_lock(&tcp_lock);
            struct tcp_socket *accepted = tcp_find_socket(accepted_id);
            if (accepted) {
                accepted->state = TCP_CLOSED;
                tcp_socket_free(accepted);
            }
            spin_unlock(&tcp_lock);
            if (tcp_diag_trace) {
                log_printf(LOG_LEVEL_INFO,
                           "tcpdiag: accept sock=%d timed out waiting for "
                           "ESTABLISHED\n", sock);
            }
            return -ETIMEDOUT;
        }
    }

    if (tcp_diag_trace) {
        log_printf(LOG_LEVEL_INFO, "tcpdiag: accept sock=%d -> child=%d\n",
                   sock, accepted_id);
    }
    return accepted_id;
}

/*
 * FIXED (v4.9.3): NET-SHUTDOWN — shutdown(2) used to ignore `how` entirely
 * and behaved like close() (it even freed the socket for a non-connected
 * descriptor).  The socket-level half-close is now:
 *
 *   SHUT_RD   (0) — stop delivering data.  Buffered bytes are discarded,
 *                   later tcp_recv() returns 0 (EOF), and in-order segments
 *                   that still arrive are ACKed and discarded so the peer is
 *                   not stalled.
 *   SHUT_WR   (1) — queue our FIN exactly once and fail later tcp_send()
 *                   calls with EPIPE.  In FIN_WAIT1/FIN_WAIT2/LAST_ACK the
 *                   FIN is already on the wire, so the flag alone is set.
 *   SHUT_RDWR (2) — both directions.
 *
 * Any other `how` is EINVAL.  A descriptor that is not connected
 * (CLOSED/LISTEN/SYN_SENT/SYN_RECEIVED) is ENOTCONN and is left alone:
 * shutdown() must not release the fd (a following close() still owns it).
 *
 * Known limitations (documented rather than silently accepted): after
 * SHUT_RD the stack keeps ACKing and discarding instead of sending an RST on
 * further data; a FIN is not retransmitted by an independent timer (the
 * existing RTO path only retransmits buffered data); and the syscall layer
 * (kernel/syscall.c) still maps every negative return to ENOTCONN, so the
 * EINVAL above is not visible to user space from there.
 */
int tcp_shutdown(int sock, int how) {
    if (how != 0 && how != 1 && how != 2) {
        return -EINVAL;   /* not SHUT_RD / SHUT_WR / SHUT_RDWR */
    }

    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    int want_rd = (how == 0 || how == 2);
    int want_wr = (how == 1 || how == 2);

    /* shutdown() on a socket that never reached a connected state. */
    if (s->state == TCP_CLOSED || s->state == TCP_LISTEN ||
        s->state == TCP_SYN_SENT || s->state == TCP_SYN_RECEIVED) {
        spin_unlock(&tcp_lock);
        return -ENOTCONN;
    }

    if (want_rd) {
        s->shut_rd = 1;
        /* A read after SHUT_RD returns EOF, so queued data is gone. */
        s->rx_len = 0;
        s->ooo_count = 0;
        s->sack.num_blocks = 0;
    }

    if (want_wr && !s->shut_wr) {
        s->shut_wr = 1;
        if (s->state == TCP_ESTABLISHED) {
            tcp_set_state(s, TCP_FIN_WAIT1);
            /* FIXED (v4.2.1): Hold lock through tcp_send_packet.  (BUG-NET-H2) */
            tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        } else if (s->state == TCP_CLOSE_WAIT) {
            tcp_set_state(s, TCP_LAST_ACK);
            tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        }
        /* FIN_WAIT1/FIN_WAIT2/LAST_ACK/TIME_WAIT already carry/shutdown
         * the send direction; no second FIN may be emitted. */
    }

    spin_unlock(&tcp_lock);
    /* FIXED (v4.11.0): P1-35 — frame the FIN outside tcp_lock. */
    (void)tcp_tx_flush();
    return 0;
}

int tcp_getsockname(int sock, uint8_t local_ip[4], uint16_t *local_port) {
    /* FIXED (v4.2.1): Validate output pointers before use.
     * (BUG-NET-M5) */
    if (!local_ip || !local_port) return -1;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }
    memcpy(local_ip, s->local_ip, 4);
    *local_port = s->local_port;
    spin_unlock(&tcp_lock);
    return 0;
}

int tcp_getpeername(int sock, uint8_t remote_ip[4], uint16_t *remote_port) {
    /* FIXED (v4.2.1): Validate output pointers before use.
     * (BUG-NET-M5) */
    if (!remote_ip || !remote_port) return -1;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }
    memcpy(remote_ip, s->remote_ip, 4);
    *remote_port = s->remote_port;
    spin_unlock(&tcp_lock);
    return 0;
}

/* FIXED (v4.5.2): P2-TCP-CONNSTATE — expose whether the socket finished
 * the 3-way handshake.  http_get() previously polled tcp_getpeername()
 * which returns the peer regardless of state, so it broke out of the wait
 * loop immediately and tcp_send() hit a SYN_SENT socket and returned
 * EAGAIN.  Callers must wait on this instead. */
int tcp_is_connected(int sock) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    int r = (s && (s->state == TCP_ESTABLISHED ||
                   s->state == TCP_CLOSE_WAIT)) ? 1 : 0;
    spin_unlock(&tcp_lock);
    return r;
}

/* FIXED (v4.3.4): TCP-002 — Parse SACK option from TCP header */
/* FIXED (v4.5.0): P0-22 — dropped 'static': net.h declares these as
 * external (tcp_parse_sack/tcp_write_sack/tcp_retransmit_lost/
 * tcp_enter_fast_recovery); 'static follows non-static' was a hard error. */
int tcp_parse_sack(const uint8_t *options, int opt_len,
                   struct tcp_sack_block *blocks, int *num_blocks) {
    if (!num_blocks) return -1;
    *num_blocks = 0;
    if (!options || opt_len <= 0 || !blocks) return 0;

    int pos = 0;
    while (pos < opt_len) {
        uint8_t kind = options[pos];
        if (kind == TCP_OPT_EOL) break;                  /* End of options */
        if (kind == TCP_OPT_NOP) { pos++; continue; }    /* NOP */
        /*
         * FIXED (v4.6.0): RPT-§4.15 — the length byte must exist, the
         * length must be >= 2, and the whole option must fit in opt_len.
         * A malicious option with kind != EOL/NOP and length 0 made
         * `pos += len` a no-op, so this loop (and the SACK_PERM scan in
         * tcp_handle_packet) spun forever with interrupts enabled: one
         * remote packet froze the whole machine.  Also fixes the 1..34
         * byte out-of-bounds read when the option header ran past the
         * end of the TCP header.
         */
        if (pos + 1 >= opt_len) break;
        uint8_t len = options[pos + 1];
        if (len < 2 || pos + len > opt_len) break;

        if (kind == TCP_OPT_SACK && len >= 10) {
            int n = (len - 2) / 8;
            if (n > TCP_MAX_SACK_BLOCKS) n = TCP_MAX_SACK_BLOCKS;
            for (int i = 0; i < n; i++) {
                /* Byte-wise big-endian loads: no unaligned/strict-aliasing
                 * uint32_t pointer dereference on the packet buffer. */
                const uint8_t *b = options + pos + 2 + i * 8;
                blocks[i].left_edge  = ((uint32_t)b[0] << 24) |
                                       ((uint32_t)b[1] << 16) |
                                       ((uint32_t)b[2] << 8)  | b[3];
                blocks[i].right_edge = ((uint32_t)b[4] << 24) |
                                       ((uint32_t)b[5] << 16) |
                                       ((uint32_t)b[6] << 8)  | b[7];
            }
            *num_blocks = n;
        }
        pos += len;   /* strictly advances because len >= 2 */
    }
    return 0;
}

/* FIXED (v4.3.4): TCP-002 — Generate SACK option.
 * FIXED (v4.6.0): RPT-§11.4 — clamp the block count to the 40-byte option
 * space and never write past the caller's buffer. */
int tcp_write_sack(uint8_t *options, struct tcp_sack_state *sack) {
    if (!options || !sack || sack->num_blocks <= 0) return 0;
    int n = sack->num_blocks;
    if (n > TCP_MAX_SACK_BLOCKS) n = TCP_MAX_SACK_BLOCKS;
    int len = 2 + n * 8;
    if (len > 40) return 0;
    options[0] = TCP_OPT_SACK;
    options[1] = (uint8_t)len;
    for (int i = 0; i < n; i++) {
        uint32_t l = sack->blocks[i].left_edge;
        uint32_t r = sack->blocks[i].right_edge;
        uint8_t *b = options + 2 + i * 8;
        b[0] = (uint8_t)(l >> 24); b[1] = (uint8_t)(l >> 16);
        b[2] = (uint8_t)(l >> 8);  b[3] = (uint8_t)l;
        b[4] = (uint8_t)(r >> 24); b[5] = (uint8_t)(r >> 16);
        b[6] = (uint8_t)(r >> 8);  b[7] = (uint8_t)r;
    }
    return len;
}

/* FIXED (v4.3.4): TCP-003 — Retransmit the lost segment starting at 'ack' */
/* P0-22: external per net.h (see note above). */
void tcp_retransmit_lost(struct tcp_socket *sock, uint32_t ack) {
    /*
     * FIXED (v4.6.0): RPT-§11.4 — the old body rewound sock->seq_num to
     * 'ack', corrupting the send stream (the next tcp_send() would reuse
     * sequence numbers).  Retransmission must not move snd_nxt: re-send
     * the buffered bytes starting at snd_una instead.
     */
    if (!sock) return;
    if (seq_lt(ack, sock->snd_una)) return;  /* stale SACK/ACK report */
    tcp_retransmit_snd_una(sock);
}

/* FIXED (v4.3.4): TCP-003 — Enter Fast Recovery on 3 dup ACKs */
/* P0-22: external per net.h (see note above). */
void tcp_enter_fast_recovery(struct tcp_socket *sock) {
    /*
     * FIXED (v4.6.0): RPT-§11.4 — this was an empty stub whose comments
     * claimed the congestion layer handled everything, which it could not:
     * no send path retransmitted anything.  Fast retransmit now actually
     * retransmits the oldest unacknowledged segment; the cwnd/ssthresh
     * transition itself is performed by tcp_cong_on_ack() when it sees the
     * third duplicate ACK (the caller passes the dup counter through).
     */
    if (!sock) return;
    tcp_retransmit_snd_una(sock);
}

static struct tcp_socket *tcp_find_listener(uint16_t port) {
    struct tcp_socket *s;
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use &&
            s->state == TCP_LISTEN &&
            s->local_port == port) {
            return s;
        }
    }
    return NULL;
}

/* ================================================================
 * TCP receive-side helpers (caller holds tcp_lock)
 * ================================================================ */

/* Remove one out-of-order segment entry by index. */
static void tcp_ooo_remove(struct tcp_socket *s, int idx) {
    if (!s->ooo || idx < 0 || idx >= s->ooo_count) return;
    for (int i = idx; i < s->ooo_count - 1; i++) {
        s->ooo[i] = s->ooo[i + 1];
    }
    s->ooo_count--;
}

/* Rebuild the SACK blocks we advertise from the out-of-order store.  We
 * only ever advertise ranges we actually hold.
 * FIXED (v4.6.0): RPT-§11.4 — the old code recorded a SACK block for an
 * out-of-order segment and then discarded the data, so the peer pruned its
 * retransmission queue and left a permanent hole.
 *
 * FIXED (v4.11.0): P1-37 — an entry can be (or become) entirely at or
 * below RCV.NXT while it is still queued (the peer's retransmission moved
 * the cumulative ACK past it).  RFC 2018 requires every advertised block
 * to lie above the cumulative ACK; advertising such a stale block made the
 * peer prune a retransmission it still needed (the audit's "illegal SACK
 * block").  Rebuild now filters by RCV.NXT; the caller also reclaims the
 * stale entries themselves. */
static void tcp_sack_rebuild(struct tcp_socket *s) {
    s->sack.num_blocks = 0;
    /* Never advertise SACK blocks unless the peer permitted SACK. */
    if (!s->sack.sack_ok) return;
    for (int i = 0; i < s->ooo_count && i < TCP_OOO_MAX; i++) {
        uint32_t left = s->ooo[i].seq;
        uint32_t right = left + s->ooo[i].len;
        /* The block must describe data strictly beyond RCV.NXT. */
        if (!seq_gt(right, s->rcv_nxt) || !seq_gt(left, s->rcv_nxt)) continue;
        int merged = 0;
        for (int b = 0; b < s->sack.num_blocks; b++) {
            if (s->sack.blocks[b].right_edge == left) {
                s->sack.blocks[b].right_edge = right;
                merged = 1;
                break;
            }
            if (s->sack.blocks[b].left_edge == right) {
                s->sack.blocks[b].left_edge = left;
                merged = 1;
                break;
            }
        }
        if (!merged && s->sack.num_blocks < TCP_MAX_SACK_BLOCKS) {
            s->sack.blocks[s->sack.num_blocks].left_edge = left;
            s->sack.blocks[s->sack.num_blocks].right_edge = right;
            s->sack.num_blocks++;
        }
    }
}

/* Store an out-of-order segment for later delivery + SACK advertisement.
 * Returns 1 when stored (or already held), 0 when there is no room. */
static int tcp_ooo_store(struct tcp_socket *s, uint32_t seq,
                         const uint8_t *data, int len) {
    if (len <= 0) return 0;
    if (len > TCP_MAX_SEGMENT) len = TCP_MAX_SEGMENT;
    /*
     * FIXED (v4.11.0): P1-37 — only buffer segments that start inside the
     * receive window (RCV.NXT, RCV.NXT + RCV.WND).  Without the bound a
     * peer could park a segment at an arbitrary future sequence number;
     * it would be SACKed (telling the sender those bytes arrived, so it can
     * trim its retransmission queue) but could never become in-order,
     * leaving a permanent hole.  We advertise a fixed 16 KiB receive
     * buffer, so that is the window that applies.
     */
    if (!seq_gt(seq, s->rcv_nxt)) return 0;
    if (!seq_lt(seq, s->rcv_nxt + (uint32_t)tcp_rcv_cap(s))) return 0;
    if (!s->ooo) {
        s->ooo = (struct tcp_ooo_seg *)kmalloc(sizeof(struct tcp_ooo_seg) * TCP_OOO_MAX);
        if (!s->ooo) return 0;
        s->ooo_count = 0;
    }
    /* Duplicate of a range already buffered? */
    for (int i = 0; i < s->ooo_count; i++) {
        if (seq_le(s->ooo[i].seq, seq) &&
            seq_lt(seq, s->ooo[i].seq + s->ooo[i].len)) {
            return 1;
        }
    }
    if (s->ooo_count >= TCP_OOO_MAX) return 0;
    struct tcp_ooo_seg *seg = &s->ooo[s->ooo_count];
    seg->seq = seq;
    seg->len = (uint16_t)len;
    memcpy(seg->data, data, (size_t)len);
    s->ooo_count++;
    tcp_sack_rebuild(s);
    return 1;
}

/* Append in-order data to the receive buffer and drain any contiguous
 * out-of-order segments.  The whole segment must fit: a TCP receiver may
 * not accept half a segment (that would ACK bytes it did not store).
 * Returns the number of in-order bytes accepted (0 = buffer full). */
static int tcp_rx_deliver(struct tcp_socket *s, uint32_t seq,
                          const uint8_t *data, int len) {
    (void)seq;
    if (!s->rx_buf || len <= 0) return 0;
    /* FIXED (v4.11.0): §6.B — SO_RCVBUF bounds the receive window. */
    if (len > tcp_rcv_cap(s) - s->rx_len) return 0;

    memcpy(s->rx_buf + s->rx_len, data, (size_t)len);
    s->rx_len += len;
    s->rcv_nxt += (uint32_t)len;
    s->ack_num = s->rcv_nxt;

    /*
     * Drain the out-of-order store.
     *
     * FIXED (v4.11.0): P1-37 — the old loop only ever removed the entry
     * whose seq was exactly RCV.NXT.  When the peer's timeout retransmitted
     * a segment that covered an OOO entry (or a later in-order segment
     * pushed RCV.NXT past it), the {seq,len} entry stayed queued forever:
     * it occupied one of the 4 OOO slots, and tcp_sack_rebuild() kept
     * advertising it as a SACK block even though it was already ACKed.
     * Every pass now first reclaims entries that are fully or partially
     * covered by RCV.NXT (a partially covered entry keeps only its suffix),
     * then drains entries that became contiguous.
     */
    for (;;) {
        /* 1. Drop/trim entries covered by the cumulative ACK. */
        for (int i = 0; i < s->ooo_count; ) {
            struct tcp_ooo_seg *seg = &s->ooo[i];
            if (seq_ge(s->rcv_nxt, seg->seq)) {
                uint32_t covered = s->rcv_nxt - seg->seq;
                if (covered >= (uint32_t)seg->len) {
                    tcp_ooo_remove(s, i);   /* stale: fully ACKed */
                    continue;               /* same index is the next entry */
                }
                /* Partially covered: keep the still-unacknowledged suffix. */
                int keep = (int)seg->len - (int)covered;
                memmove(seg->data, seg->data + covered, (size_t)keep);
                seg->seq = s->rcv_nxt;
                seg->len = (uint16_t)keep;
            }
            i++;
        }

        /* 2. Drain the entry that is now exactly at RCV.NXT. */
        int idx = -1;
        for (int i = 0; i < s->ooo_count; i++) {
            if (s->ooo[i].seq == s->rcv_nxt) { idx = i; break; }
        }
        if (idx < 0) break;
        struct tcp_ooo_seg *seg = &s->ooo[idx];
        if (seg->len > tcp_rcv_cap(s) - s->rx_len) break;  /* buffer full */
        memcpy(s->rx_buf + s->rx_len, seg->data, seg->len);
        s->rx_len += seg->len;
        s->rcv_nxt += seg->len;
        s->ack_num = s->rcv_nxt;
        tcp_ooo_remove(s, idx);
    }

    tcp_sack_rebuild(s);
    return len;
}

/* Deliver a payload segment on an established connection.  Sends the ACK
 * whose number only covers data actually stored.
 * FIXED (v4.6.0): RPT-§11.4 — the old path copied at most the free buffer
 * space and then ACKed seq+payload_len anyway, silently discarding the
 * remainder while telling the peer it had arrived (permanent, silent data
 * loss whenever the application read slower than the sender sent). */
static void tcp_process_data(struct tcp_socket *s, uint32_t seq,
                             const uint8_t *payload, int payload_len) {
    if (payload_len <= 0) {
        s->ack_num = s->rcv_nxt;
        tcp_send_packet(s, TCP_ACK, NULL, 0);
        return;
    }

    /* FIXED (v4.9.3): NET-SHUTDOWN — the receive side was shut down:
     * consume in-order bytes (so the peer's data is ACKed and its window
     * keeps moving) but never deliver them.  Out-of-order data is simply
     * re-ACKed at the current receive point. */
    if (s->shut_rd) {
        if (seq == s->rcv_nxt) {
            s->rcv_nxt += (uint32_t)payload_len;
        }
        s->ack_num = s->rcv_nxt;
        tcp_send_packet(s, TCP_ACK, NULL, 0);
        return;
    }

    if (seq == s->rcv_nxt) {
        int delivered = tcp_rx_deliver(s, seq, payload, payload_len);
        if (delivered == 0) {
            /* Receive buffer full: reject the segment (no ACK advance) and
             * advertise the remaining window; the peer retransmits later. */
            log_printf(LOG_LEVEL_DEBUG,
                       "tcp: rx buffer full, rejecting %d bytes sock=%d\n",
                       payload_len, s->id);
        }
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: in-order data sock=%d len=%d delivered=%d "
                       "rx_len=%d rcv_nxt=%u\n",
                       s->id, payload_len, delivered, s->rx_len,
                       (unsigned)s->rcv_nxt);
        }
    } else if (seq_gt(seq, s->rcv_nxt)) {
        /* Future data: buffer it only if we can advertise it via SACK. */
        int stored = tcp_ooo_store(s, seq, payload, payload_len);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: OOO data sock=%d seq=%u rcv_nxt=%u len=%d "
                       "stored=%d\n",
                       s->id, (unsigned)seq, (unsigned)s->rcv_nxt,
                       payload_len, stored);
        }
    } else if (tcp_diag_trace) {
        log_printf(LOG_LEVEL_INFO,
                   "tcpdiag: duplicate data sock=%d seq=%u rcv_nxt=%u len=%d\n",
                   s->id, (unsigned)seq, (unsigned)s->rcv_nxt, payload_len);
    }

    s->ack_num = s->rcv_nxt;
    tcp_send_packet(s, TCP_ACK, NULL, 0);
}

/* Process an incoming ACK on an established connection: advances snd_una,
 * removes acknowledged bytes from the retransmission buffer, updates the
 * congestion window and detects duplicate ACKs (fast retransmit).
 * FIXED (v4.6.0): RPT-§11.4 — ACKs used to be recorded without releasing
 * the retransmission buffer, and duplicate ACKs never caused a retransmit.
 *
 * FIXED (v4.9.3): NET-TCP-ACK-RANGE — the ACK is now validated strictly
 * against the outstanding range (snd_una, snd_nxt].  The old code accepted
 * any value above snd_una that did not exceed snd_max, relying on signed
 * RFC-1982 comparisons: an ACK about 2^31 away from snd_una compared as
 * "greater" and moved snd_una backwards, rewinding the send window onto
 * already-ACKed bytes.  Using the unsigned difference instead rejects both
 * behind-snd_una and beyond-snd_nxt ACKs for any 32-bit value.
 * Returns 0 when the ACK is acceptable (a duplicate ACK included) and -1
 * when the whole segment must be dropped (RFC 793 "not acceptable").
 * Caller holds tcp_lock. */
static int tcp_process_ack(struct tcp_socket *s, uint32_t peer_ack,
                           uint16_t window) {
    uint32_t in_flight = s->seq_num - s->snd_una;   /* bytes/FIN in flight */
    uint32_t acked = peer_ack - s->snd_una;

    if (acked > in_flight) {
        /* ACK behind snd_una (huge unsigned difference) or beyond snd_nxt:
         * invalid / forged.  Drop the segment and leave the window alone. */
        log_printf(LOG_LEVEL_DEBUG,
                   "tcp: dropping out-of-window ACK=%u snd_una=%u snd_nxt=%u "
                   "sock=%d\n", peer_ack, s->snd_una, s->seq_num, s->id);
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO,
                       "tcpdiag: drop segment, ACK=%u outside (snd_una=%u, "
                       "snd_nxt=%u] sock=%d\n",
                       (unsigned)peer_ack, (unsigned)s->snd_una,
                       (unsigned)s->seq_num, s->id);
        }
        return -1;
    }
    s->peer_window = window;

    if (acked > 0) {
        if ((int)acked > s->snd_buf_len) acked = (uint32_t)s->snd_buf_len;
        if (s->snd_buf && acked > 0) {
            memmove(s->snd_buf, s->snd_buf + acked,
                    (size_t)(s->snd_buf_len - (int)acked));
            s->snd_buf_len -= (int)acked;
        }
        s->snd_una = peer_ack;
        s->dup_acks = 0;
        s->last_peer_ack = peer_ack;
        /* FIXED (v4.11.0): P1-39 — did the ACK cover the FIN's sequence
         * number?  If so the state machine may stop retransmitting it. */
        if (s->fin_sent && seq_ge(s->snd_una, s->fin_seq + 1)) {
            s->fin_acked = 1;
        }
        /* FIXED (v4.11.0): P2-58 — complete the outstanding RTT sample
         * (Karn's rule: the timer clears measurement state on retransmit,
         * so only clean ACKs update SRTT/RTO). */
        tcp_cong_complete_rtt_measure(s->id, peer_ack);
        tcp_cong_on_ack(s->id, peer_ack, 0);
    } else if (s->snd_buf_len > 0) {
        s->dup_acks++;
        tcp_cong_on_ack(s->id, peer_ack, s->dup_acks);
        if (s->dup_acks == 3) {
            /* Fast retransmit: re-send the oldest unacknowledged segment. */
            tcp_enter_fast_recovery(s);
        }
    } else {
        s->dup_acks = 0;
    }
    return 0;
}

/* Send an RFC-793 RST for a segment that matched no connection. */
static void tcp_send_rst(const uint8_t local_ip[4], uint16_t local_port,
                         const uint8_t peer_ip[4], uint16_t peer_port,
                         uint32_t seq, uint32_t ack, uint8_t flags) {
    struct net_if *iface = net_if_find_by_ip(local_ip);
    if (!iface || !iface->netdev) return;

    uint8_t packet[sizeof(struct tcp_hdr)];
    memset(packet, 0, sizeof(packet));
    struct tcp_hdr *tcp = (struct tcp_hdr *)packet;
    tcp->src_port = htons(local_port);
    tcp->dst_port = htons(peer_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset_flags = htons((uint16_t)((5 << 12) | flags));
    tcp->window = 0;
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    tcp->checksum = tcp_udp_checksum(iface->ip, peer_ip, IP_PROTO_TCP,
                                      packet, (int)sizeof(packet));
    ip_send(peer_ip, IP_PROTO_TCP, packet, (uint16_t)sizeof(packet));
}

static void tcp_handle_packet(const uint8_t src_ip[4],
                               const uint8_t dst_ip[4],
                               const uint8_t *data, int len) {
    if (len < (int)sizeof(struct tcp_hdr)) return;

    const struct tcp_hdr *tcp = (const struct tcp_hdr *)data;
    uint16_t data_offset = (ntohs(tcp->data_offset_flags) >> 12) * 4;
    uint8_t  flags = (uint8_t)(ntohs(tcp->data_offset_flags) & 0x3F);

    if (data_offset < sizeof(struct tcp_hdr) || (int)data_offset > len) return;

    /*
     * FIXED (v4.2.0): Verify TCP checksum on receive.
     * Without this check, forged TCP segments with incorrect checksums
     * would be accepted, allowing attackers to inject spoofed data or
     * RST packets.  The checksum covers the pseudo-header + TCP header
     * + payload.  (Top 10 #4)
     */
    uint16_t received_csum = tcp->checksum;
    /*
     * FIXED (v4.2.3): Compute the TCP checksum over the actual packet
     * data, not a 20-byte stack copy.  Previously, &tcp_copy (sizeof
     * tcp_hdr = 20 bytes) was passed with len (which includes the
     * payload), causing the checksum function to read stack garbage
     * for the payload bytes.  The checksum was effectively random.
     * (BUG-NET-01)
     */
    uint16_t computed_csum;
    {
        /* Build a temporary buffer: pseudo-header (12 bytes) + TCP header + payload */
        struct tcp_pseudo_hdr {
            uint8_t  src_ip[4];
            uint8_t  dst_ip[4];
            uint8_t  zero;
            uint8_t  protocol;
            uint16_t tcp_length;
        } __attribute__((packed)) pseudo;
        memcpy(pseudo.src_ip, src_ip, 4);
        memcpy(pseudo.dst_ip, dst_ip, 4);
        pseudo.zero = 0;
        pseudo.protocol = IP_PROTO_TCP;
        pseudo.tcp_length = htons((uint16_t)len);

        /*
         * FIXED (v4.2.5): BUG-TCP-CSUM-ENDIAN — tcp_udp_checksum() now
         * accumulates 16-bit words in network byte order (RFC 1071) and
         * returns the wire representation; this inline verifier must use
         * the same big-endian word assembly.
         */
        /* Compute checksum: pseudo-header (12) + raw packet data (len) */
        uint32_t sum = 0;
        /* P2-NET-PACKED: byte-wise extraction, no unaligned casts. */
        for (int i = 0; i < 6; i++) {
            const uint8_t *p = (const uint8_t *)&pseudo + (size_t)i * 2;
            sum += ((uint16_t)p[0] << 8) | (uint16_t)p[1];
        }
        /* Add TCP header + payload, skipping the checksum field */
        const uint8_t *bp = (const uint8_t *)data;
        for (int i = 0; i < len / 2; i++) {
            if (i == 8) continue;  /* Skip checksum field (offset 16-17) */
            sum += ((uint16_t)bp[(size_t)i * 2] << 8) |
                   (uint16_t)bp[(size_t)i * 2 + 1];
        }
        if (len & 1) sum += ((uint16_t)data[len - 1]) << 8;
        /* Fold carry */
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        computed_csum = (uint16_t)(~sum);
        /* Convert to the wire representation, matching the sender. */
        computed_csum = (uint16_t)(((computed_csum & 0xFF) << 8) |
                                   ((computed_csum >> 8) & 0xFF));
    }
    /*
     * FIXED (v4.7.0): TCP has no "checksum 0 means not computed" rule —
     * that privilege exists only for UDP over IPv4.  The old condition
     * `received_csum != 0 && computed != received` silently accepted ANY
     * segment whose checksum field was zero (data, RST, FIN, SYN-ACK),
     * which is exactly the injection this check was added to stop.
     * A zero checksum is now rejected, and the RFC 1071 zero/0xFFFF
     * equivalence is applied to the computed value.
     */
    if (received_csum == 0) {
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO, "tcpdiag: drop segment with zero checksum\n");
        }
        return;                       /* invalid TCP checksum: drop */
    }
    {
        uint16_t want = (computed_csum == 0) ? 0xFFFF : computed_csum;
        if (want != received_csum) {
            if (tcp_diag_trace) {
                log_printf(LOG_LEVEL_INFO,
                           "tcpdiag: drop segment with bad checksum "
                           "(want=%04x got=%04x)\n",
                           (unsigned)want, (unsigned)received_csum);
            }
            return;                   /* checksum mismatch: drop */
        }
    }

    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);

    int payload_len = len - (int)data_offset;
    const uint8_t *payload = data + data_offset;

    if (tcp_diag_trace) {
        log_printf(LOG_LEVEL_INFO,
                   "tcpdiag: rx sp=%u dp=%u seq=%u ack=%u fl=%02x plen=%d\n",
                   (unsigned)src_port, (unsigned)dst_port,
                   (unsigned)seq, (unsigned)ntohl(tcp->ack_num),
                   (unsigned)flags, payload_len);
    }

    /* FIXED (v4.3.4): TCP-002 — Parse TCP options (SACK, SACK-permitted,
     * MSS).  FIXED (v4.6.0): RPT-§4.15 — every option must have a length
     * byte, len >= 2, and fit inside opt_len.  The old second scan loop
     * advanced `pos` by the option length without validating it, so a
     * crafted option with length 0 froze the whole machine, and short
     * options let it read up to 34 bytes past the TCP header. */
    int opt_len = (int)data_offset - (int)sizeof(struct tcp_hdr);
    struct tcp_sack_block sack_blocks[TCP_MAX_SACK_BLOCKS];
    int sack_num_blocks = 0;
    int sack_perm_negotiated = 0;
    uint16_t peer_mss = TCP_MAX_SEGMENT;
    if (opt_len > 0) {
        const uint8_t *options = data + sizeof(struct tcp_hdr);
        tcp_parse_sack(options, opt_len, sack_blocks, &sack_num_blocks);
        int pos = 0;
        while (pos < opt_len) {
            uint8_t kind = options[pos];
            if (kind == TCP_OPT_EOL) break;
            if (kind == TCP_OPT_NOP) { pos++; continue; }
            if (pos + 1 >= opt_len) break;
            uint8_t olen = options[pos + 1];
            if (olen < 2 || pos + olen > opt_len) break;
            if (kind == TCP_OPT_MSS && olen == 4) {
                uint16_t m = (uint16_t)(((uint16_t)options[pos + 2] << 8) |
                                        options[pos + 3]);
                if (m >= 64) {
                    peer_mss = (m > TCP_MAX_SEGMENT) ? TCP_MAX_SEGMENT : m;
                }
            } else if (kind == TCP_OPT_SACK_PERM && olen == 2) {
                sack_perm_negotiated = 1;
            } else if (kind == TCP_OPT_SACK) {
                /* Already parsed by tcp_parse_sack(); nothing else here. */
            }
            pos += olen;   /* strictly advances: olen >= 2 */
        }
    }

    spin_lock(&tcp_lock);

    struct tcp_socket *sock = tcp_find_by_addr(src_ip, src_port,
                                                dst_ip, dst_port);
    if (!sock) {
        /* Also try matching by just remote address (for SYN_SENT) */
        struct tcp_socket *ss;
        for (ss = tcp_sockets_head; ss; ss = ss->next) {
            if (ss->in_use &&
                ss->local_port == dst_port &&
                ss->state == TCP_SYN_SENT &&
                memcmp(ss->remote_ip, src_ip, 4) == 0 &&
                ss->remote_port == src_port) {
                sock = ss;
                break;
            }
        }
    }

    if (!sock) {
        if (tcp_diag_trace) {
            log_printf(LOG_LEVEL_INFO, "tcpdiag: no socket match for segment\n");
        }
        /* Check for a listening socket on this port */
        struct tcp_socket *listener = tcp_find_listener(dst_port);
        if (listener && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
            /* Incoming SYN for a listening socket — create a new connection */
            if (listener->pending_count >= listener->backlog) {
                /* FIXED (v4.6.0): RPT-§11.4 — the old code dropped the SYN
                 * silently; send RST so the peer fails fast instead of
                 * retrying a connection we cannot accept. */
                spin_unlock(&tcp_lock);
                tcp_send_rst(dst_ip, dst_port, src_ip, src_port, 0,
                             seq + (uint32_t)payload_len + 1,
                             TCP_RST | TCP_ACK);
                return;
            }

            /* FIXED (v4.2.9): BUG-SYN-FLOOD — Rate limit incoming SYN
             * packets to prevent SYN flood attacks from exhausting the TCP
             * slots.  Allow at most 5 SYN_RECEIVED sockets per poll
             * window.  The counter is reset in net_poll(). */
            if (syn_rate_count >= 5) {
                spin_unlock(&tcp_lock);
                return;
            }
            syn_rate_count++;

            /* Create a new socket for this connection */
            int new_id = tcp_next_id++;
            if (tcp_next_id <= 0) tcp_next_id = 1;

            struct tcp_socket *new_sock = tcp_socket_alloc();
            if (!new_sock) {
                spin_unlock(&tcp_lock);
                return;  /* No memory for a new socket */
            }

            new_sock->id = new_id;
            /*
             * P2-1 (1.0): the accepted socket is bound to the address the
             * peer actually reached (the SYN's destination), not to whatever
             * address the listener happened to have recorded.  Copying
             * listener->local_ip made a 127.0.0.1 connection claim
             * 10.0.2.15, so the client's final ACK matched no socket and the
             * stack answered it with a RST (connect() = ECONNREFUSED).
             */
            memcpy(new_sock->local_ip, dst_ip, 4);
            new_sock->local_port = dst_port;
            memcpy(new_sock->remote_ip, src_ip, 4);
            new_sock->remote_port = src_port;
            new_sock->isn = tcp_get_iss();
            new_sock->seq_num = new_sock->isn;
            new_sock->snd_una = new_sock->isn;
            new_sock->snd_max = new_sock->isn;
            new_sock->ack_num = seq + 1;
            new_sock->rcv_nxt = seq + 1;
            new_sock->last_peer_ack = 0;
            new_sock->peer_mss = peer_mss;
            new_sock->peer_window = ntohs(tcp->window);
            new_sock->sack.sack_ok = sack_perm_negotiated;
            memcpy(new_sock->peer_sack, sack_blocks, sizeof(new_sock->peer_sack));
            new_sock->peer_sack_n = sack_num_blocks;
            tcp_set_state(new_sock, TCP_SYN_RECEIVED);
            /* FIXED (v4.11.0): P2-58 — give the half-open server side a
             * congestion slot so a lost SYN-ACK is retransmitted with RFC
             * 6298 backoff instead of a fixed 1 s retry (the ESTABLISHED
             * path re-initialises it with the real snd_una). */
            tcp_cong_socket_init(new_sock->id);
            tcp_cong_set_initial_snd_una(new_sock->id, new_sock->isn);

            /* Add to listener's pending queue */
            if (listener->pending_count < TCP_BACKLOG_MAX) {
                listener->pending_ids[listener->pending_count++] = new_id;
            }

            /* FIXED (v4.2.7): BUG-TCP-SYNACK-LOCK — the SYN-ACK is built
             * while holding tcp_lock so another CPU cannot modify the socket
             * mid-build.
             * FIXED (v4.11.0): P1-35 follow-up — this early return used to
             * skip tcp_tx_flush(), leaving the SYN-ACK in the deferred queue
             * until some unrelated flush ran.  On SMP that made the handshake
             * need extra net_poll rounds and could leave the peer waiting;
             * flush immediately after dropping the lock, like every other
             * path in this function. */
            tcp_send_packet(new_sock, TCP_SYN | TCP_ACK, NULL, 0);

            spin_unlock(&tcp_lock);
            (void)tcp_tx_flush();
            return;
        }

        /*
         * FIXED (v4.6.0): RPT-§11.4 — generate RST for a segment that
         * matches no connection (RFC 793 §3.4).  The old code had only a
         * comment here ("We can't send RST without a socket, skip"), which
         * let port scanners enumerate listeners silently and left peers
         * retrying forever.
         *   - segment with ACK: RST with seq = their ack, no ACK flag;
         *   - segment without ACK: RST+ACK with seq = 0 and ack covering
         *     the segment (seq + payload + SYN + FIN).
         */
        if (!(flags & TCP_RST)) {
            uint32_t rst_seq = 0;
            uint32_t rst_ack = 0;
            uint8_t  rst_flags = TCP_RST;
            if (flags & TCP_ACK) {
                rst_seq = ntohl(tcp->ack_num);
            } else {
                rst_ack = seq + (uint32_t)payload_len;
                if (flags & TCP_SYN) rst_ack++;
                if (flags & TCP_FIN) rst_ack++;
                rst_flags = TCP_RST | TCP_ACK;
            }
            spin_unlock(&tcp_lock);
            tcp_send_rst(dst_ip, dst_port, src_ip, src_port,
                         rst_seq, rst_ack, rst_flags);
            return;
        }
        spin_unlock(&tcp_lock);
        return;
    }

    /* FIXED (v4.11.0): §6.B — a segment from the peer proves the connection
     * alive; reset SO_KEEPALIVE's idle/probe state. */
    sock->last_activity_ms = get_uptime_ms();
    sock->keepalive_probes = 0;
    sock->keepalive_due_ms = 0;
    if (tcp_diag_trace) {
        log_printf(LOG_LEVEL_INFO,
                   "tcpdiag: match sock=%d state=%d rcv_nxt=%u snd_una=%u\n",
                   sock->id, sock->state, (unsigned)sock->rcv_nxt,
                   (unsigned)sock->snd_una);
    }

    switch (sock->state) {
    case TCP_SYN_SENT:
        if (flags & TCP_RST) {
            /* M2 (RFC 5961): before the connection is synchronised only a
             * RST that acknowledges our SYN may abort it; a bare spoofed
             * RST (no ACK, wrong ACK) is ignored. */
            if ((flags & TCP_ACK) && ntohl(tcp->ack_num) == sock->isn + 1) {
                tcp_socket_free(sock);
            }
            spin_unlock(&tcp_lock);
            break;
        }
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            /*
             * FIXED (v4.6.0): RPT-§11.4 — validate the handshake ACK.
             * It must acknowledge exactly our SYN (isn + 1); the old code
             * accepted any ACK value, so an off-path attacker who only
             * guessed the 4-tuple (possible while the ISN had 16 bits of
             * entropy) could establish/redirect the connection.
             */
            uint32_t peer_ack = ntohl(tcp->ack_num);
            if (peer_ack != sock->isn + 1) {
                log_printf(LOG_LEVEL_DEBUG,
                           "tcp: SYN-ACK with bad ack=%u (want %u) sock=%d\n",
                           peer_ack, sock->isn + 1, sock->id);
                spin_unlock(&tcp_lock);
                break;
            }
            sock->snd_una = peer_ack;
            sock->ack_num = seq + 1;
            sock->rcv_nxt = seq + 1;
            sock->last_peer_ack = peer_ack;
            sock->peer_window = ntohs(tcp->window);
            if (peer_mss >= 64) sock->peer_mss = peer_mss;
            /* FIXED (v4.3.4): TCP-002 — Negotiate SACK */
            sock->sack.sack_ok = sack_perm_negotiated;
            memcpy(sock->peer_sack, sack_blocks, sizeof(sock->peer_sack));
            sock->peer_sack_n = sack_num_blocks;
            if (tcp_socket_ensure_rx(sock) < 0) {
                tcp_socket_free(sock);
                spin_unlock(&tcp_lock);
                break;
            }
            /* FIXED (v4.1.8): Initialize congestion control for the new
             * connection.  (BUG C-7) */
            tcp_cong_socket_init(sock->id);
            tcp_cong_set_initial_snd_una(sock->id, sock->snd_una);
            tcp_set_state(sock, TCP_ESTABLISHED);
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock to
             * prevent use-after-free race on socket.  Only copy sock->id
             * for the log_printf after unlock. */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            {
                int sock_id = sock->id;
                spin_unlock(&tcp_lock);
                log_printf(LOG_LEVEL_DEBUG,
                           "tcp: connection established sock=%d\n", sock_id);
            }
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_RST) {
            /* M2: validate SEG.SEQ against the receive window. */
            int verdict = tcp_rst_verdict(sock, seq, payload_len);
            if (verdict == 1) {
                tcp_socket_free(sock);
            } else if (verdict < 0) {
                tcp_send_packet(sock, TCP_ACK, NULL, 0);  /* challenge ACK */
            }
            spin_unlock(&tcp_lock);
            break;
        }
        if (flags & TCP_ACK) {
            /*
             * FIXED (v4.6.0): RPT-§11.4 — the third handshake ACK must
             * acknowledge our SYN-ACK exactly; anything else gets RST and
             * the half-open socket is dropped (RFC 793 reset semantics).
             */
            uint32_t peer_ack = ntohl(tcp->ack_num);
            if (peer_ack != sock->seq_num) {
                int bad_id = sock->id;   /* save before dropping the lock */
                log_printf(LOG_LEVEL_DEBUG,
                           "tcp: bad handshake ACK=%u want=%u sock=%d\n",
                           peer_ack, sock->seq_num, bad_id);
                spin_unlock(&tcp_lock);
                tcp_send_rst(dst_ip, dst_port, src_ip, src_port, peer_ack, 0,
                             TCP_RST | TCP_ACK);
                /* Re-lock, then drop the half-open socket if still there. */
                spin_lock(&tcp_lock);
                struct tcp_socket *victim = tcp_find_socket(bad_id);
                if (victim) tcp_socket_free(victim);
                spin_unlock(&tcp_lock);
                break;
            }
            sock->snd_una = peer_ack;
            sock->ack_num = seq;
            sock->last_peer_ack = peer_ack;
            sock->peer_window = ntohs(tcp->window);
            if (peer_mss >= 64) sock->peer_mss = peer_mss;
            /* SACK stays negotiated only if the peer's SYN permitted it. */
            if (sack_perm_negotiated) sock->sack.sack_ok = 1;
            if (tcp_socket_ensure_rx(sock) < 0) {
                tcp_socket_free(sock);
                spin_unlock(&tcp_lock);
                break;
            }
            tcp_cong_socket_init(sock->id);
            tcp_cong_set_initial_snd_una(sock->id, sock->snd_una);
            tcp_set_state(sock, TCP_ESTABLISHED);
            {
                int sock_id = sock->id;
                /* The ACK may carry data (TCP Fast Open style); process it
                 * before unlocking. */
                if (payload_len > 0) {
                    tcp_process_data(sock, seq, payload, payload_len);
                }
                spin_unlock(&tcp_lock);
                log_printf(LOG_LEVEL_DEBUG,
                           "tcp: server connection established sock=%d\n", sock_id);
            }
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:   /* data can still arrive after the peer's FIN */
        if (flags & TCP_RST) {
            /* M2: RFC 5961 §3.2 — only an in-order RST resets; an
             * in-window but out-of-order RST gets a challenge ACK and an
             * out-of-window RST is a blind reset attempt and is dropped. */
            int verdict = tcp_rst_verdict(sock, seq, payload_len);
            if (verdict == 1) {
                tcp_socket_free(sock);
            } else if (verdict < 0) {
                tcp_send_packet(sock, TCP_ACK, NULL, 0);  /* challenge ACK */
            }
            spin_unlock(&tcp_lock);
            break;
        }

        /* 1. Process the ACK (advances snd_una, frees retransmit buffer,
         *    feeds congestion control, detects duplicate ACKs).
         *    FIXED (v4.6.0): RPT-§11.4 — the old code only bumped snd_una
         *    and never released the retransmission buffer or ran fast
         *    retransmit.
         *    FIXED (v4.9.3): NET-TCP-ACK-RANGE — an unacceptable ACK drops
         *    the whole segment instead of being recorded. */
        if (flags & TCP_ACK) {
            if (tcp_process_ack(sock, ntohl(tcp->ack_num),
                                ntohs(tcp->window)) != 0) {
                spin_unlock(&tcp_lock);
                break;
            }
        }

        /* 2. Payload BEFORE the FIN.
         *    FIXED (v4.6.0): RPT-§11.4 — the old code handled FIN first, so
         *    the last data segment of a closing peer was discarded and the
         *    ACK carried the wrong sequence number (silent truncation). */
        if (payload_len > 0) {
            tcp_process_data(sock, seq, payload, payload_len);
        }

        /* 3. FIN handling (in-order only). */
        if (flags & TCP_FIN) {
            uint32_t fin_seq = seq + (uint32_t)payload_len;
            if (fin_seq == sock->rcv_nxt) {
                sock->rcv_nxt++;
                sock->ack_num = sock->rcv_nxt;
                sock->fin_received = 1;
                if (sock->state == TCP_ESTABLISHED) {
                    tcp_set_state(sock, TCP_CLOSE_WAIT);
                }
            }
            /* ACK the FIN (or re-ACK the current point for an early FIN). */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
        }
        spin_unlock(&tcp_lock);
        break;

    case TCP_FIN_WAIT1:
        if (flags & TCP_RST) {
            int verdict = tcp_rst_verdict(sock, seq, payload_len);  /* M2 */
            if (verdict == 1) {
                tcp_socket_free(sock);
            } else if (verdict < 0) {
                tcp_send_packet(sock, TCP_ACK, NULL, 0);
            }
            spin_unlock(&tcp_lock);
            break;
        }

        if (flags & TCP_ACK) {
            /* FIXED (v4.9.3): NET-TCP-ACK-RANGE — drop the segment when the
             * ACK is outside (snd_una, snd_nxt]. */
            if (tcp_process_ack(sock, ntohl(tcp->ack_num),
                                ntohs(tcp->window)) != 0) {
                spin_unlock(&tcp_lock);
                break;
            }
        }
        if (payload_len > 0) {
            tcp_process_data(sock, seq, payload, payload_len);
        }

        if (flags & TCP_FIN) {
            /* Our close is complete once the peer's FIN arrives. */
            uint32_t fin_seq = seq + (uint32_t)payload_len;
            if (fin_seq == sock->rcv_nxt) {
                sock->rcv_nxt++;
                sock->fin_received = 1;
            }
            sock->ack_num = sock->rcv_nxt;
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            tcp_set_state(sock, TCP_TIME_WAIT);
        } else if ((flags & TCP_ACK) &&
                   seq_ge(sock->snd_una, sock->seq_num)) {
            /* Our FIN was acknowledged: enter FIN_WAIT2 (peer FIN pending). */
            tcp_set_state(sock, TCP_FIN_WAIT2);
        }
        spin_unlock(&tcp_lock);
        break;

    case TCP_FIN_WAIT2:
        if (flags & TCP_RST) {
            int verdict = tcp_rst_verdict(sock, seq, payload_len);  /* M2 */
            if (verdict == 1) {
                tcp_socket_free(sock);
            } else if (verdict < 0) {
                tcp_send_packet(sock, TCP_ACK, NULL, 0);
            }
            spin_unlock(&tcp_lock);
            break;
        }

        if (flags & TCP_ACK) {
            /* FIXED (v4.9.3): NET-TCP-ACK-RANGE — drop the segment when the
             * ACK is outside (snd_una, snd_nxt]. */
            if (tcp_process_ack(sock, ntohl(tcp->ack_num),
                                ntohs(tcp->window)) != 0) {
                spin_unlock(&tcp_lock);
                break;
            }
        }
        if (payload_len > 0) {
            tcp_process_data(sock, seq, payload, payload_len);
        }
        if (flags & TCP_FIN) {
            uint32_t fin_seq = seq + (uint32_t)payload_len;
            if (fin_seq == sock->rcv_nxt) {
                sock->rcv_nxt++;
                sock->fin_received = 1;
            }
            sock->ack_num = sock->rcv_nxt;
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            tcp_set_state(sock, TCP_TIME_WAIT);
        }
        spin_unlock(&tcp_lock);
        break;

    case TCP_LAST_ACK:
        if (flags & TCP_RST) {
            int verdict = tcp_rst_verdict(sock, seq, payload_len);  /* M2 */
            if (verdict == 1) {
                tcp_socket_free(sock);
            } else if (verdict < 0) {
                tcp_send_packet(sock, TCP_ACK, NULL, 0);
            }
            spin_unlock(&tcp_lock);
            break;
        }
        if ((flags & TCP_ACK) && seq_ge(ntohl(tcp->ack_num), sock->seq_num)) {
            /* Our FIN was acknowledged: the connection is fully closed. */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_TIME_WAIT:
        /* 2*MSL wait; re-ACK a retransmitted FIN, otherwise idle until the
         * reaper in net_poll() frees the socket. */
        if (flags & TCP_FIN) {
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
        }
        spin_unlock(&tcp_lock);
        break;

    case TCP_CLOSED:
        spin_unlock(&tcp_lock);
        break;

    default:
        spin_unlock(&tcp_lock);
        break;
    }

    /* FIXED (v4.11.0): P1-35 — ACKs/RSTs built while handling this segment
     * reach the device only now, with tcp_lock released. */
    (void)tcp_tx_flush();
}

/* ================================================================
 * Loopback Device
 * ================================================================ */
/* FIXED (v4.9.3): NET-RX-MTU — the loopback MTU stays 65536 (legal for a
 * loopback link: it lets local TCP hand 1460-byte segments and larger
 * datagrams to the stack without fragmentation), and the queue now stores
 * each frame in an exactly-sized kmalloc buffer instead of a fixed 2048-byte
 * slot.  The old pair of 16 x 2048-byte slots meant every frame > 2048 bytes
 * was silently truncated yet reported as sent, so a local UDP/TCP transfer
 * larger than the staging slot delivered corrupt data.  Oversized frames are
 * now rejected up front (-EMSGSIZE) and a received frame that does not fit
 * the caller's buffer is dropped with an error instead of being truncated.
 * The receive staging buffer in net_poll_body() is sized for the largest
 * legal Ethernet frame so the "maximum" MTU really is end-to-end usable. */
#define LOOPBACK_MTU  65536
#define LOOPBACK_MAX_FRAME (LOOPBACK_MTU + (int)sizeof(struct eth_hdr))

/* FIXED (v4.2.9): BUG-LOOPBACK — Use a ring buffer queue instead of a
 * single static buffer.  The old design used one buffer that was
 * overwritten by every subsequent send(), causing data loss when
 * multiple packets were sent before being consumed. */
#define LOOPBACK_QUEUE_SIZE 16

static struct {
    uint8_t *data;   /* FIXED (v4.9.3): NET-RX-MTU — owned kmalloc copy */
    int len;
} loopback_queue[LOOPBACK_QUEUE_SIZE];
static int loopback_head = 0;  /* next to dequeue */
static int loopback_tail = 0;  /* next to enqueue */
static int loopback_count = 0;
static spinlock_t loopback_lock;

/*
 * FIXED (v4.11.0): P2-1 SMP regression diagnostic.
 *
 * The loopback self-test failed only on -smp 4 at its data-transfer checks.
 * This dump (called only when a check fails, while tcp_diag_trace is on)
 * reports everything needed to tell the three candidate failure classes
 * apart without a second guess: the send result (tx path), the receive
 * buffer/sequence state of both endpoints (rx/delivery path), and the
 * plumbing counters (deferred TX queue, loopback frame queue, net_poll
 * reentrancy guard — a guard stuck at 1 means every net_poll() call is
 * silently skipped).
 */
static void tcp_loopback_diag(int cs, int srv, int sent, int got,
                              int want, const char *where) {
    log_printf(LOG_LEVEL_ERR,
               "P2-1 diag [%s]: sent=%d got=%d want=%d txq=%d lo_q=%d "
               "netpoll_active=%d\n",
               where, sent, got, want, tcp_txq_count, loopback_count,
               net_poll_active);
    spin_lock(&tcp_lock);
    struct tcp_socket *a = tcp_find_socket(cs);
    struct tcp_socket *b = tcp_find_socket(srv);
    if (a) {
        log_printf(LOG_LEVEL_ERR,
                   "P2-1 diag cs: state=%d isn=%u seq=%u snd_una=%u "
                   "rcv_nxt=%u snbuf=%d rx=%d pw=%u finr=%d fins=%d\n",
                   a->state, (unsigned)a->isn, (unsigned)a->seq_num,
                   (unsigned)a->snd_una, (unsigned)a->rcv_nxt,
                   a->snd_buf_len, a->rx_len, (unsigned)a->peer_window,
                   a->fin_received, a->fin_sent);
    } else {
        log_printf(LOG_LEVEL_ERR, "P2-1 diag cs: socket id=%d is gone\n", cs);
    }
    if (b) {
        log_printf(LOG_LEVEL_ERR,
                   "P2-1 diag srv: state=%d isn=%u seq=%u snd_una=%u "
                   "rcv_nxt=%u snbuf=%d rx=%d pw=%u finr=%d fins=%d\n",
                   b->state, (unsigned)b->isn, (unsigned)b->seq_num,
                   (unsigned)b->snd_una, (unsigned)b->rcv_nxt,
                   b->snd_buf_len, b->rx_len, (unsigned)b->peer_window,
                   b->fin_received, b->fin_sent);
    } else {
        log_printf(LOG_LEVEL_ERR, "P2-1 diag srv: socket id=%d is gone\n", srv);
    }
    spin_unlock(&tcp_lock);
}

static int loopback_send(struct net_device *netdev, const void *data, int len) {
    (void)netdev;
    if (!data || len <= 0) return -EINVAL;
    /* FIXED (v4.9.3): NET-RX-MTU — reject instead of silently truncating. */
    if (len > LOOPBACK_MAX_FRAME) {
        log_printf(LOG_LEVEL_DEBUG,
                   "loopback: dropping oversized frame (%d > %d bytes)\n",
                   len, LOOPBACK_MAX_FRAME);
        return -EMSGSIZE;
    }

    uint8_t *copy = (uint8_t *)kmalloc((size_t)len);
    if (!copy) return -ENOMEM;
    memcpy(copy, data, (size_t)len);

    spin_lock(&loopback_lock);
    if (loopback_count >= LOOPBACK_QUEUE_SIZE) {
        /* Queue full — drop oldest */
        if (loopback_queue[loopback_head].data) {
            kfree(loopback_queue[loopback_head].data);
            loopback_queue[loopback_head].data = NULL;
        }
        loopback_queue[loopback_head].len = 0;
        loopback_head = (loopback_head + 1) % LOOPBACK_QUEUE_SIZE;
        loopback_count--;
    }
    loopback_queue[loopback_tail].data = copy;
    loopback_queue[loopback_tail].len = len;
    loopback_tail = (loopback_tail + 1) % LOOPBACK_QUEUE_SIZE;
    loopback_count++;
    spin_unlock(&loopback_lock);
    return len;
}

static int loopback_recv(struct net_device *netdev, void *buf, int max_len) {
    (void)netdev;
    spin_lock(&loopback_lock);
    if (loopback_count <= 0) {
        spin_unlock(&loopback_lock);
        return 0;
    }
    int frame_len = loopback_queue[loopback_head].len;
    if (frame_len > max_len) {
        /* FIXED (v4.9.3): NET-RX-MTU — a frame that does not fit the
         * caller's buffer is an explicit drop-with-error, never a silent
         * truncation reported as success.  Dequeue it either way so one
         * oversized frame cannot wedge the queue. */
        if (loopback_queue[loopback_head].data) {
            kfree(loopback_queue[loopback_head].data);
            loopback_queue[loopback_head].data = NULL;
        }
        loopback_queue[loopback_head].len = 0;
        loopback_head = (loopback_head + 1) % LOOPBACK_QUEUE_SIZE;
        loopback_count--;
        spin_unlock(&loopback_lock);
        log_printf(LOG_LEVEL_DEBUG,
                   "loopback: dropping frame larger than RX buffer "
                   "(%d > %d bytes)\n", frame_len, max_len);
        return -EMSGSIZE;
    }
    memcpy(buf, loopback_queue[loopback_head].data, (size_t)frame_len);
    kfree(loopback_queue[loopback_head].data);
    loopback_queue[loopback_head].data = NULL;
    loopback_queue[loopback_head].len = 0;
    loopback_head = (loopback_head + 1) % LOOPBACK_QUEUE_SIZE;
    loopback_count--;
    spin_unlock(&loopback_lock);
    return frame_len;
}

static int loopback_up(struct net_device *netdev) {
    netdev->flags |= NETDEV_FLAG_UP;
    return 0;
}

static int loopback_down(struct net_device *netdev) {
    netdev->flags &= ~NETDEV_FLAG_UP;
    return 0;
}

static struct net_device loopback_netdev;

static void loopback_init(void) {
    memset(&loopback_netdev, 0, sizeof(loopback_netdev));

    const char *name = "lo";
    memcpy(loopback_netdev.name, name, strlen(name) + 1);
    loopback_netdev.mtu = LOOPBACK_MTU;
    loopback_netdev.send = loopback_send;
    loopback_netdev.recv = loopback_recv;
    loopback_netdev.up = loopback_up;
    loopback_netdev.down = loopback_down;
    loopback_netdev.priv = NULL;
    loopback_netdev.flags = NETDEV_FLAG_UP;

    netdev_register(&loopback_netdev);

    /* Register loopback as a network interface */
    if (net_if_count < MAX_NET_IF) {
        struct net_if *iface = &net_ifs[net_if_count];
        memset(iface, 0, sizeof(*iface));
        memcpy(iface->name, "lo", 3);
        iface->ip[0] = 127;
        iface->ip[1] = 0;
        iface->ip[2] = 0;
        iface->ip[3] = 1;
        iface->netmask[0] = 255;
        iface->netmask[1] = 0;
        iface->netmask[2] = 0;
        iface->netmask[3] = 0;
        iface->mtu = LOOPBACK_MTU;
        iface->flags = NETIF_FLAG_UP | NETIF_FLAG_RUNNING;
        iface->netdev = &loopback_netdev;
        net_if_count++;
    }

    log_printf(LOG_LEVEL_INFO, "net: loopback interface initialized\n");
}

/* ================================================================
 * Packet Processing
 * ================================================================ */
static void process_eth_frame(struct net_device *netdev,
                               const uint8_t *data, int len) {
    if (len < (int)sizeof(struct eth_hdr)) return;

    const struct eth_hdr *eth = (const struct eth_hdr *)data;
    uint16_t ethertype = ntohs(eth->ethertype);

    const uint8_t *payload = data + sizeof(struct eth_hdr);
    int payload_len = len - (int)sizeof(struct eth_hdr);

    /*
     * FIXED (v4.15.0): P2-12 — 802.1Q / 802.1ad VLAN demux.  Tagged frames
     * reach the driver intact (RX buffers are 1522 bytes); the tag is
     * stripped here so ARP / IPv4 / IPv6 / DHCP above see the inner
     * ethertype, instead of the whole VLAN class being silently dropped.
     * Up to two stacked tags (QinQ) are accepted, then the tag stack ends.
     */
    for (int tags = 0; tags < 2; tags++) {
        if (ethertype != 0x8100 && ethertype != 0x88A8) break;
        if (payload_len < 4) return;      /* truncated tag: drop */
        uint16_t inner = (uint16_t)(((uint16_t)payload[2] << 8) | payload[3]);
        payload += 4;
        payload_len -= 4;
        ethertype = inner;
    }

    switch (ethertype) {
    case ETH_ARP:
        arp_handle_packet(payload, payload_len);
        break;
    case ETH_IPV4:
        ip_handle_packet(netdev, payload, payload_len);
        break;
    case ETH_IPV6:
        /* FIXED (v4.6.0): RPT-§11.5 — pass the frame's source MAC down so
         * NDP/echo replies can cache the peer's hardware address. */
        ipv6_handle_packet(netdev, payload, payload_len, eth->src_mac);
        break;
    default:
        break;
    }
}

/* ================================================================
 * TCP Retransmit Timer
 *
 * FIXED (v4.2.8): BUG-TCP-RETRANSMIT — The retransmit timer was never
 * called from the timer interrupt handler, making TCP retransmission
 * dead code.  This function is called from pit_handler.c on each timer
 * tick.  It walks all TCP sockets and triggers congestion timeout
 * (tcp_cong_on_timeout) for sockets that have been waiting for an ACK
 * longer than their RTO.
 * ================================================================ */
/* FIXED (v4.5.0): P3-TCP-RTO — the retransmit gate used a fixed 100-tick
 * (1 s) timeout; FIXED (v4.11.0): P2-58 it is now the socket's RFC 6298 RTO
 * from tcp_cong_get_rto(). */

/* FIXED (v4.11.0): §6.B — arm an SO_KEEPALIVE probe when the connection has
 * been idle with nothing in flight for the keepalive idle period, and re-arm
 * the next probe on each interval.  Caller holds tcp_lock. */
static void tcp_keepalive_tick(struct tcp_socket *s, uint64_t now_ticks) {
    if (!s->so_keepalive || s->state != TCP_ESTABLISHED) return;
    if (s->snd_buf_len != 0 || s->snd_una != s->seq_num) return;
    uint64_t now_ms = now_ticks * 10u;
    if (s->keepalive_due_ms == 0) {
        if (now_ms - s->last_activity_ms >= TCP_KEEPALIVE_IDLE_MS) {
            s->keepalive_due_ms = now_ms;
            s->need_keepalive = 1;
        }
    } else if (now_ms >= s->keepalive_due_ms) {
        s->need_keepalive = 1;
    }
}

/*
 * FIXED (v4.15.0): P3-19 — zero-window persist timer.
 *
 * When the peer advertises a zero receive window, send() returns EAGAIN and
 * the connection waits for a window-update ACK.  If that ACK is lost, the
 * old code never sent a probe: the socket stayed blocked until the 60 s
 * state reaper.  RFC 1122 §4.2.2.17 requires periodic zero-window probes so
 * the peer re-announces its current window.  Caller holds tcp_lock.
 */
static void tcp_persist_tick(struct tcp_socket *s, uint64_t now_ticks) {
    if ((s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) ||
        s->peer_window != 0) {
        s->persist_due_ms = 0;
        return;
    }
    uint64_t now_ms = now_ticks * 10u;
    if (s->persist_due_ms == 0) {
        s->persist_due_ms = now_ms + TCP_PERSIST_INTERVAL_MS;
    } else if (now_ms >= s->persist_due_ms) {
        s->persist_due_ms = now_ms + TCP_PERSIST_INTERVAL_MS;
        s->need_persist = 1;
    }
}

void tcp_retransmit_timer(void) {
    /*
     * FIXED (v4.5.0): P3-TCP-RTO — previously this called
     * tcp_cong_on_timeout() for EVERY established socket on EVERY tick,
     * so congestion state collapsed continuously regardless of whether
     * anything was outstanding (audit finding).  Now the timeout path
     * only fires when the socket has unacknowledged data (snd_una <
     * seq_num / snd_buf_len > 0) that has been outstanding for at least
     * one RTO.
     *
     * FIXED (v4.5.2): P3-TCP-RTO-LOCK — this runs from the timer IRQ
     * (pit_handler), while tcp_lock is also acquired in task context.  A
     * plain spin_lock() here self-deadlocked whenever the interrupt
     * arrived inside a tcp_lock critical section: the handler spun for a
     * hand-off that could not happen until it returned.  The work is
     * deferrable by definition (the next tick retries), so take the lock
     * with trylock and skip this tick when it is held.
     *
     * FIXED (v4.6.0): RPT-§11.4 — do NOT transmit from interrupt context.
     * tcp_send_packet() reaches kmalloc() and the ARP cache (plain
     * spinlocks), which the interrupted frame may already hold; a timer
     * interrupt in the wrong window would deadlock.  The handler now only
     * flags the socket and the actual retransmission runs from net_poll()
     * in task context.
     *
     * FIXED (v4.11.0): P2-58/P1-39 — the deadline is the socket's own
     * RFC 6298 RTO (SRTT + 4*RTTVAR, exponentially backed off by
     * tcp_cong_on_timeout) instead of a fixed 100 ticks (1 s); and FIN /
     * SYN-ACK segments are now retired by the same timer, so a lost FIN no
     * longer wedges an active close in FIN_WAIT1 for the 60 s reaper.
     */
    if (!spin_trylock(&tcp_lock)) {
        return;
    }
    uint64_t now = perf.uptime_ticks;
    struct tcp_socket *s;
    for (s = tcp_sockets_head; s; s = s->next) {
        if (!s->in_use) continue;

        /* FIXED (v4.11.0): §6.B — keepalive scheduling is independent of the
         * retransmit timer and also applies to a fully idle connection. */
        tcp_keepalive_tick(s, now);
        tcp_persist_tick(s, now);

        /* Cheap eligibility test before touching congestion control. */
        int candidate = 0;
        switch (s->state) {
        case TCP_SYN_SENT:
        case TCP_SYN_RECEIVED:
            candidate = 1;
            break;
        case TCP_ESTABLISHED:
        case TCP_CLOSE_WAIT:
            candidate = (s->snd_buf_len > 0);
            break;
        case TCP_FIN_WAIT1:
        case TCP_LAST_ACK:
            candidate = (s->snd_buf_len > 0) ||
                        (s->fin_sent && !s->fin_acked);
            break;
        default:
            break;
        }
        if (!candidate) continue;

        uint32_t rto_ms = tcp_cong_get_rto(s->id);
        uint64_t rto_ticks = (uint64_t)((rto_ms + 9u) / 10u);  /* 100 Hz */
        if (rto_ticks < 1) rto_ticks = 1;
        if (now - s->last_send_ticks >= rto_ticks) {
            /* Notify congestion control (ssthresh/cwnd + RTO backoff), then
             * defer the actual transmission to task context. */
            tcp_cong_on_timeout(s->id);
            s->need_retransmit = 1;
            s->last_send_ticks = now;  /* avoid re-firing every tick */
        }
    }
    spin_unlock(&tcp_lock);
}

/* ================================================================
 * Main Initialization & Polling
 * ================================================================ */
void net_init(void) {
    log_printf(LOG_LEVEL_INFO, "net: initializing TCP/IP stack\n");

    spin_init(&udp_lock);
    spin_init(&tcp_lock);
    spin_init(&arp_lock);  /* FIXED (v4.2.1): init ARP cache lock (BUG-NET-M6) */
    /* FIXED (v4.11.0): P1-35 — deferred TCP transmit queue. */
    spin_init(&tcp_txq_lock);
    tcp_txq_head = NULL;
    tcp_txq_tail = NULL;
    tcp_txq_count = 0;

    /* FIXED (v4.1.8): Initialize TCP congestion control.
     * Previously, tcp_cong.c was compiled but never called,
     * making congestion control dead code.  (BUG C-7) */
    tcp_cong_init();
    spin_init(&loopback_lock);

    /* AF_UNIX (v4.2.6): Initialize Unix domain socket subsystem */
    unix_init();

    memset(net_ifs, 0, sizeof(net_ifs));
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(arp_outstanding, 0, sizeof(arp_outstanding));  /* FIXED (v4.6.0): RPT-§11.4 */
    memset(udp_sockets, 0, sizeof(udp_sockets));
    tcp_sockets_head = NULL;   /* dynamic pool, initially empty */
    tcp_socket_count = 0;      /* FIXED (v4.6.0): RPT-§11.4 */
    tcp_next_id = 1;
    net_poll_active = 0;       /* FIXED (v4.6.0): RPT-§11.4 — reentrancy guard */
    memset(loopback_queue, 0, sizeof(loopback_queue));
    memset(g_frag_queues, 0, sizeof(g_frag_queues));  /* FIXED (v4.3.4): IPV4-001 */

    /* Initialize loopback */
    loopback_init();

    /* Discover and register network devices */
    struct net_device *netdev = netdev_get_first();
    int eth_count = 0;
    while (netdev) {
        /* Skip loopback (already registered) */
        if (strcmp(netdev->name, "lo") == 0) {
            netdev = netdev->next;
            continue;
        }

        /* Bring the interface up */
        if (netdev->up) {
            netdev->up(netdev);
        }

        if (net_if_count < MAX_NET_IF) {
            struct net_if *iface = &net_ifs[net_if_count];
            memset(iface, 0, sizeof(*iface));

            size_t name_len = strlen(netdev->name);
            if (name_len >= sizeof(iface->name)) name_len = sizeof(iface->name) - 1;
            memcpy(iface->name, netdev->name, name_len);
            iface->name[name_len] = '\0';

            memcpy(iface->mac, netdev->mac, 6);
            iface->mtu = netdev->mtu;

            /* Default IP configuration (10.0.2.15 for QEMU user-mode networking) */
            iface->ip[0] = 10;
            iface->ip[1] = 0;
            iface->ip[2] = 2;
            iface->ip[3] = (uint8_t)(15 + eth_count);

            iface->netmask[0] = 255;
            iface->netmask[1] = 255;
            iface->netmask[2] = 255;
            iface->netmask[3] = 0;

            iface->gateway[0] = 10;
            iface->gateway[1] = 0;
            iface->gateway[2] = 2;
            iface->gateway[3] = 2;

            iface->flags = NETIF_FLAG_UP | NETIF_FLAG_RUNNING;
            iface->netdev = netdev;

            net_if_count++;
            eth_count++;

            log_printf(LOG_LEVEL_INFO,
                       "net: interface '%s' ip=%d.%d.%d.%d mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                       iface->name,
                       iface->ip[0], iface->ip[1], iface->ip[2], iface->ip[3],
                       iface->mac[0], iface->mac[1], iface->mac[2],
                       iface->mac[3], iface->mac[4], iface->mac[5]);
        }

        netdev = netdev->next;
    }

    log_printf(LOG_LEVEL_INFO, "net: initialized %d interface(s)\n", net_if_count);

    /* Initialize DHCP client.
     *
     * FIXED (v4.5.2): V-06 — with no network device there is nothing to
     * send a DISCOVER on.  Starting the client anyway made it retry
     * forever; on the default QEMU machine (no NIC) that produced ~78% of
     * the entire boot log and kept the poll loop busy.  Only start DHCP
     * when there is an interface to configure. */
    if (net_if_count > 0) {
        dhcp_init();
        dhcp_start();
    } else {
        log_printf(LOG_LEVEL_INFO,
                   "net: no interface present, DHCP client not started\n");
    }

    /* Initialize IPv6 stack */
    ipv6_init();

    /* FIXED (v4.2.2): Initialize DNS cache subsystem */
    dns_init();
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.4 — net_poll() reentrancy guard.
 *
 * net_poll() is called from several tasks: the idle loop, the echo
 * server, tcp_accept()'s wait loop, and the DNS/HTTP waiters (plus the
 * syscall recv paths).  Nothing serialised those callers.  Two concurrent
 * calls could (a) pop and re-post the same RX virtqueue buffer, (b) free
 * the same fragment queue twice, (c) run the DHCP state machine twice per
 * tick.  A single atomic guard makes the body single-instance; a
 * concurrent caller returns immediately and retries on its next loop
 * iteration, which every caller already does.
 * ================================================================ */

/* Service retransmissions flagged by the IRQ timer.  Runs in task context:
 * the send path takes kmalloc/ARP locks that must not be acquired in an
 * interrupt context.  The frames are built under tcp_lock and transmitted
 * after it is released (FIXED (v4.11.0): P1-35). */
static void tcp_service_retransmits(void) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_sockets_head;
    while (s) {
        struct tcp_socket *next = s->next;   /* free-safe iteration */
        if (!s->in_use) { s = next; continue; }

        if (s->need_retransmit) {
            s->need_retransmit = 0;
            if (s->state == TCP_SYN_SENT) {
                /* Retransmit the SYN at its ORIGINAL sequence number: after
                 * the first transmit seq_num already moved to isn+1, so a
                 * normal tcp_send_packet() would emit a bogus "SYN at isn+1".
                 * FIXED (v4.6.0): RPT-§11.4. */
                tcp_xmit(s, s->isn, TCP_SYN, NULL, 0, 0);
            } else if (s->state == TCP_SYN_RECEIVED) {
                /* FIXED (v4.11.0): P1-39 — our SYN-ACK can be lost just like
                 * a SYN; re-send it (no advance: it occupies the same
                 * sequence number it always did). */
                tcp_xmit(s, s->isn, TCP_SYN | TCP_ACK, NULL, 0, 0);
            } else if (s->state == TCP_ESTABLISHED ||
                       s->state == TCP_CLOSE_WAIT) {
                if (s->snd_buf_len > 0) tcp_retransmit_snd_una(s);
            } else if (s->state == TCP_FIN_WAIT1 ||
                       s->state == TCP_LAST_ACK) {
                /* FIXED (v4.11.0): P1-39 — retransmit outstanding data first,
                 * then the FIN itself (it is not in snd_buf, so the old data
                 * path never covered it). */
                if (s->snd_buf_len > 0) tcp_retransmit_snd_una(s);
                if (s->fin_sent && !s->fin_acked) {
                    tcp_xmit(s, s->fin_seq, TCP_FIN | TCP_ACK, NULL, 0, 0);
                }
            }
        }

        /*
         * FIXED (v4.11.0): §6.B — send an SO_KEEPALIVE probe.  If the peer
         * has not answered TCP_KEEPALIVE_PROBES consecutive probes the
         * connection is considered dead and is torn down locally (the peer
         * will time out its own side); the descriptor's next read/send
         * reports the reset.
         */
        if (s->need_keepalive) {
            s->need_keepalive = 0;
            if (s->so_keepalive && s->state == TCP_ESTABLISHED &&
                s->snd_buf_len == 0 && s->snd_una == s->seq_num) {
                int dead = (s->keepalive_probes >= TCP_KEEPALIVE_PROBES);
                if (dead) {
                    log_printf(LOG_LEVEL_INFO,
                               "tcp: keepalive failed for sock=%d, closing\n",
                               s->id);
                    tcp_socket_free(s);
                    s = next;
                    continue;
                }
                tcp_xmit(s, s->snd_una - 1, TCP_ACK, NULL, 0, 0);
                s->keepalive_probes++;
                s->keepalive_due_ms = get_uptime_ms() +
                                      TCP_KEEPALIVE_INTERVAL_MS;
            } else {
                /* Traffic resumed: re-arm the idle timer. */
                s->keepalive_due_ms = 0;
                s->keepalive_probes = 0;
            }
        }

        /*
         * FIXED (v4.15.0): P3-19 — send the zero-window probe.  A bare ACK
         * at SND.UNA-1 (a segment the peer has already acknowledged) makes
         * the peer answer with its current window without consuming
         * sequence space; when snd_una is 0 there is nothing to re-ack, so
         * probe at snd_una itself.
         */
        if (s->need_persist) {
            s->need_persist = 0;
            if ((s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) &&
                s->peer_window == 0) {
                uint32_t probe_seq = (s->snd_una != 0) ? (s->snd_una - 1)
                                                       : s->snd_una;
                tcp_xmit(s, probe_seq, TCP_ACK, NULL, 0, 0);
            } else {
                s->persist_due_ms = 0;
            }
        }

        s = next;
    }
    spin_unlock(&tcp_lock);
    (void)tcp_tx_flush();
}

/* Reap sockets that stopped making progress in any non-ESTABLISHED state.
 * FIXED (v4.6.0): RPT-§11.4 — the old loop only reclaimed SYN_RECEIVED and
 * TIME_WAIT (counted in poll cycles), so SYN_SENT / FIN_WAIT1 / FIN_WAIT2 /
 * CLOSE_WAIT / LAST_ACK sockets leaked forever: local programs or induced
 * traffic could exhaust kmalloc. */
static void tcp_reap_states(void) {
    uint64_t now = get_uptime_ms();
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_sockets_head;
    while (s) {
        struct tcp_socket *next = s->next;
        uint64_t age = now - s->state_since_ms;
        uint64_t timeout = 0;
        switch (s->state) {
        case TCP_SYN_SENT:     timeout = TCP_TIMEOUT_SYN_SENT_MS; break;
        case TCP_SYN_RECEIVED: timeout = TCP_TIMEOUT_SYN_RECV_MS; break;
        case TCP_FIN_WAIT1:    timeout = TCP_TIMEOUT_FIN_WAIT1_MS; break;
        case TCP_FIN_WAIT2:    timeout = TCP_TIMEOUT_FIN_WAIT2_MS; break;
        case TCP_LAST_ACK:     timeout = TCP_TIMEOUT_LAST_ACK_MS; break;
        case TCP_TIME_WAIT:    timeout = TCP_TIMEOUT_TIME_WAIT_MS; break;
        case TCP_CLOSE_WAIT:   timeout = TCP_TIMEOUT_CLOSE_WAIT_MS; break;
        default:               break;
        }
        if (timeout != 0 && age > timeout) {
            log_printf(LOG_LEVEL_DEBUG,
                       "tcp: reaping stale state %d sock=%d\n", s->state, s->id);
            tcp_socket_free(s);
            s = next;
            continue;
        }
        s = next;
    }
    spin_unlock(&tcp_lock);
}

/* FIXED (v4.9.3): NET-RX-MTU — the receive staging buffer must be able to
 * hold the largest frame this stack can hand to a driver: the maximum link
 * MTU (65536, used by loopback) plus the 14-byte Ethernet header.  An IPv4
 * datagram is at most 65535 bytes, so this also covers every legal IP frame
 * (65549 bytes).  The old 2048-byte on-stack buffer silently truncated every
 * larger frame: the driver copied min(frame_len, max_len) and reported
 * success, so the upper layers parsed a chopped frame as if it were
 * complete. */
#define NET_RX_FRAME_MAX (65536 + (int)sizeof(struct eth_hdr))

static int net_poll_body(void) {
    /* net_poll() is single-instance (see the reentrancy guard above), so one
     * static buffer is enough and it must not live on the kernel stack: at
     * 64 KiB it would overflow the stack. */
    static uint8_t buf[NET_RX_FRAME_MAX];
    int i;
    int drained = 0;

    /* FIXED (v4.2.9): BUG-SYN-FLOOD — Reset SYN rate limit counter
     * each poll cycle so that the 5-SYN limit is per window. */
    syn_rate_count = 0;

    for (i = 0; i < net_if_count; i++) {
        if (!(net_ifs[i].flags & NETIF_FLAG_UP)) continue;
        if (!net_ifs[i].netdev) continue;

        /* FIXED (v4.6.0): RPT-§11.4 — drain several frames per interface
         * per poll instead of exactly one; a single frame per poll dropped
         * packets as soon as the peer sent faster than the poll rate. */
        for (int k = 0; k < 16; k++) {
            int len = eth_recv(net_ifs[i].netdev, buf, (int)sizeof(buf));
            if (len < 0) {
                /* FIXED (v4.9.3): NET-RX-MTU — an explicitly dropped
                 * oversized frame was already counted/logged by the driver;
                 * keep draining the rest.  Any other driver error ends this
                 * interface's batch (the next poll retries). */
                if (len == -EMSGSIZE) continue;
                break;
            }
            if (len == 0) break;
            /* Validate the driver's length against the staging buffer: a
             * frame larger than this cannot be handled by the stack, so it
             * is an explicit drop rather than a truncated "success". */
            if (len > (int)sizeof(buf)) {
                log_printf(LOG_LEVEL_DEBUG,
                           "net: dropping oversized RX frame (%d > %d bytes)\n",
                           len, (int)sizeof(buf));
                continue;
            }
            process_eth_frame(net_ifs[i].netdev, buf, len);
            drained++;
        }
    }

    /*
     * FIXED (v4.1.8): Periodic ARP cache aging.
     * Invalidate stale entries to prevent using outdated MAC addresses.
     * (H-20: ARP cache no aging)
     */
    arp_cache_age();

    /* FIXED (v4.5.2): P2-ARP-PENDING — drop queued packets whose ARP
     * resolution never completed, so they cannot leak. */
    arp_pending_age();

    /* FIXED (v4.2.9): BUG-IPV6-NEIGH — Age out stale IPv6 neighbor
     * cache entries to prevent the cache from filling up with
     * unreachable hosts. */
    ipv6_neighbor_age();

    /* FIXED (v4.3.4): IPV4-001 — Clean up stale IPv4 fragment queues */
    ipv4_frag_timeout();

    /*
     * FIXED (v4.1.8): Periodic TCP timeout cleanup.
     * FIXED (v4.6.0): RPT-§11.4 — now covers every half-closed/terminal
     * state and services timer-flagged retransmissions.
     */
    tcp_service_retransmits();
    tcp_reap_states();

    /*
     * FIXED (v4.1.9): Periodic DHCP lease renewal check.
     * Called from net_poll() to automatically renew the DHCP lease
     * before it expires.  (H-25: DHCP lease 24h no renewal)
     *
     * FIXED (v4.2.2): dhcp_poll() now also advances the async DHCP
     * state machine (DISCOVER → OFFER → REQUEST → ACK → BOUND)
     * without blocking the kernel.
     */
    dhcp_poll();

    /* M1: tell a parked epoll_wait()/poll() that the receive path ran.
     * Waking only when a frame was actually drained keeps an idle machine
     * from spinning the waiter at the poll rate. */
    if (drained > 0) net_poll_wakeup_all();
    return drained;
}

void net_poll(void) {
    /* Single-instance body (see the guard comment above). */
    if (__atomic_exchange_n(&net_poll_active, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    net_poll_body();
    __atomic_store_n(&net_poll_active, 0, __ATOMIC_RELEASE);
}

/* ================================================================
 * P2-ECHO-SERVER — in-guest echo service on port 7 (TCP + UDP)
 *
 * run.sh forwards host tcp::5555 and udp::5556 to guest port 7, so a
 * host reaches this service via `nc 127.0.0.1 5555` (TCP) or
 * `nc -u 127.0.0.1 5556` (UDP).  This exercises the passive-open path
 * (listen/accept + recvfrom) that stage 1's outbound-only tests did not
 * cover.  Runs as a standalone task so the host can connect any time.
 * ================================================================ */
void echo_server_task(void) {
    log_printf(LOG_LEVEL_INFO, "echo: server starting on port 7 (TCP+UDP)\n");

    int tcp_sock = tcp_socket_create();
    if (tcp_sock >= 0) {
        if (tcp_bind(tcp_sock, 7) != 0 ||
            tcp_listen(tcp_sock, TCP_BACKLOG_MAX) != 0) {
            tcp_close(tcp_sock);
            tcp_sock = -1;
        }
    }

    int udp_sock = udp_socket_create();
    if (udp_sock >= 0) {
        /* FIXED (v4.11.0): P2-59 — a conflicting bind is now reported. */
        if (udp_socket_bind(udp_sock, 7) != 0) {
            log_printf(LOG_LEVEL_WARN, "echo: UDP port 7 already in use\n");
            udp_socket_close(udp_sock);
            udp_sock = -1;
        }
    }

    /*
     * FIXED (v4.7.0): the old server accepted exactly one connection and
     * served it for a fixed 64 scheduling rounds (~1.5-3 s of wall time)
     * before closing it unconditionally.  Both consequences were measured
     * by the 2026-10-24 report: every interactive client was cut after
     * ~2 s, and a client that connected and immediately vanished
     * (half-open/RST) occupied the single accept slot for the whole
     * window, so later clients timed out.
     *
     * The server now keeps up to ECHO_MAX_CONN connections and services
     * them round-robin; a connection ends when the peer closes (FIN/RST),
     * when the socket disappears, or after the idle/absolute timeouts.
     * While all slots are busy the listen backlog holds new SYNs.
     */
    #define ECHO_MAX_CONN   4
    #define ECHO_IDLE_MS    30000ULL     /* no data for 30 s */
    #define ECHO_MAX_MS     300000ULL    /* absolute cap per connection */

    int      conn[ECHO_MAX_CONN];
    uint64_t conn_start[ECHO_MAX_CONN];
    uint64_t conn_last[ECHO_MAX_CONN];
    for (int i = 0; i < ECHO_MAX_CONN; i++) {
        conn[i] = -1;
        conn_start[i] = conn_last[i] = 0;
    }

    uint8_t buf[2048];
    for (;;) {
        net_poll();

        /* 1. Accept into a free slot (never block the acceptor). */
        if (tcp_sock >= 0) {
            int slot = -1;
            for (int i = 0; i < ECHO_MAX_CONN; i++) {
                if (conn[i] < 0) { slot = i; break; }
            }
            if (slot >= 0) {
                uint8_t peer_ip[4];
                uint16_t peer_port;
                int c = tcp_accept(tcp_sock, peer_ip, &peer_port);
                if (c >= 0) {
                    conn[slot] = c;
                    conn_start[slot] = conn_last[slot] = get_uptime_ms();
                    log_printf(LOG_LEVEL_INFO,
                               "echo: TCP connection from %d.%d.%d.%d:%d (slot %d)\n",
                               peer_ip[0], peer_ip[1], peer_ip[2], peer_ip[3],
                               peer_port, slot);
                }
            }
        }

        /* 2. Service every live connection. */
        uint64_t now = get_uptime_ms();
        for (int i = 0; i < ECHO_MAX_CONN; i++) {
            if (conn[i] < 0) continue;
            int n = tcp_recv(conn[i], buf, (int)sizeof(buf));
            if (n < 0) {                       /* socket torn down (RST/close) */
                conn[i] = -1;
                continue;
            }
            if (n > 0) {
                /* FIXED (v4.6.0): RPT-§11.4 - echo until the whole block is
                 * accepted; a partial tcp_send() used to truncate data. */
                int sent = 0;
                for (int spin = 0; sent < n && spin < 1000; spin++) {
                    int r = tcp_send(conn[i], buf + sent, n - sent);
                    if (r > 0) { sent += r; continue; }
                    net_poll();
                    schedule();
                }
                conn_last[i] = now;
                continue;
            }
            if (tcp_peer_closed(conn[i]) ||
                now - conn_last[i] > ECHO_IDLE_MS ||
                now - conn_start[i] > ECHO_MAX_MS) {
                log_printf(LOG_LEVEL_INFO, "echo: closing connection in slot %d\n", i);
                tcp_close(conn[i]);
                conn[i] = -1;
            }
        }

        /* 3. UDP echo: reflect each datagram back to its source. */
        if (udp_sock >= 0) {
            uint8_t src_ip[4];
            uint16_t src_port;
            int n = udp_recvfrom(7, buf, (int)sizeof(buf), src_ip, &src_port);
            if (n > 0) {
                log_printf(LOG_LEVEL_INFO,
                           "echo: UDP %d bytes from %d.%d.%d.%d:%d\n",
                           n, src_ip[0], src_ip[1], src_ip[2], src_ip[3],
                           src_port);
                udp_send(7, src_ip, src_port, buf, (uint16_t)n);
            }
        }

        schedule();
    }
}
