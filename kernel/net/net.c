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
#include "unix.h"        /* AF_UNIX (v4.2.6) */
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
/* tcp_cong_socket_init() is defined in tcp_cong.c (non-static). */
void tcp_cong_socket_init(int sock_id);

/* ================================================================
 * IPv4 Fragmentation & Reassembly
 * ================================================================ */
/* FIXED (v4.3.4): IPV4-001 — IPv4 fragmentation and reassembly.
 * Previously IPv4 had no fragmentation support — packets larger than
 * MTU were silently dropped or truncated.  Now implements:
 *   - Fragmentation: split large packets into MTU-sized fragments
 *   - Reassembly: collect fragments and rebuild the original datagram
 */

#define IPV4_MAX_FRAG_QUEUES 16
#define IPV4_FRAG_TIMEOUT_MS 30000  /* 30 seconds */
#define MTU_MAX 65536

/* FIXED (v4.3.4): IPV4-001 — Fragment queue entry */
struct ipv4_frag_entry {
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t id;
    uint8_t  protocol;
    uint8_t  *data;        /* reassembled data */
    uint16_t total_len;    /* expected total length */
    uint16_t received;     /* bytes received so far */
    uint8_t  *bitmap;      /* received fragment bitmap */
    uint64_t timestamp;    /* for timeout */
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
    if (total_len <= (uint16_t)iface->mtu) {
        return ipv4_send_raw(iface, packet, total_len, dst_ip, proto);
    }

    /* Calculate fragment sizes */
    uint16_t hdr_len = 20;  /* standard IPv4 header */
    uint16_t max_data = (uint16_t)((iface->mtu - hdr_len) & ~7);  /* 8-byte aligned */
    uint16_t data_len = total_len - hdr_len;
    uint16_t offset = 0;
    static uint16_t frag_id = 0;
    uint16_t id = frag_id++;

    struct ipv4_hdr *ip = (struct ipv4_hdr *)packet;

    while (offset < data_len) {
        uint16_t frag_len = (data_len - offset > max_data) ? max_data : (data_len - offset);
        uint8_t more = (offset + frag_len < data_len) ? 0x20 : 0;  /* MF flag */

        /* Build fragment header */
        uint8_t *frag_pkt = (uint8_t *)kmalloc((size_t)iface->mtu);
        if (!frag_pkt) return -ENOMEM;

        struct ipv4_hdr *frag_ip = (struct ipv4_hdr *)frag_pkt;
        memcpy(frag_ip, ip, hdr_len);
        frag_ip->total_len = htons(hdr_len + frag_len);
        frag_ip->flags_frag = htons((offset / 8) | more);
        frag_ip->id = htons(id);
        frag_ip->checksum = 0;
        frag_ip->checksum = ip_checksum(frag_ip, hdr_len);

        /* Copy fragment data */
        memcpy(frag_pkt + hdr_len, packet + hdr_len + offset, frag_len);

        /* Send fragment */
        ipv4_send_raw(iface, frag_pkt, hdr_len + frag_len, dst_ip, proto);
        kfree(frag_pkt);
        offset += frag_len;
    }
    return 0;
}

/* FIXED (v4.3.4): IPV4-001 — Reassemble fragmented IPv4 packets */
static int ipv4_reassemble(struct ipv4_hdr *ip, uint16_t len, uint8_t **out, uint16_t *out_len) {
    uint16_t frag_off = ntohs(ip->flags_frag);
    uint16_t offset = (frag_off & 0x1FFF) * 8;
    uint8_t  mf = (uint8_t)(frag_off & 0x2000);
    uint16_t id = ntohs(ip->id);

    /* Convert src/dst IP to uint32_t for comparison */
    uint32_t src_ip = ((uint32_t)ip->src_ip[0] << 24) | ((uint32_t)ip->src_ip[1] << 16) |
                      ((uint32_t)ip->src_ip[2] << 8)  |  (uint32_t)ip->src_ip[3];
    uint32_t dst_ip = ((uint32_t)ip->dst_ip[0] << 24) | ((uint32_t)ip->dst_ip[1] << 16) |
                      ((uint32_t)ip->dst_ip[2] << 8)  |  (uint32_t)ip->dst_ip[3];

    /* Find or create fragment queue */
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
        /* Allocate new queue */
        for (i = 0; i < IPV4_MAX_FRAG_QUEUES; i++) {
            if (!g_frag_queues[i].in_use) {
                q = &g_frag_queues[i];
                memset(q, 0, sizeof(*q));
                q->src_ip = src_ip;
                q->dst_ip = dst_ip;
                q->id = id;
                q->protocol = ip->protocol;
                q->data = (uint8_t *)kmalloc(65536);  /* max IP packet */
                q->bitmap = (uint8_t *)kmalloc(8192);  /* 65536/8 bits */
                if (!q->data || !q->bitmap) {
                    if (q->data) kfree(q->data);
                    if (q->bitmap) kfree(q->bitmap);
                    q->in_use = 0;
                    return -ENOMEM;
                }
                q->in_use = 1;
                q->timestamp = get_uptime_ms();
                break;
            }
        }
        if (!q) return -ENOMEM;
    }

    /* Copy fragment data */
    uint16_t data_len = (uint16_t)(len - 20);  /* minus IP header */
    if (offset + data_len > 65536) {
        /* Fragment exceeds max IP packet size, drop the queue */
        kfree(q->data);
        kfree(q->bitmap);
        q->in_use = 0;
        return -1;
    }
    memcpy(q->data + offset, ((uint8_t *)ip) + 20, data_len);
    /* Mark bitmap: set bits for received range */
    {
        uint16_t byte_start = offset / 8;
        uint16_t byte_end = (offset + data_len + 7) / 8;
        uint16_t b;
        for (b = byte_start; b < byte_end && b < 8192; b++) {
            q->bitmap[b] = 0xFF;
        }
    }
    q->received += data_len;
    q->timestamp = get_uptime_ms();

    /* If this is the last fragment, record total length */
    if (!mf) {
        q->total_len = offset + data_len;
    }

    /* Check if all fragments received */
    if (q->total_len > 0 && q->received >= q->total_len) {
        *out = q->data;
        *out_len = q->total_len;
        kfree(q->bitmap);
        q->in_use = 0;  /* data buffer is consumed by caller */
        return 0;
    }

    return -EAGAIN;  /* not yet complete */
}

/* FIXED (v4.3.4): IPV4-001 — Clean up stale fragment queues */
static void ipv4_frag_timeout(void) {
    uint64_t now = get_uptime_ms();
    int i;
    for (i = 0; i < IPV4_MAX_FRAG_QUEUES; i++) {
        if (g_frag_queues[i].in_use &&
            now - g_frag_queues[i].timestamp > IPV4_FRAG_TIMEOUT_MS) {
            kfree(g_frag_queues[i].data);
            kfree(g_frag_queues[i].bitmap);
            g_frag_queues[i].in_use = 0;
            log_printf(LOG_LEVEL_DEBUG, "ipv4: frag timeout id=%u\n", g_frag_queues[i].id);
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

static void arp_send_request(struct net_if *iface, const uint8_t target_ip[4]) {
    uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
    uint8_t broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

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
        /* Check if this ARP request is for one of our IPs */
        struct net_if *iface = net_if_find_by_ip(arp->tpa);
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
        /* Cache the mapping */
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
     * FIXED (v4.2.5): BUG-IP-OVERFLOW — When len is near uint16_t max,
     * total = 20 + len could overflow 65535, causing truncation to
     * 65535 but then memcpy(packet+20, data, len) writes past the
     * allocated buffer.  Truncate len first, not total.
     */
    if (len > 65535 - sizeof(struct ipv4_hdr)) {
        len = 65535 - (uint16_t)sizeof(struct ipv4_hdr);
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

    if (len > 65535 - sizeof(struct ipv4_hdr)) {
        len = 65535 - (uint16_t)sizeof(struct ipv4_hdr);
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
            uint8_t *reasm_data = NULL;
            uint16_t reasm_len = 0;
            int rc = ipv4_reassemble((struct ipv4_hdr *)ip, (uint16_t)len,
                                     &reasm_data, &reasm_len);
            if (rc == -EAGAIN) {
                /* Fragment accepted, waiting for more */
                return;
            }
            if (rc != 0 || !reasm_data) {
                /* Reassembly failed or invalid */
                return;
            }
            /* Reassembly complete — dispatch the reassembled packet */
            struct ipv4_hdr *reasm_ip = (struct ipv4_hdr *)reasm_data;
            const uint8_t *payload = reasm_data + 20;
            int payload_len = (int)reasm_len - 20;

            switch (reasm_ip->protocol) {
            case IP_PROTO_ICMP:
                icmp_handle_packet(netdev, reasm_ip->src_ip, payload, payload_len);
                break;
            case IP_PROTO_UDP:
                udp_handle_packet(reasm_ip->src_ip, reasm_ip->dst_ip, payload, payload_len);
                break;
            case IP_PROTO_TCP:
                tcp_handle_packet(reasm_ip->src_ip, reasm_ip->dst_ip, payload, payload_len);
                break;
            default:
                break;
            }
            kfree(reasm_data);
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
        int reply_len = len;
        uint8_t *reply = (uint8_t *)kmalloc((size_t)reply_len);
        if (!reply) return;

        memcpy(reply, data, (size_t)len);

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
    uint8_t  data[UDP_RX_BUF_SIZE];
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
        memset(&udp_sockets[slot], 0, sizeof(udp_sockets[slot]));
    }
    spin_unlock(&udp_lock);
}

/* FIXED (v4.5.1): P1-UDP-BIND — record the bound port in the registry
 * entry so packet delivery can match it. */
void udp_socket_bind(int slot, uint16_t port) {
    if (slot < 0 || slot >= MAX_UDP_SOCKETS) return;
    spin_lock(&udp_lock);
    if (udp_sockets[slot].in_use) udp_sockets[slot].local_port = port;
    spin_unlock(&udp_lock);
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

int udp_send(uint16_t src_port, const uint8_t dst_ip[4],
             uint16_t dst_port, const void *data, uint16_t len) {
    struct net_if *iface = net_if_find_by_ip(dst_ip);
    if (!iface || !iface->netdev) return -1;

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
     * FIXED (v4.1.8): Validate UDP checksum before accepting the packet.
     * A zero checksum means no checksum was computed (allowed in IPv4).
     * (H-19: UDP checksum not validated)
     */
    if (udp->checksum != 0) {
        uint16_t csum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_UDP, data, len);
        if (csum != 0 && csum != 0xFFFF) {
            return;  /* Checksum mismatch, drop silently */
        }
    }

    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t src_port = ntohs(udp->src_port);
    int data_len = len - (int)sizeof(struct udp_hdr);

    spin_lock(&udp_lock);

    int i;
    for (i = 0; i < MAX_UDP_SOCKETS; i++) {
        if (udp_sockets[i].in_use && udp_sockets[i].local_port == dst_port) {
            struct udp_socket *sock = &udp_sockets[i];

            /* FIXED (v4.2.2): Enqueue into circular packet queue.
             * If the queue is full, drop the oldest packet (head)
             * to make room for the new one. */
            if (sock->rx_count >= UDP_RX_QUEUE_SIZE) {
                /* Drop oldest: advance head, marking slot as free */
                sock->rx_queue[sock->rx_head].valid = 0;
                sock->rx_head = (sock->rx_head + 1) % UDP_RX_QUEUE_SIZE;
                sock->rx_count--;
            }

            /* Write new packet at tail position */
            int copy_len = data_len;
            if (copy_len > (int)sizeof(sock->rx_queue[0].data)) {
                copy_len = (int)sizeof(sock->rx_queue[0].data);
            }
            if (copy_len > 0) {
                memcpy(sock->rx_queue[sock->rx_tail].data,
                       data + sizeof(struct udp_hdr), (size_t)copy_len);
            }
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
            memcpy(buf, pkt->data, (size_t)copy_len);
            if (src_ip) memcpy(src_ip, pkt->src_ip, 4);
            if (src_port) *src_port = pkt->src_port;

            /* Mark slot as consumed and advance head */
            pkt->valid = 0;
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
#define TCP_RX_BUF_SIZE 4096
#define TCP_MAX_SEGMENT 1460
#define TCP_BACKLOG_MAX 8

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
    uint32_t ack_num;      /* next expected sequence number */
    uint32_t rcv_nxt;      /* next sequence number expected on recv */
    uint32_t snd_una;      /* FIXED (v4.3.4): TCP-003 — first unacknowledged seq */
    uint8_t  *rx_buf;      /* FIXED (v4.5.1): P2-TCP-DYNAMIC — heap-allocated RX buffer */
    int      rx_len;
    /* FIXED (v4.3.4): TCP-002 — SACK state per connection */
    struct tcp_sack_state sack;
    /* Listen backlog for accept() */
    int      backlog;
    int      pending_count;
    int      pending_ids[TCP_BACKLOG_MAX];  /* IDs of pending connections */
    int      time_wait_count; /* FIXED (v4.1.8): TIME_WAIT cleanup counter */
    int      syn_recv_count;  /* FIXED (v4.1.8): SYN_RECV timeout counter */
    uint64_t last_send_ticks; /* FIXED (v4.5.0): P3-TCP-RTO — uptime ticks of
                               * the last successful transmit (RTO gating). */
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
static uint32_t tcp_iss = 0; /* initial send sequence counter */
static int syn_rate_count = 0;  /* FIXED (v4.2.9): BUG-SYN-FLOOD — per-poll-window SYN counter */

/* Allocate a zeroed socket with its RX buffer and link it into the pool.
 * Caller must hold tcp_lock. */
static struct tcp_socket *tcp_socket_alloc(void) {
    struct tcp_socket *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->rx_buf = kmalloc(TCP_RX_BUF_SIZE);
    if (!s->rx_buf) {
        kfree(s);
        return NULL;
    }
    s->in_use = 1;
    s->next = tcp_sockets_head;
    tcp_sockets_head = s;
    return s;
}

/* Unlink and free a socket (and its RX buffer, and its congestion slot).
 * Caller must hold tcp_lock. */
static void tcp_socket_free(struct tcp_socket *s) {
    if (!s) return;
    struct tcp_socket **pp = &tcp_sockets_head;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp) *pp = s->next;

    /* Release the per-socket congestion-control state. */
    extern void tcp_cong_socket_free(int sock_id);
    tcp_cong_socket_free(s->id);

    if (s->rx_buf) kfree(s->rx_buf);
    kfree(s);
}

/*
 * FIXED (v4.1.8): Use TSC + large increment for better ISN randomness.
 * Previously used fixed increment 0x10000, making sequence numbers
 * completely predictable.  (H-17: TCP ISN predictable)
 */
static uint32_t tcp_get_iss(void) {
    uint32_t tsc_low, tsc_high;
    asm volatile ("rdtsc" : "=a"(tsc_low), "=d"(tsc_high));
    /* Mix TSC into the ISN for unpredictability */
    tcp_iss += 0x10000 + (tsc_low & 0xFFFF);
    if (tcp_iss == 0) tcp_iss = 0x10000;
    return tcp_iss;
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
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use &&
            memcmp(s->local_ip, dst_ip, 4) == 0 &&
            s->local_port == dst_port &&
            memcmp(s->remote_ip, src_ip, 4) == 0 &&
            s->remote_port == src_port) {
            return s;
        }
    }
    return NULL;
}

static int tcp_send_packet(struct tcp_socket *sock, uint8_t flags,
                            const void *data, int data_len) {
    if (data_len < 0) return -1;
    struct net_if *iface = net_if_find_by_ip(sock->remote_ip);
    if (!iface || !iface->netdev) return -1;

    /* FIXED (v4.3.4): TCP-002 — Build TCP options (SACK) */
    uint8_t tcp_opts[40];
    int opt_len = 0;
    if (sock->sack.num_blocks > 0 && (flags & TCP_ACK)) {
        opt_len = tcp_write_sack(tcp_opts, &sock->sack);
    }
    /* Pad to 4-byte boundary with NOPs */
    while (opt_len > 0 && opt_len % 4 != 0) {
        tcp_opts[opt_len++] = TCP_OPT_NOP;
    }

    int data_offset_words = 5 + opt_len / 4;
    int total = (int)(sizeof(struct tcp_hdr) + opt_len + data_len);
    uint8_t *packet = (uint8_t *)kmalloc((size_t)total);
    if (!packet) return -1;

    struct tcp_hdr *tcp = (struct tcp_hdr *)packet;
    tcp->src_port = htons(sock->local_port);
    tcp->dst_port = htons(sock->remote_port);
    tcp->seq_num = htonl(sock->seq_num);
    tcp->ack_num = htonl(sock->ack_num);
    tcp->data_offset_flags = htons((uint16_t)((data_offset_words << 12) | flags));
    tcp->window = htons((uint16_t)(TCP_RX_BUF_SIZE - sock->rx_len));  /* FIXED (v4.2.1): reflect actual free buffer space (BUG-NET-M7) */
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;

    if (opt_len > 0) {
        memcpy(packet + sizeof(struct tcp_hdr), tcp_opts, (size_t)opt_len);
    }
    if (data_len > 0) {
        memcpy(packet + sizeof(struct tcp_hdr) + opt_len, data, (size_t)data_len);
    }

    tcp->checksum = tcp_udp_checksum(iface->ip, sock->remote_ip,
                                      IP_PROTO_TCP, packet, total);

    int ret = ip_send(sock->remote_ip, IP_PROTO_TCP, packet, (uint16_t)total);
    kfree(packet);

    if (ret >= 0 && (flags & (TCP_SYN | TCP_FIN))) {
        sock->seq_num++;
    }
    if (ret >= 0 && data_len > 0) {
        sock->seq_num += (uint32_t)data_len;
    }
    if (ret >= 0) {
        /* FIXED (v4.5.0): P3-TCP-RTO — record transmit time for the
         * retransmit timer's RTO gate. */
        sock->last_send_ticks = perf.uptime_ticks;
    }
    return ret;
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
    s->state = TCP_CLOSED;
    /* FIXED (v4.5.1): P1-SOCKOPT — sensible option defaults */
    s->so_sndbuf = TCP_RX_BUF_SIZE;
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

    s->local_port = port;

    /* FIXED (v4.5.2): P2-TCP-BIND-IFACE — use the first non-loopback
     * UP interface's IP.  The old loop grabbed net_ifs[0] which is
     * loopback (127.0.0.1), so accepted sockets got local_ip 127.0.0.1
     * and never matched the real dest 10.0.2.15 in tcp_find_by_addr(),
     * stalling the passive-open handshake. */
    int i;
    for (i = 0; i < net_if_count; i++) {
        if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev &&
            strcmp(net_ifs[i].name, "lo") != 0) {
            memcpy(s->local_ip, net_ifs[i].ip, 4);
            break;
        }
    }

    spin_unlock(&tcp_lock);
    return 0;
}

int tcp_connect(int sock, const uint8_t dst_ip[4], uint16_t dst_port) {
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
            if ((net_ifs[i].flags & NETIF_FLAG_UP) && net_ifs[i].netdev) {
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
        s->local_port = (uint16_t)(49152 + (sock % 16384));
    }
    memcpy(s->remote_ip, dst_ip, 4);
    s->remote_port = dst_port;

    s->isn = tcp_get_iss();
    s->seq_num = s->isn;
    s->ack_num = 0;
    s->rcv_nxt = 0;
    s->snd_una = s->isn;  /* FIXED (v4.3.4): TCP-003 — init snd_una */
    s->state = TCP_SYN_SENT;

    /* FIXED (v4.2.1): Send SYN while holding tcp_lock to prevent
     * SMP race — tcp_send_packet accesses sock fields that another
     * CPU could modify if we release the lock first.  (BUG-NET-H2)
     * FIXED (v4.5.0): P3-TCP-SYN — propagate SYN send failure instead of
     * swallowing it and returning success (audit finding). */
    int syn_ret = tcp_send_packet(s, TCP_SYN, NULL, 0);
    spin_unlock(&tcp_lock);
    if (syn_ret < 0) {
        s->state = TCP_CLOSED;
        return -1;
    }
    return 0;
}

int tcp_send(int sock, const void *data, int len) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    /* FIXED (v4.2.9): BUG-HTTP-HANDSHAKE — Only allow send() in
     * ESTABLISHED or CLOSE_WAIT states.  Return -EAGAIN so the caller
     * can retry after the 3-way handshake completes. */
    if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) {
        spin_unlock(&tcp_lock);
        return -EAGAIN;
    }

    if (len <= 0) {
        spin_unlock(&tcp_lock);
        return 0;
    }

    int send_len = len;
    if (send_len > TCP_MAX_SEGMENT) send_len = TCP_MAX_SEGMENT;

    /* FIXED (v4.2.1): Hold lock through tcp_send_packet to prevent
     * SMP race on socket fields.  (BUG-NET-H2) */
    int ret = tcp_send_packet(s, TCP_PSH | TCP_ACK, data, send_len);
    spin_unlock(&tcp_lock);
    if (ret < 0) return ret;
    return send_len;
}

int tcp_recv(int sock, void *buf, int max_len) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    if (s->rx_len <= 0) {
        spin_unlock(&tcp_lock);
        return 0;
    }

    int copy_len = s->rx_len;
    if (copy_len > max_len) copy_len = max_len;
    memcpy(buf, s->rx_buf, (size_t)copy_len);

    /* Remove copied data from buffer */
    if (copy_len < s->rx_len) {
        int remaining = s->rx_len - copy_len;
        int j;
        for (j = 0; j < remaining; j++) {
            s->rx_buf[j] = s->rx_buf[copy_len + j];
        }
        s->rx_len = remaining;
    } else {
        s->rx_len = 0;
    }

    spin_unlock(&tcp_lock);
    return copy_len;
}

int tcp_close(int sock) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    if (s->state == TCP_ESTABLISHED) {
        s->state = TCP_FIN_WAIT1;
        /* FIXED (v4.2.1): Hold lock through tcp_send_packet.  (BUG-NET-H2) */
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        return 0;
    }

    if (s->state == TCP_CLOSE_WAIT) {
        s->state = TCP_LAST_ACK;
        /* FIXED (v4.2.1): Hold lock through tcp_send_packet.  (BUG-NET-H2) */
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        return 0;
    }

    if (s->state == TCP_CLOSED) {
        spin_unlock(&tcp_lock);
        return 0;
    }

    spin_unlock(&tcp_lock);
    return -1;
}

int tcp_listen(int sock, int backlog) {
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    if (backlog < 0) backlog = 0;
    if (backlog > TCP_BACKLOG_MAX) backlog = TCP_BACKLOG_MAX;
    s->backlog = backlog;
    s->state = TCP_LISTEN;
    s->pending_count = 0;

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
    int accepted_id;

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

    /* Check for pending connections */
    if (s->pending_count <= 0) {
        spin_unlock(&tcp_lock);
        return -EAGAIN;  /* FIXED (v4.3.3): TCP-001 — Return EAGAIN instead of blocking */
    }

    /* Dequeue the first pending connection */
    accepted_id = s->pending_ids[0];
    s->pending_count--;
    for (int i = 0; i < s->pending_count; i++) {
        s->pending_ids[i] = s->pending_ids[i + 1];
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
            return -ETIMEDOUT;
        }
    }

    return accepted_id;
}

int tcp_shutdown(int sock, int how) {
    (void)how;
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_find_socket(sock);
    if (!s) {
        spin_unlock(&tcp_lock);
        return -1;
    }

    if (s->state == TCP_ESTABLISHED) {
        s->state = TCP_FIN_WAIT1;
        /* FIXED (v4.2.1): Hold lock through tcp_send_packet.  (BUG-NET-H2) */
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        return 0;
    }

    if (s->state == TCP_CLOSE_WAIT) {
        s->state = TCP_LAST_ACK;
        /* FIXED (v4.2.1): Hold lock through tcp_send_packet.  (BUG-NET-H2) */
        tcp_send_packet(s, TCP_FIN | TCP_ACK, NULL, 0);
        spin_unlock(&tcp_lock);
        return 0;
    }

    spin_unlock(&tcp_lock);
    return -1;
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
    *num_blocks = 0;
    int pos = 0;
    while (pos < opt_len) {
        uint8_t kind = options[pos];
        if (kind == 0) break;  /* End of options */
        if (kind == 1) { pos++; continue; }  /* NOP */
        uint8_t len = options[pos + 1];
        if (kind == TCP_OPT_SACK && len >= 10) {
            int n = (len - 2) / 8;
            if (n > TCP_MAX_SACK_BLOCKS) n = TCP_MAX_SACK_BLOCKS;
            for (int i = 0; i < n; i++) {
                blocks[i].left_edge  = ntohl(*(uint32_t *)(options + pos + 2 + i*8));
                blocks[i].right_edge = ntohl(*(uint32_t *)(options + pos + 2 + i*8 + 4));
            }
            *num_blocks = n;
        }
        pos += len;
    }
    return 0;
}

/* FIXED (v4.3.4): TCP-002 — Generate SACK option */
int tcp_write_sack(uint8_t *options, struct tcp_sack_state *sack) {
    if (sack->num_blocks == 0) return 0;
    int len = 2 + sack->num_blocks * 8;
    options[0] = TCP_OPT_SACK;
    options[1] = (uint8_t)len;
    for (int i = 0; i < sack->num_blocks; i++) {
        *(uint32_t *)(options + 2 + i*8)     = htonl(sack->blocks[i].left_edge);
        *(uint32_t *)(options + 2 + i*8 + 4) = htonl(sack->blocks[i].right_edge);
    }
    return len;
}

/* FIXED (v4.3.4): TCP-003 — Retransmit the lost segment starting at 'ack' */
/* P0-22: external per net.h (see note above). */
void tcp_retransmit_lost(struct tcp_socket *sock, uint32_t ack) {
    /* Retransmit data from the requested sequence number.
     * In a full implementation this would walk the send buffer and
     * retransmit the segment.  Here we reset seq_num to the
     * retransmission point so the next send will re-send from there.
     * The congestion control layer (tcp_cong.c) handles cwnd/ssthresh. */
    if (ack < sock->seq_num) {
        sock->seq_num = ack;
    }
}

/* FIXED (v4.3.4): TCP-003 — Enter Fast Recovery on 3 dup ACKs */
/* P0-22: external per net.h (see note above). */
void tcp_enter_fast_recovery(struct tcp_socket *sock) {
    uint32_t mss = (uint32_t)TCP_MAX_SEGMENT;
    /* We use the congestion state from tcp_cong.c via tcp_cong_on_ack.
     * This function is called from tcp_handle_packet when 3 dup ACKs
     * are detected.  It signals the congestion control layer. */
    /* The actual cwnd/ssthresh adjustment is done in tcp_cong_on_ack
     * which already handles the 3-dup-ACK → fast recovery transition. */
    (void)sock;
    (void)mss;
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
    if (received_csum != 0 && computed_csum != received_csum) {
        /* Checksum mismatch — silently drop */
        return;
    }

    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);

    int payload_len = len - (int)data_offset;
    const uint8_t *payload = data + data_offset;

    /* FIXED (v4.3.4): TCP-002 — Parse SACK options if present */
    int opt_len = (int)data_offset - (int)sizeof(struct tcp_hdr);
    struct tcp_sack_block sack_blocks[TCP_MAX_SACK_BLOCKS];
    int sack_num_blocks = 0;
    int sack_perm_negotiated = 0;
    if (opt_len > 0) {
        const uint8_t *options = data + sizeof(struct tcp_hdr);
        tcp_parse_sack(options, opt_len, sack_blocks, &sack_num_blocks);
        /* Also check for SACK-permitted option (kind=4, len=2) */
        int pos = 0;
        while (pos < opt_len) {
            uint8_t kind = options[pos];
            if (kind == 0) break;
            if (kind == 1) { pos++; continue; }
            uint8_t opt_len2 = options[pos + 1];
            if (kind == TCP_OPT_SACK_PERM && opt_len2 == 2) {
                sack_perm_negotiated = 1;
            }
            pos += opt_len2;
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
        /* Check for a listening socket on this port */
        struct tcp_socket *listener = tcp_find_listener(dst_port);
        if (listener && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
            /* Incoming SYN for a listening socket — create a new connection */
            if (listener->pending_count >= listener->backlog) {
                /* Backlog full — drop silently */
                spin_unlock(&tcp_lock);
                return;
            }

            /* FIXED (v4.2.9): BUG-SYN-FLOOD — Rate limit incoming SYN
             * packets to prevent SYN flood attacks from exhausting the
             * 16 TCP slots.  Allow at most 5 SYN_RECEIVED sockets per
             * poll window.  The counter is reset in net_poll(). */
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
            new_sock->state = TCP_SYN_RECEIVED;
            memcpy(new_sock->local_ip, listener->local_ip, 4);
            new_sock->local_port = dst_port;
            memcpy(new_sock->remote_ip, src_ip, 4);
            new_sock->remote_port = src_port;
            new_sock->isn = tcp_get_iss();
            new_sock->seq_num = new_sock->isn;
            new_sock->ack_num = seq + 1;
            new_sock->rcv_nxt = seq + 1;
            new_sock->snd_una = new_sock->isn;  /* FIXED (v4.3.4): TCP-003 */

            /* Add to listener's pending queue */
            if (listener->pending_count < TCP_BACKLOG_MAX) {
                listener->pending_ids[listener->pending_count++] = new_id;
            }

            /* FIXED (v4.2.7): BUG-TCP-SYNACK-LOCK — Send SYN-ACK while
             * holding tcp_lock to prevent SMP race on socket fields.
             * Previously the lock was released before the packet was sent,
             * allowing another CPU to modify the socket state. */
            tcp_send_packet(new_sock, TCP_SYN | TCP_ACK, NULL, 0);

            spin_unlock(&tcp_lock);
            return;
        }

        /* Send RST if no socket found and not a RST itself */
        spin_unlock(&tcp_lock);
        if (!(flags & TCP_RST)) {
            /* We can't send RST without a socket, skip */
        }
        return;
    }

    switch (sock->state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            sock->ack_num = seq + 1;
            sock->rcv_nxt = seq + 1;
            sock->state = TCP_ESTABLISHED;
            /* FIXED (v4.3.4): TCP-002 — Negotiate SACK */
            sock->sack.sack_ok = sack_perm_negotiated;
            /* FIXED (v4.1.8): Initialize congestion control for the new connection.
             * (BUG C-7) */
            /* FIXED (v4.2.3): Call tcp_cong_socket_init() to create the
             * congestion control slot before tcp_cong_on_ack().  Previously
             * the slot was never created, causing tcp_cong_on_ack() to
             * return immediately without doing anything.  (BUG-NET-03) */
            tcp_cong_socket_init(sock->id);
            tcp_cong_on_ack(sock->id, sock->ack_num, 0);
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
        } else if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when RST closes socket */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
            break;
        }
        if (flags & TCP_ACK) {
            /* Third handshake: ACK received, connection established */
            sock->ack_num = seq;
            sock->state = TCP_ESTABLISHED;
            /* FIXED (v4.3.4): TCP-002 — Negotiate SACK */
            sock->sack.sack_ok = sack_perm_negotiated;
            /* FIXED (v4.2.1): Initialize congestion control for server-side
             * connections.  Previously only the client side (SYN_SENT→ESTABLISHED)
             * initialized congestion control.  (BUG-NET-M2) */
            /* FIXED (v4.2.3): Call tcp_cong_socket_init() to create the
             * congestion control slot first.  (BUG-NET-03) */
            tcp_cong_socket_init(sock->id);
            tcp_cong_on_ack(sock->id, sock->ack_num, 0);
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Copy sock->id before unlock */
            {
                int sock_id = sock->id;
                spin_unlock(&tcp_lock);
                log_printf(LOG_LEVEL_DEBUG,
                           "tcp: server connection established sock=%d\n", sock_id);
            }
        } else {
            /*
             * FIXED (v4.2.1): SYN_RECV counter is now incremented ONLY
             * in net_poll() to prevent double-increment from both
             * tcp_handle_packet and net_poll.  (BUG-NET-M1)
             */
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_ESTABLISHED:
        if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when RST closes socket */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
            break;
        }

        /* FIXED (v4.3.4): TCP-003 — Track snd_una from incoming ACKs */
        {
            uint32_t peer_ack = ntohl(tcp->ack_num);
            if (peer_ack > sock->snd_una) {
                sock->snd_una = peer_ack;
            }
        }

        if (flags & TCP_FIN) {
            sock->ack_num = seq + 1;
            sock->state = TCP_CLOSE_WAIT;
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            spin_unlock(&tcp_lock);
            break;
        }

        if (payload_len > 0) {
            /*
             * FIXED (v4.1.8): Validate TCP sequence number before
             * accepting data.  Previously, data was blindly appended
             * without checking seq against rcv_nxt, allowing duplicate
             * or out-of-order segments to corrupt the receive buffer.
             * (BUG C-12)
             *
             * FIXED (v4.3.4): TCP-002 — SACK support for out-of-order data.
             * Instead of silently dropping out-of-order segments, record
             * them as SACK blocks so the sender knows exactly which
             * segments were received.
             */
            if (seq != sock->rcv_nxt) {
                if (seq > sock->rcv_nxt) {
                    /* Out-of-order segment: record as SACK block */
                    if (sock->sack.num_blocks < TCP_MAX_SACK_BLOCKS) {
                        int idx = sock->sack.num_blocks;
                        sock->sack.blocks[idx].left_edge = seq;
                        sock->sack.blocks[idx].right_edge = seq + (uint32_t)payload_len;
                        sock->sack.num_blocks++;
                    }
                }
                /* Send ACK with SACK blocks to inform sender */
                /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock */
                tcp_send_packet(sock, TCP_ACK, NULL, 0);
                /* Clear SACK blocks after sending (they'll be rebuilt if needed) */
                sock->sack.num_blocks = 0;
                spin_unlock(&tcp_lock);
                break;
            }
            /* Accept data */
            int copy_len = payload_len;
            if (copy_len > (int)TCP_RX_BUF_SIZE - sock->rx_len) {
                copy_len = (int)TCP_RX_BUF_SIZE - sock->rx_len;
            }
            if (copy_len > 0) {
                memcpy(sock->rx_buf + sock->rx_len, payload, (size_t)copy_len);
                sock->rx_len += copy_len;
            }
            sock->ack_num = seq + (uint32_t)payload_len;
            sock->rcv_nxt = sock->ack_num;
            /* FIXED (v4.3.4): TCP-002 — Clear SACK blocks on in-order data */
            sock->sack.num_blocks = 0;
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_FIN_WAIT1:
        if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when RST closes socket */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
            break;
        }

        if ((flags & (TCP_FIN | TCP_ACK)) == (TCP_FIN | TCP_ACK)) {
            sock->ack_num = seq + 1;
            sock->state = TCP_TIME_WAIT;
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            spin_unlock(&tcp_lock);
        } else if (flags & TCP_ACK) {
            sock->state = TCP_FIN_WAIT2;
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_FIN_WAIT2:
        if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when RST closes socket */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
            break;
        }

        if (flags & TCP_FIN) {
            sock->ack_num = seq + 1;
            sock->state = TCP_TIME_WAIT;
            /* FIXED (v4.2.8): BUG-TCP-LOCK — Send ACK inside lock */
            tcp_send_packet(sock, TCP_ACK, NULL, 0);
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_CLOSE_WAIT:
        /* Waiting for application to call close */
        spin_unlock(&tcp_lock);
        break;

    case TCP_LAST_ACK:
        if (flags & TCP_RST) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when RST closes socket */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
            break;
        }

        if (flags & TCP_ACK) {
            sock->state = TCP_CLOSED;
            /* FIXED (v4.2.8): BUG-TCP-RST — Clear in_use when connection closes */
            tcp_socket_free(sock);
            spin_unlock(&tcp_lock);
        } else {
            spin_unlock(&tcp_lock);
        }
        break;

    case TCP_TIME_WAIT:
        /*
         * FIXED (v4.2.1): TIME_WAIT counter is now incremented ONLY
         * in net_poll() to prevent double-increment from both
         * tcp_handle_packet and net_poll.  (BUG-NET-M1)
         */
        spin_unlock(&tcp_lock);
        break;

    case TCP_CLOSED:
        spin_unlock(&tcp_lock);
        break;

    default:
        spin_unlock(&tcp_lock);
        break;
    }
}

/* ================================================================
 * Loopback Device
 * ================================================================ */
#define LOOPBACK_MTU  65536

/* FIXED (v4.2.9): BUG-LOOPBACK — Use a ring buffer queue instead of a
 * single static buffer.  The old design used one buffer that was
 * overwritten by every subsequent send(), causing data loss when
 * multiple packets were sent before being consumed. */
#define LOOPBACK_QUEUE_SIZE 16
#define LOOPBACK_BUF_SIZE 2048

static struct {
    uint8_t data[LOOPBACK_BUF_SIZE];
    int len;
} loopback_queue[LOOPBACK_QUEUE_SIZE];
static int loopback_head = 0;  /* next to dequeue */
static int loopback_tail = 0;  /* next to enqueue */
static int loopback_count = 0;
static spinlock_t loopback_lock;

static int loopback_send(struct net_device *netdev, const void *data, int len) {
    (void)netdev;
    spin_lock(&loopback_lock);
    if (loopback_count >= LOOPBACK_QUEUE_SIZE) {
        /* Queue full — drop oldest */
        loopback_head = (loopback_head + 1) % LOOPBACK_QUEUE_SIZE;
        loopback_count--;
    }
    if (len > LOOPBACK_BUF_SIZE) len = LOOPBACK_BUF_SIZE;
    memcpy(loopback_queue[loopback_tail].data, data, (size_t)len);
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
    int copy_len = loopback_queue[loopback_head].len;
    if (copy_len > max_len) copy_len = max_len;
    memcpy(buf, loopback_queue[loopback_head].data, (size_t)copy_len);
    loopback_head = (loopback_head + 1) % LOOPBACK_QUEUE_SIZE;
    loopback_count--;
    spin_unlock(&loopback_lock);
    return copy_len;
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

    switch (ethertype) {
    case ETH_ARP:
        arp_handle_packet(payload, payload_len);
        break;
    case ETH_IPV4:
        ip_handle_packet(netdev, payload, payload_len);
        break;
    case ETH_IPV6:
        ipv6_handle_packet(netdev, payload, payload_len);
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
/* FIXED (v4.5.0): P3-TCP-RTO — minimum retransmit timeout in timer ticks
 * (100 Hz → 100 ticks = 1 second). */
#define TCP_RTO_MIN_TICKS 100

void tcp_retransmit_timer(void) {
    /*
     * FIXED (v4.5.0): P3-TCP-RTO — previously this called
     * tcp_cong_on_timeout() for EVERY established socket on EVERY tick,
     * so congestion state collapsed continuously regardless of whether
     * anything was outstanding (audit finding).  Now the timeout path
     * only fires when the socket has unacknowledged data (snd_una <
     * seq_num) that has been outstanding for at least one RTO.
     */
    uint64_t now = perf.uptime_ticks;
    spin_lock(&tcp_lock);
    struct tcp_socket *s;
    for (s = tcp_sockets_head; s; s = s->next) {
        if (s->in_use &&
            s->state == TCP_ESTABLISHED &&
            s->snd_una < s->seq_num &&
            now - s->last_send_ticks >= TCP_RTO_MIN_TICKS) {
            /*
             * Notify congestion control of a timeout.  This triggers
             * exponential RTO backoff and cwnd reset.  The actual
             * retransmission is driven by the application or by the
             * next ACK-triggered send.
             */
            tcp_cong_on_timeout(s->id);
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

    /* FIXED (v4.1.8): Initialize TCP congestion control.
     * Previously, tcp_cong.c was compiled but never called,
     * making congestion control dead code.  (BUG C-7) */
    tcp_cong_init();
    spin_init(&loopback_lock);

    /* AF_UNIX (v4.2.6): Initialize Unix domain socket subsystem */
    unix_init();

    memset(net_ifs, 0, sizeof(net_ifs));
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(udp_sockets, 0, sizeof(udp_sockets));
    tcp_sockets_head = NULL;   /* dynamic pool, initially empty */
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

    /* Initialize DHCP client */
    dhcp_init();

    /* Initialize IPv6 stack */
    ipv6_init();

    /* FIXED (v4.2.2): Initialize DNS cache subsystem */
    dns_init();

    /*
     * FIXED (v4.2.2): Use dhcp_start() instead of dhcp_run().
     * dhcp_start() initiates the async DHCP state machine without
     * blocking.  The state machine is advanced by dhcp_poll() which
     * is called from net_poll() in the main loop.
     */
    dhcp_start();
}

void net_poll(void) {
    uint8_t buf[2048];
    int i;

    /* FIXED (v4.2.9): BUG-SYN-FLOOD — Reset SYN rate limit counter
     * each poll cycle so that the 5-SYN limit is per window. */
    syn_rate_count = 0;

    for (i = 0; i < net_if_count; i++) {
        if (!(net_ifs[i].flags & NETIF_FLAG_UP)) continue;
        if (!net_ifs[i].netdev) continue;

        int len = eth_recv(net_ifs[i].netdev, buf, (int)sizeof(buf));
        if (len > 0) {
            process_eth_frame(net_ifs[i].netdev, buf, len);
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
     * Clean up expired SYN_RECV and TIME_WAIT sockets to prevent
     * resource exhaustion.  (BUG C-10, C-11)
     */
    spin_lock(&tcp_lock);
    struct tcp_socket *s = tcp_sockets_head;
    while (s) {
        struct tcp_socket *next = s->next;
        if (s->state == TCP_SYN_RECEIVED) {
            s->syn_recv_count++;
            if (s->syn_recv_count > 500) {
                log_printf(LOG_LEVEL_DEBUG, "tcp: SYN_RECV timeout sock=%d\n", s->id);
                tcp_socket_free(s);
                s = next;
                continue;
            }
        }
        /*
         * FIXED (v4.1.8): Also clean up TIME_WAIT sockets.
         * (C-10: TIME_WAIT never cleaned)
         */
        if (s->state == TCP_TIME_WAIT) {
            s->time_wait_count++;
            if (s->time_wait_count > 1000) {
                tcp_socket_free(s);
                s = next;
                continue;
            }
        }
        s = next;
    }
    spin_unlock(&tcp_lock);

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
        udp_socket_bind(udp_sock, 7);
    }

    uint8_t buf[2048];
    for (;;) {
        net_poll();

        /* TCP echo: accept one connection and echo it for a bounded
         * number of rounds, then close. */
        if (tcp_sock >= 0) {
            uint8_t peer_ip[4];
            uint16_t peer_port;
            int conn = tcp_accept(tcp_sock, peer_ip, &peer_port);
            if (conn >= 0) {
                log_printf(LOG_LEVEL_INFO,
                           "echo: TCP connection from %d.%d.%d.%d:%d\n",
                           peer_ip[0], peer_ip[1], peer_ip[2], peer_ip[3],
                           peer_port);
                for (int round = 0; round < 64; round++) {
                    net_poll();
                    int n = tcp_recv(conn, buf, (int)sizeof(buf));
                    if (n > 0) {
                        tcp_send(conn, buf, n);
                    }
                    schedule();
                }
                tcp_close(conn);
            }
        }

        /* UDP echo: reflect each datagram back to its source. */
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