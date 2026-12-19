/*
 * dhcp.c - DHCP Client (RFC 2131)
 *
 * FIXED (v4.2.2): Converted to async state machine.  The old dhcp_run()
 * used blocking retry loops in dhcp_handle_offer() and dhcp_handle_ack()
 * which called net_poll()/udp_recvfrom() synchronously, blocking the
 * entire kernel during boot.  Now dhcp_start() initiates the state
 * machine and dhcp_poll() advances it from net_poll() without blocking.
 */

#include "net.h"
#include "log.h"
#include "string.h"
#include "../mem.h"
#include "../perf.h"
#include "../aslr.h"   /* FIXED (v4.6.0): RPT-§11.5 — CSPRNG XIDs */
#include <stdint.h>

/* Byte order conversion (local, same as net.c) */
static inline uint16_t ntohs(uint16_t n) {
    return ((n & 0xFF) << 8) | ((n & 0xFF00) >> 8);
}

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

/*
 * FIXED (v4.2.2): Async DHCP state machine states.
 * The old code used a single synchronous dhcp_run() that blocked
 * the kernel.  Now dhcp_poll() advances through these states
 * without blocking, called periodically from net_poll().
 */
enum dhcp_state {
    DHCP_IDLE,           /* Not started */
    DHCP_DISCOVER_SENT,  /* DISCOVER sent, awaiting OFFER */
    DHCP_WAIT_OFFER,     /* Actively waiting for OFFER */
    DHCP_REQUEST_SENT,   /* REQUEST sent, awaiting ACK */
    DHCP_WAIT_ACK,       /* Actively waiting for ACK */
    DHCP_BOUND,          /* Configured with IP */
    /* FIXED (v4.3.3): DHCP-001 — RENEWING state: T1 expired,
     * unicast REQUEST to original server to extend lease. */
    DHCP_RENEW_SENT,     /* RENEW REQUEST unicast sent */
    DHCP_WAIT_RENEW,     /* Actively waiting for RENEW ACK */
    /* FIXED (v4.2.7): BUG-DHCP-REBIND — REBINDING state: T2 expired,
     * broadcast REQUEST to any server (not just original).  Prevents
     * premature IP release.  Only goes to INIT/ERROR if REBIND fails. */
    DHCP_REBIND_SENT,    /* REBIND REQUEST broadcast sent */
    DHCP_WAIT_REBIND,    /* Actively waiting for REBIND ACK */
    DHCP_ERROR,          /* Failed, will retry after delay */
    /* FIXED (v4.5.2): V-06 — terminal state.  Without it a machine with no
     * DHCP server retried forever, spamming the serial log (77% of the boot
     * log in the v3 audit) and spinning the poll loop.  Once the bounded
     * retry budget is exhausted we stop here until something explicitly
     * restarts the client. */
    DHCP_GAVE_UP
};

/* DHCP client state */
static uint32_t dhcp_xid = 0;
static uint8_t  dhcp_offered_ip[4];
static uint8_t  dhcp_server_ip[4];
static int      dhcp_initialized = 0;

/* FIXED (v4.5.2): P2-DHCP-SOCK — the client never bound a UDP socket to
 * port 68, so udp_handle_packet() had no matching socket to enqueue
 * OFFER/ACK into and every reply was silently dropped (RX worked, DHCP
 * still timed out).  Hold the socket slot for the lifetime of the client. */
static int      dhcp_sock = -1;

/*
 * FIXED (v4.2.2): Async state machine tracking.
 */
static enum dhcp_state dhcp_state = DHCP_IDLE;
static int  dhcp_retry_count = 0;       /* Number of retries in current state */
static int  dhcp_timeout_ticks = 0;     /* Poll ticks elapsed in current state */

/*
 * FIXED (v4.2.2): Async DHCP timeout / retry configuration.
 * Timeouts are measured in poll ticks (each call to dhcp_poll() = 1 tick).
 * Assuming net_poll() is called roughly every ~10ms, 500 ticks ≈ 5 seconds.
 * The timeout doubles on each retry (exponential backoff per RFC 2131).
 */
#define DHCP_POLL_TIMEOUT_BASE  500
#define DHCP_MAX_RETRIES        3
#define DHCP_ERROR_RETRY_DELAY  2000   /* Wait ~20s before retrying after error */

/* FIXED (v4.5.2): V-06 — bounded overall retry budget.  After this many
 * full error cycles the client parks in DHCP_GAVE_UP instead of retrying
 * for the lifetime of the machine. */
#define DHCP_MAX_ERROR_CYCLES   2
static int dhcp_error_cycles = 0;

/* FIXED (v4.6.0): RPT-§11.5 — minimum acceptable lease (seconds).
 * A DHCP server answering with lease time 0 (or an absurdly short lease)
 * used to make T1/T2/expiry all equal to "now": the client released its
 * address immediately and restarted DORA in a tight loop, i.e. a remote
 * self-DoS.  RFC 2131 has no zero-length lease; clamp to a usable value. */
#define DHCP_MIN_LEASE_SECONDS  60
#define DHCP_INFINITE_LEASE     0xFFFFFFFFu

/*
 * FIXED (v4.1.9): DHCP lease renewal support.
 * Tracks lease expiry time and automatically renews before expiry.
 * Without renewal, the IP becomes invalid after the lease period
 * (typically 24 hours).  (H-25: DHCP lease 24h no renewal)
 */
static uint64_t dhcp_lease_expiry = 0;   /* Tick-based expiry timestamp (perf.uptime_ticks) */
static uint32_t dhcp_lease_seconds = 0;  /* lease duration in seconds */
static int      dhcp_configured = 0;      /* 1 when DHCP ACK received */

/* FIXED (v4.3.3): DHCP-001 — Track T1 (renew) and T2 (rebind) times.
 * T1 = 50% of lease, unicast REQUEST to original server.
 * T2 = 87.5% of lease, broadcast REQUEST to any server.
 * Previously only T1 was tracked as dhcp_lease_expiry, and it
 * directly triggered REBIND, skipping RENEW entirely. */
static uint64_t dhcp_renew_time = 0;     /* T1: unicast renew time (ticks) */
static uint64_t dhcp_rebind_time = 0;    /* T2: broadcast rebind time (ticks) */

/*
 * FIXED (v4.2.3): Use system tick counter (perf.uptime_ticks) instead
 * of raw TSC for lease expiry.  The TSC frequency varies across CPUs
 * (1-5 GHz), making the hardcoded 1 GHz estimate inaccurate by up to
 * 5x.  System ticks are calibrated to 100 Hz and provide a reliable
 * time source.  (BUG-NET-02)
 */
#define DHCP_TICKS_PER_SEC  100  /* System tick rate is 100 Hz */

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — transaction-id generation.
 *
 * The XID must be unpredictable (it is the only anti-spoofing token in
 * DHCP) and fresh for every transaction.  The old code derived it once
 * from the low TSC at init and reused it for all subsequent DORA cycles,
 * so an off-path attacker could inject OFFER/ACK for any transaction.
 * ================================================================ */
static void dhcp_new_xid(void) {
    uint32_t xid = 0;
    if (chacha20_random_bytes((uint8_t *)&xid, sizeof(xid)) != 0 || xid == 0) {
        uint32_t tsc_low, tsc_high;
        asm volatile ("rdtsc" : "=a"(tsc_low), "=d"(tsc_high));
        uint64_t mix = ((uint64_t)tsc_high << 32) | tsc_low;
        mix ^= mix >> 33;
        mix *= 0xff51afd7ed558ccdULL;
        mix ^= mix >> 33;
        xid = (uint32_t)mix;
        if (xid == 0) xid = 0xA5A5A5A5u;
    }
    dhcp_xid = xid;
}

/* ================================================================
 * dhcp_init
 * ================================================================ */
/*
 * FIXED (v4.1.7): Removed auto-run of dhcp_run() from dhcp_init().
 * Previously, dhcp_init() would call dhcp_run() internally if any
 * network interface was available, AND net_init() would also call
 * dhcp_run() explicitly.  This caused duplicate DHCP DISCOVER
 * packets to be sent on every boot.  (BUG N5)
 *
 * dhcp_init() now only initializes the DHCP client state.
 * The caller (net_init()) is responsible for calling dhcp_start()
 * to start the DHCP state machine.
 *
 * FIXED (v4.2.2): dhcp_init() now also resets the async state machine
 * to DHCP_IDLE so that dhcp_start() can be called safely.
 */
int dhcp_init(void) {
    /*
     * FIXED (v4.1.8): Use a random XID instead of fixed 0x12345678.
     * FIXED (v4.6.0): RPT-§11.5 — CSPRNG-based, and refreshed per
     * transaction in dhcp_start().
     */
    dhcp_new_xid();
    memset(dhcp_offered_ip, 0, 4);
    memset(dhcp_server_ip, 0, 4);
    dhcp_initialized = 1;

    /* FIXED (v4.5.2): P2-DHCP-SOCK — bind a UDP socket to the client port
     * so the RX path delivers OFFER/ACK into our receive queue.
     * FIXED (v4.11.0): P2-59 — udp_socket_bind() now reports a conflicting
     * binding instead of silently sharing the port; no other client can
     * legitimately own port 68 at this point, but fail loudly instead of
     * receiving nothing forever. */
    if (dhcp_sock < 0) {
        dhcp_sock = udp_socket_create();
        if (dhcp_sock >= 0) {
            if (udp_socket_bind(dhcp_sock, DHCP_CLIENT_PORT) != 0) {
                log_printf(LOG_LEVEL_ERR,
                           "dhcp: UDP port %d already in use\n",
                           DHCP_CLIENT_PORT);
                udp_socket_close(dhcp_sock);
                dhcp_sock = -1;
            }
        }
    }

    /* FIXED (v4.2.2): Reset async state machine */
    dhcp_state = DHCP_IDLE;
    dhcp_retry_count = 0;
    dhcp_timeout_ticks = 0;

    log_printf(LOG_LEVEL_INFO, "dhcp: client initialized (xid=0x%08x)\n", dhcp_xid);
    return 0;
}

/* ================================================================
 * Build DHCP option TLV
 * Returns number of bytes written
 * ================================================================ */
static int dhcp_build_option(uint8_t *buf, uint8_t type, uint8_t len,
                              const void *value) {
    buf[0] = type;
    buf[1] = len;
    if (len > 0 && value) {
        memcpy(buf + 2, value, len);
    }
    return 2 + (int)len;
}

/* ================================================================
 * dhcp_get_interface - pick the first real (non-loopback) interface
 *
 * FIXED (v4.5.1): P2-DHCP-IFACE — DHCP previously bound interface 0
 * (loopback), so DISCOVER never left the host.  Walk the interface
 * table and pick the first named non-"lo" interface with a netdev.
 * ================================================================ */
static struct net_if *dhcp_get_interface(void) {
    int count = net_get_interface_count();
    for (int i = 0; i < count; i++) {
        struct net_if *iface = net_get_interface(i);
        if (iface && iface->netdev && strcmp(iface->name, "lo") != 0) {
            return iface;
        }
    }
    return net_get_interface(0);
}

/* ================================================================
 * dhcp_send_discover - Send DHCP DISCOVER broadcast
 *
 * FIXED (v4.2.2): Renamed from dhcp_discover() to dhcp_send_discover().
 * This is now called from the async state machine in dhcp_poll().
 * ================================================================ */
static int dhcp_send_discover(void) {
    struct net_if *iface = dhcp_get_interface();
    if (!iface) {
        log_printf(LOG_LEVEL_ERR, "dhcp: no network interface\n");
        return -1;
    }

    int pkt_len = (int)sizeof(struct dhcp_hdr) + 64;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)pkt;
    dhcp->op = 1;           /* BOOTREQUEST */
    dhcp->htype = 1;        /* Ethernet */
    dhcp->hlen = 6;
    dhcp->hops = 0;
    dhcp->xid = htonl(dhcp_xid);
    dhcp->secs = 0;
    dhcp->flags = htons(0x8000);  /* Broadcast */
    memcpy(dhcp->chaddr, iface->mac, 6);
    dhcp->magic = htonl(DHCP_MAGIC_COOKIE);

    /* Build options */
    uint8_t *opt = pkt + sizeof(struct dhcp_hdr);
    int opt_len = 0;

    /* Option 53: DHCP Message Type = DISCOVER */
    uint8_t msg_type = DHCP_DISCOVER;
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_MSG_TYPE,
                                  1, &msg_type);

    /* Option 55: Parameter Request List */
    uint8_t params[] = { DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER, DHCP_OPT_DNS };
    opt_len += dhcp_build_option(opt + opt_len, 55,
                                  (uint8_t)sizeof(params), params);

    /* Option 255: END */
    opt[opt_len++] = DHCP_OPT_END;

    /* Broadcast to 255.255.255.255:67 */
    uint8_t broadcast[4] = { 255, 255, 255, 255 };
    /* FIXED (v4.5.1): P2-DHCP-SRCIP — DISCOVER must source from 0.0.0.0
     * (no IP configured yet), not the pre-assigned 10.0.2.15. */
    uint8_t zero_ip[4] = { 0, 0, 0, 0 };

    int ret = udp_send_src(zero_ip, DHCP_CLIENT_PORT, broadcast, DHCP_SERVER_PORT,
                           pkt, (uint16_t)(sizeof(struct dhcp_hdr) + opt_len));
    kfree(pkt);

    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "dhcp: failed to send DISCOVER\n");
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "dhcp: DISCOVER sent (xid=0x%x)\n", dhcp_xid);
    return 0;
}

/* ================================================================
 * Find DHCP option in packet
 * ================================================================ */
static int dhcp_find_option(const uint8_t *pkt, int pkt_len,
                             uint8_t opt_type, uint8_t *out, int out_max) {
    int opt_off = (int)sizeof(struct dhcp_hdr);
    while (opt_off < pkt_len) {
        uint8_t type = pkt[opt_off];
        if (type == DHCP_OPT_END) break;
        if (type == 0) { opt_off++; continue; }  /* padding */
        if (opt_off + 1 >= pkt_len) break;
        uint8_t len = pkt[opt_off + 1];
        /* FIXED (v4.4.4): P1-9 — DHCP: prevent integer overflow in option
         * parsing.  opt_off += 2 + len can overflow if len is maliciously
         * large, bypassing the bounds check. */
        if (len > (unsigned)(pkt_len - opt_off - 2)) {
            log_printf(LOG_LEVEL_WARN, "dhcp: option length overflow at offset %d, len=%d\n",
                       opt_off, len);
            break;
        }
        if (opt_off + 2 + len > pkt_len) break;
        if (type == opt_type) {
            int copy = (int)len;
            if (copy > out_max) copy = out_max;
            memcpy(out, pkt + opt_off + 2, (size_t)copy);
            return copy;
        }
        opt_off += 2 + len;
    }
    return -1;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.5 — validate a DHCP reply before parsing it.
 *
 * The old receive path only checked magic, XID and UDP source port.  It
 * never checked that the packet was a BOOTREPLY for our hardware address,
 * nor that yiaddr was a plausible address, nor the server identifier, so
 * any host that guessed/replayed the XID could hand us an arbitrary
 * address/gateway/DNS configuration.  Fields checked here:
 *   - op == BOOTREPLY, Ethernet htype/hlen, our chaddr;
 *   - magic cookie and our XID;
 *   - yiaddr is neither 0.0.0.0 nor 255.255.255.255 (for ACK/OFFER);
 *   - option 54 (server identifier) is unicast and, when present,
 *     matches the packet source unless the reply was relayed.
 * ================================================================ */
static int dhcp_reply_matches(const uint8_t *buf, int len,
                              const uint8_t src_ip[4],
                              const uint8_t our_mac[6],
                              uint8_t *msg_type_out) {
    if (!buf || len < (int)sizeof(struct dhcp_hdr)) return 0;
    const struct dhcp_hdr *dhcp = (const struct dhcp_hdr *)buf;

    if (dhcp->op != 2) return 0;                 /* BOOTREPLY */
    if (dhcp->htype != 1 || dhcp->hlen != 6) return 0;
    if (ntohl(dhcp->magic) != DHCP_MAGIC_COOKIE) return 0;
    if (ntohl(dhcp->xid) != dhcp_xid) return 0;
    if (memcmp(dhcp->chaddr, our_mac, 6) != 0) return 0;

    uint8_t msg_type = 0;
    if (dhcp_find_option(buf, len, DHCP_OPT_MSG_TYPE, &msg_type, 1) != 1) return 0;
    if (msg_type != DHCP_OFFER && msg_type != DHCP_ACK &&
        msg_type != DHCP_NAK) {
        return 0;
    }

    /* yiaddr must be plausible for OFFER/ACK. */
    if (msg_type != DHCP_NAK) {
        if (dhcp->yiaddr[0] == 0 && dhcp->yiaddr[1] == 0 &&
            dhcp->yiaddr[2] == 0 && dhcp->yiaddr[3] == 0) {
            return 0;
        }
        if (dhcp->yiaddr[0] == 255 && dhcp->yiaddr[1] == 255 &&
            dhcp->yiaddr[2] == 255 && dhcp->yiaddr[3] == 255) {
            return 0;
        }
    }

    /* Server identifier, when present, must be a unicast address and (for
     * a non-relayed reply, source IP != 0) agree with the packet source. */
    uint8_t server_id[4];
    if (dhcp_find_option(buf, len, DHCP_OPT_SERVER_ID, server_id, 4) == 4) {
        if ((server_id[0] & 0xF0) == 0xE0 ||
            (server_id[0] == 0xFF) ||
            (server_id[0] == 0 && server_id[1] == 0 &&
             server_id[2] == 0 && server_id[3] == 0)) {
            return 0;
        }
        if (src_ip && !(src_ip[0] == 0 && src_ip[1] == 0 &&
                        src_ip[2] == 0 && src_ip[3] == 0) &&
            memcmp(server_id, src_ip, 4) != 0) {
            return 0;
        }
    }

    if (msg_type_out) *msg_type_out = msg_type;
    return 1;
}

/* ================================================================
 * dhcp_send_request - Send DHCP REQUEST
 *
 * FIXED (v4.2.2): Renamed from dhcp_request() to dhcp_send_request().
 * This is now called from the async state machine in dhcp_poll().
 * ================================================================ */
static int dhcp_send_request(void) {
    struct net_if *iface = dhcp_get_interface();
    if (!iface) return -1;

    int pkt_len = (int)sizeof(struct dhcp_hdr) + 128;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)pkt;
    dhcp->op = 1;
    dhcp->htype = 1;
    dhcp->hlen = 6;
    dhcp->hops = 0;
    dhcp->xid = htonl(dhcp_xid);
    dhcp->secs = 0;
    dhcp->flags = htons(0x8000);
    memcpy(dhcp->chaddr, iface->mac, 6);
    dhcp->magic = htonl(DHCP_MAGIC_COOKIE);

    uint8_t *opt = pkt + sizeof(struct dhcp_hdr);
    int opt_len = 0;

    /* Option 53: DHCP Message Type = REQUEST */
    uint8_t msg_type = DHCP_REQUEST;
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_MSG_TYPE,
                                  1, &msg_type);

    /* Option 50: Requested IP Address */
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_REQ_IP,
                                  4, dhcp_offered_ip);

    /* Option 54: DHCP Server Identifier */
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_SERVER_ID,
                                  4, dhcp_server_ip);

    /* Option 55: Parameter Request List */
    uint8_t params[] = { DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER, DHCP_OPT_DNS };
    opt_len += dhcp_build_option(opt + opt_len, 55,
                                  (uint8_t)sizeof(params), params);

    /* Option 255: END */
    opt[opt_len++] = DHCP_OPT_END;

    uint8_t broadcast[4] = { 255, 255, 255, 255 };
    /* FIXED (v4.5.1): P2-DHCP-SRCIP — an initial REQUEST has no configured
     * address yet and must source from 0.0.0.0 (RFC 2131 §4.4.1). */
    uint8_t zero_ip[4] = { 0, 0, 0, 0 };

    int ret = dhcp_configured
        ? udp_send(DHCP_CLIENT_PORT, broadcast, DHCP_SERVER_PORT,
                   pkt, (uint16_t)(sizeof(struct dhcp_hdr) + opt_len))
        : udp_send_src(zero_ip, DHCP_CLIENT_PORT, broadcast, DHCP_SERVER_PORT,
                       pkt, (uint16_t)(sizeof(struct dhcp_hdr) + opt_len));
    kfree(pkt);

    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "dhcp: failed to send REQUEST\n");
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "dhcp: REQUEST sent\n");
    return 0;
}

/* ================================================================
 * dhcp_send_renew — Unicast REQUEST to original server for RENEW
 *
 * FIXED (v4.3.3): DHCP-001 — When T1 expires, the client must unicast
 * a REQUEST to the original DHCP server to extend the lease.  This
 * includes Option 54 (Server Identifier) and sends directly to the
 * server's IP (not broadcast), as the server is still reachable.
 * ================================================================ */
/* FIXED (v4.5.0): P0-22 — Forward declaration: dhcp_send_renew() calls
 * dhcp_send_rebind() before its definition at the bottom of the file
 * (implicit declaration + "static follows non-static" errors). */
static int dhcp_send_rebind(void);
static int dhcp_send_renew(void) {
    struct net_if *iface = dhcp_get_interface();
    if (!iface) return -1;

    /* Use the original server IP, not broadcast */
    if (dhcp_server_ip[0] == 0 && dhcp_server_ip[1] == 0 &&
        dhcp_server_ip[2] == 0 && dhcp_server_ip[3] == 0) {
        /* No server IP known, fall back to broadcast */
        return dhcp_send_rebind();
    }

    int pkt_len = (int)sizeof(struct dhcp_hdr) + 128;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)pkt;
    dhcp->op = 1;
    dhcp->htype = 1;
    dhcp->hlen = 6;
    dhcp->hops = 0;
    dhcp->xid = htonl(dhcp_xid);
    dhcp->secs = 0;
    dhcp->flags = 0;  /* Unicast — no broadcast flag */
    memcpy(dhcp->chaddr, iface->mac, 6);
    memcpy(dhcp->ciaddr, iface->ip, 4);  /* FIXED (v4.3.3): DHCP-001 — set ciaddr */
    dhcp->magic = htonl(DHCP_MAGIC_COOKIE);

    uint8_t *opt = pkt + sizeof(struct dhcp_hdr);
    int opt_len = 0;

    /* Option 53: DHCP Message Type = REQUEST */
    uint8_t msg_type = DHCP_REQUEST;
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_MSG_TYPE,
                                  1, &msg_type);

    /* Option 50: Requested IP Address (our current IP) */
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_REQ_IP,
                                  4, iface->ip);

    /* Option 54: DHCP Server Identifier (original server) */
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_SERVER_ID,
                                  4, dhcp_server_ip);

    /* Option 55: Parameter Request List */
    uint8_t params[] = { DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER, DHCP_OPT_DNS };
    opt_len += dhcp_build_option(opt + opt_len, 55,
                                  (uint8_t)sizeof(params), params);

    /* Option 255: END */
    opt[opt_len++] = DHCP_OPT_END;

    /* FIXED (v4.3.3): DHCP-001 — Send unicast to original server */
    int ret = udp_send(DHCP_CLIENT_PORT, dhcp_server_ip, DHCP_SERVER_PORT,
                       pkt, (uint16_t)(sizeof(struct dhcp_hdr) + opt_len));
    kfree(pkt);

    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "dhcp: failed to send RENEW REQUEST\n");
        return -1;
    }

    log_printf(LOG_LEVEL_INFO,
               "dhcp: RENEW REQUEST sent (unicast to %d.%d.%d.%d)\n",
               dhcp_server_ip[0], dhcp_server_ip[1],
               dhcp_server_ip[2], dhcp_server_ip[3]);
    return 0;
}

/* ================================================================
 * dhcp_send_rebind — Broadcast REQUEST to *any* server (no server ID)
 *
 * FIXED (v4.2.7): BUG-DHCP-REBIND — When T2 expires, the client must
 * broadcast a REQUEST to any DHCP server, not just the original one.
 * Unlike dhcp_send_request(), this does NOT include Option 54 (Server
 * Identifier), so any server can respond with an ACK.
 * ================================================================ */
static int dhcp_send_rebind(void) {
    struct net_if *iface = dhcp_get_interface();
    if (!iface) return -1;

    int pkt_len = (int)sizeof(struct dhcp_hdr) + 128;
    uint8_t *pkt = (uint8_t *)kmalloc((size_t)pkt_len);
    if (!pkt) return -1;

    memset(pkt, 0, (size_t)pkt_len);

    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)pkt;
    dhcp->op = 1;
    dhcp->htype = 1;
    dhcp->hlen = 6;
    dhcp->hops = 0;
    dhcp->xid = htonl(dhcp_xid);
    dhcp->secs = 0;
    dhcp->flags = htons(0x8000);
    memcpy(dhcp->chaddr, iface->mac, 6);
    dhcp->magic = htonl(DHCP_MAGIC_COOKIE);
    /* Rebind: set ciaddr to our current IP so the server knows we're rebinding */
    memcpy(dhcp->ciaddr, iface->ip, 4);

    uint8_t *opt = pkt + sizeof(struct dhcp_hdr);
    int opt_len = 0;

    /* Option 53: DHCP Message Type = REQUEST */
    uint8_t msg_type = DHCP_REQUEST;
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_MSG_TYPE,
                                  1, &msg_type);

    /* Option 50: Requested IP Address (our current IP) */
    opt_len += dhcp_build_option(opt + opt_len, DHCP_OPT_REQ_IP,
                                  4, iface->ip);

    /* NOTE: NO Option 54 (Server Identifier) — any server can respond */

    /* Option 55: Parameter Request List */
    uint8_t params[] = { DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER, DHCP_OPT_DNS };
    opt_len += dhcp_build_option(opt + opt_len, 55,
                                  (uint8_t)sizeof(params), params);

    /* Option 255: END */
    opt[opt_len++] = DHCP_OPT_END;

    uint8_t broadcast[4] = { 255, 255, 255, 255 };

    int ret = udp_send(DHCP_CLIENT_PORT, broadcast, DHCP_SERVER_PORT,
                       pkt, (uint16_t)(sizeof(struct dhcp_hdr) + opt_len));
    kfree(pkt);

    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "dhcp: failed to send REBIND REQUEST\n");
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "dhcp: REBIND REQUEST sent (broadcast, no server ID)\n");
    return 0;
}

/* ================================================================
 * dhcp_configure_interface - Apply DHCP ACK to network interface
 *
 * FIXED (v4.2.2): Extracted from old dhcp_handle_ack() into a
 * standalone helper.  Called from the async state machine when
 * an ACK is received in DHCP_WAIT_ACK state.
 * ================================================================ */
static void dhcp_configure_interface(const uint8_t *buf, int len) {
    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)buf;
    struct net_if *iface = dhcp_get_interface();
    if (!iface) return;

    /* Set IP address */
    memcpy(iface->ip, dhcp->yiaddr, 4);

    /* Set subnet mask */
    uint8_t netmask[4];
    if (dhcp_find_option(buf, len, DHCP_OPT_SUBNET_MASK,
                          netmask, 4) == 4) {
        memcpy(iface->netmask, netmask, 4);
    }

    /* Set gateway */
    uint8_t gateway[4];
    if (dhcp_find_option(buf, len, DHCP_OPT_ROUTER,
                          gateway, 4) == 4) {
        memcpy(iface->gateway, gateway, 4);
    }

    /* Set DNS server */
    uint8_t dns[4];
    if (dhcp_find_option(buf, len, DHCP_OPT_DNS, dns, 4) == 4) {
        memcpy(iface->dns_server, dns, 4);
        /* FIXED (v4.5.2): P2-DNS-SERVER — propagate the DHCP-learned DNS
         * server to the DNS resolver.  Previously dns.c kept its hardcoded
         * 8.8.8.8 default, so queries went to a public resolver that QEMU's
         * SLiRP does not proxy (its ARP never resolved) and every lookup
         * timed out. */
        dns_set_server(dns);
    }

    /*
     * FIXED (v4.1.9): Extract lease time from DHCP ACK (option 51).
     * The lease time determines when the IP address expires and
     * needs renewal.  Default to 86400 seconds (24 hours) if not
     * specified.  (H-25: DHCP lease 24h no renewal)
     *
     * FIXED (v4.3.3): DHCP-001 — Track both T1 (renew) and T2 (rebind).
     * T1 = 50% of lease: unicast RENEW to original server.
     * T2 = 87.5% of lease: broadcast REBIND to any server.
     * Lease expiry: release IP and restart DISCOVER.
     */
    {
        uint8_t lease_buf[4];
        if (dhcp_find_option(buf, len, DHCP_OPT_LEASE_TIME,
                              lease_buf, 4) == 4) {
            dhcp_lease_seconds = ((uint32_t)lease_buf[0] << 24) |
                                 ((uint32_t)lease_buf[1] << 16) |
                                 ((uint32_t)lease_buf[2] << 8)  |
                                 (uint32_t)lease_buf[3];
        } else {
            dhcp_lease_seconds = 86400;  /* Default: 24 hours */
        }

        /*
         * FIXED (v4.6.0): RPT-§11.5 — a lease of 0 (or one shorter than a
         * few seconds) made renew/rebind/expiry all fire immediately, so
         * the client dropped its address and restarted DORA forever — a
         * remote self-DoS.  0xFFFFFFFF means "infinite lease" (RFC 2131).
         */
        if (dhcp_lease_seconds == DHCP_INFINITE_LEASE) {
            dhcp_lease_seconds = 0x7FFFFFFFu;   /* effectively no expiry */
        } else if (dhcp_lease_seconds < DHCP_MIN_LEASE_SECONDS) {
            log_printf(LOG_LEVEL_WARN,
                       "dhcp: server offered %u s lease, clamping to %d s\n",
                       dhcp_lease_seconds, DHCP_MIN_LEASE_SECONDS);
            dhcp_lease_seconds = DHCP_MIN_LEASE_SECONDS;
        }

        uint64_t lease_ticks = (uint64_t)dhcp_lease_seconds *
                               (uint64_t)DHCP_TICKS_PER_SEC;
        uint64_t now = perf.uptime_ticks;

        /* FIXED (v4.3.3): DHCP-001 — T1 = 50% of lease (unicast RENEW) */
        dhcp_renew_time = now + (lease_ticks / 2);
        /* FIXED (v4.3.3): DHCP-001 — T2 = 87.5% of lease (broadcast REBIND) */
        dhcp_rebind_time = now + (lease_ticks * 7 / 8);
        /* FIXED (v4.3.3): DHCP-001 — full lease expiry */
        dhcp_lease_expiry = now + lease_ticks;
        dhcp_configured = 1;

        log_printf(LOG_LEVEL_INFO,
                   "dhcp: lease %u seconds, renew in %u seconds, "
                   "rebind in %u seconds\n",
                   dhcp_lease_seconds,
                   dhcp_lease_seconds / 2,
                   dhcp_lease_seconds * 7 / 8);
    }

    log_printf(LOG_LEVEL_INFO,
               "dhcp: configured ip=%d.%d.%d.%d "
               "mask=%d.%d.%d.%d gw=%d.%d.%d.%d dns=%d.%d.%d.%d\n",
               iface->ip[0], iface->ip[1], iface->ip[2], iface->ip[3],
               iface->netmask[0], iface->netmask[1],
               iface->netmask[2], iface->netmask[3],
               iface->gateway[0], iface->gateway[1],
               iface->gateway[2], iface->gateway[3],
               iface->dns_server[0], iface->dns_server[1],
               iface->dns_server[2], iface->dns_server[3]);
}

/* ================================================================
 * dhcp_get_timeout - Calculate current state timeout in poll ticks
 *
 * FIXED (v4.2.2): Exponential backoff timeout.  Each retry doubles
 * the timeout period, starting from DHCP_POLL_TIMEOUT_BASE.
 * ================================================================ */
static int dhcp_get_timeout(void) {
    int timeout = DHCP_POLL_TIMEOUT_BASE;
    if (dhcp_retry_count > 0) {
        timeout = DHCP_POLL_TIMEOUT_BASE * (1 << dhcp_retry_count);
    }
    /* Cap at a reasonable maximum (~64 seconds) */
    if (timeout > 6400) timeout = 6400;
    return timeout;
}

/* ================================================================
 * dhcp_start - Initiate async DHCP discovery
 *
 * FIXED (v4.2.2): Replaces the old synchronous dhcp_run().  This
 * sends the initial DISCOVER and transitions to DHCP_DISCOVER_SENT.
 * The dhcp_poll() function (called from net_poll()) advances the
 * state machine from there without blocking.
 *
 * Call this from net_init() after dhcp_init().
 * ================================================================ */
void dhcp_start(void) {
    if (!dhcp_initialized) {
        dhcp_init();
    }

    if (dhcp_state != DHCP_IDLE && dhcp_state != DHCP_ERROR) {
        log_printf(LOG_LEVEL_DEBUG, "dhcp: already running (state=%d)\n",
                   dhcp_state);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "dhcp: starting async discovery\n");

    /* FIXED (v4.6.0): RPT-§11.5 — fresh unpredictable XID for each new
     * transaction (a reused XID lets an off-path attacker forge replies). */
    dhcp_new_xid();
    memset(dhcp_offered_ip, 0, 4);

    /* FIXED (v4.3.5): BUG-NEW-09 — Gracefully handle missing network interface.
     * When no network interface is available (e.g., QEMU without -netdev),
     * DHCP cannot send DISCOVER.  This is not a fatal error — the system
     * can still boot and use loopback. */
    if (!dhcp_get_interface()) {
        log_printf(LOG_LEVEL_INFO, "dhcp: no network interface available, skipping DHCP\n");
        log_printf(LOG_LEVEL_INFO, "dhcp: use loopback (127.0.0.1) for local networking\n");
        return;  /* FIXED (v4.3.5): BUG-NEW-09 — not a fatal error */
    }

    if (dhcp_send_discover() < 0) {
        dhcp_state = DHCP_ERROR;
        dhcp_retry_count = 0;
        dhcp_timeout_ticks = 0;
        return;
    }

    dhcp_state = DHCP_DISCOVER_SENT;
    dhcp_retry_count = 0;
    dhcp_timeout_ticks = 0;
}

/* ================================================================
 * dhcp_try_receive_offer - Non-blocking check for DHCP OFFER
 *
 * FIXED (v4.2.2): Replaces the old blocking dhcp_handle_offer().
 * Checks udp_recvfrom() once without looping.  If an OFFER is
 * found, stores the offered IP and server IP, returns 0.
 * Returns -1 if no OFFER is available yet.
 * ================================================================ */
/*
 * FIXED (v4.15.0): P3-20 — DHCP replies are BOOTP messages with an
 * options field that real servers routinely fill beyond the 576-byte
 * BOOTP minimum (576..~800 bytes, up to the 1500-byte Ethernet payload).
 * A 600-byte receive buffer silently truncated such replies, so options
 * beyond byte 600 (lease time, server id, ...) "did not exist" and the
 * lease quietly fell back to the 86400 s default.  Size the receive
 * buffers for a full MTU-sized UDP payload and flag truncation if it ever
 * happens.
 */
#define DHCP_RX_BUF_SIZE   1500

static int dhcp_try_receive_offer(void) {
    uint8_t buf[DHCP_RX_BUF_SIZE];
    uint8_t src_ip[4];
    uint16_t src_port;

    int len = udp_recvfrom(DHCP_CLIENT_PORT, buf, (int)sizeof(buf),
                            src_ip, &src_port);
    if (len <= 0) return -1;
    if (len >= (int)sizeof(buf))
        log_printf(LOG_LEVEL_WARN,
                   "dhcp: OFFER fills the %u-byte receive buffer, options may be truncated\n",
                   (unsigned)sizeof(buf));
    /* FIXED (v4.5.0): P1-DHCP-BYTEORDER — udp_recvfrom() returns
     * src_port in HOST byte order (net.c already applied ntohs before
     * enqueueing).  The old ntohs() here double-converted the port,
     * so every OFFER was rejected (audit finding). */
    if (src_port != DHCP_SERVER_PORT) return -1;

    struct net_if *iface = dhcp_get_interface();
    if (!iface) return -1;

    /*
     * FIXED (v4.6.0): RPT-§11.5 — validate op/htype/hlen/chaddr, magic,
     * XID, yiaddr and the server identifier before trusting an OFFER.
     */
    uint8_t msg_type = 0;
    if (!dhcp_reply_matches(buf, len, src_ip, iface->mac, &msg_type)) return -1;
    if (msg_type != DHCP_OFFER) return -1;

    struct dhcp_hdr *dhcp = (struct dhcp_hdr *)buf;

    /* Extract offered IP */
    memcpy(dhcp_offered_ip, dhcp->yiaddr, 4);

    /* Extract server IP */
    if (dhcp_find_option(buf, len, DHCP_OPT_SERVER_ID,
                          dhcp_server_ip, 4) != 4) {
        memcpy(dhcp_server_ip, src_ip, 4);
    }

    log_printf(LOG_LEVEL_INFO,
               "dhcp: OFFER received, ip=%d.%d.%d.%d server=%d.%d.%d.%d\n",
               dhcp_offered_ip[0], dhcp_offered_ip[1],
               dhcp_offered_ip[2], dhcp_offered_ip[3],
               dhcp_server_ip[0], dhcp_server_ip[1],
               dhcp_server_ip[2], dhcp_server_ip[3]);
    return 0;
}

/* ================================================================
 * dhcp_try_receive_ack - Non-blocking check for DHCP ACK/NAK
 *
 * FIXED (v4.2.2): Replaces the old blocking dhcp_handle_ack().
 * Checks udp_recvfrom() once without looping.  Returns 0 for ACK,
 * 1 for NAK, -1 if no packet available.
 * ================================================================ */
static int dhcp_try_receive_ack(uint8_t *buf_out, int buf_size, int *len_out) {
    uint8_t src_ip[4];
    uint16_t src_port;

    int len = udp_recvfrom(DHCP_CLIENT_PORT, buf_out, buf_size,
                            src_ip, &src_port);
    if (len <= 0) return -1;
    if (len >= buf_size)
        log_printf(LOG_LEVEL_WARN,
                   "dhcp: ACK fills the %d-byte receive buffer, options may be truncated\n",
                   buf_size);
    /* FIXED (v4.5.0): P1-DHCP-BYTEORDER — same double-conversion fix as
     * dhcp_try_receive_offer(); udp_recvfrom() already returns host order. */
    if (src_port != DHCP_SERVER_PORT) return -1;

    struct net_if *iface = dhcp_get_interface();
    if (!iface) return -1;

    /*
     * FIXED (v4.6.0): RPT-§11.5 — same full validation as for OFFER.
     * A forged ACK with the right XID previously reconfigured the whole
     * interface (address, gateway, DNS) at the attacker's choosing.
     */
    uint8_t msg_type = 0;
    if (!dhcp_reply_matches(buf_out, len, src_ip, iface->mac, &msg_type)) {
        return -1;
    }

    if (msg_type == DHCP_NAK) {
        log_printf(LOG_LEVEL_ERR, "dhcp: NAK received\n");
        return 1;
    }

    if (msg_type != DHCP_ACK) return -1;

    /* The ACK must come from the server we are renewing with, except in
     * REBIND where any server may answer (RFC 2131 §4.4.5). */
    if (dhcp_state != DHCP_WAIT_REBIND) {
        uint8_t sid[4];
        if (dhcp_find_option(buf_out, len, DHCP_OPT_SERVER_ID, sid, 4) == 4 &&
            !(dhcp_server_ip[0] == 0 && dhcp_server_ip[1] == 0 &&
              dhcp_server_ip[2] == 0 && dhcp_server_ip[3] == 0) &&
            memcmp(sid, dhcp_server_ip, 4) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "dhcp: ACK from unexpected server, ignored\n");
            return -1;
        }
    }

    *len_out = len;
    return 0;
}

/* ================================================================
 * dhcp_is_bound / dhcp_is_active — state queries for the boot wait
 *
 * FIXED (v4.5.2): P2-DHCP-BOOTWAIT — the caller can give DHCP a
 * bounded window to complete during boot instead of relying solely
 * on the idle loop (which runs only after boot finishes).
 * ================================================================ */
int dhcp_is_bound(void) {
    return dhcp_state == DHCP_BOUND;
}

int dhcp_is_active(void) {
    /* IDLE means either "not started yet" or "no usable interface" —
     * in both cases there is nothing to wait for. */
    return dhcp_state != DHCP_IDLE;
}

/* ================================================================
 * dhcp_poll - Periodic DHCP state machine tick
 *
 * FIXED (v4.2.2): Completely rewritten as an async state machine.
 * Called from net_poll() in the main loop.  Each call is non-blocking
 * and advances the DHCP state machine by one tick.
 *
 * States:
 *   DHCP_IDLE           - Nothing to do
 *   DHCP_DISCOVER_SENT  - Transition to DHCP_WAIT_OFFER
 *   DHCP_WAIT_OFFER     - Check for OFFER, handle timeout/retry
 *   DHCP_REQUEST_SENT   - Transition to DHCP_WAIT_ACK
 *   DHCP_WAIT_ACK       - Check for ACK/NAK, handle timeout/retry
 *   DHCP_BOUND          - Check lease expiry, trigger RENEW/REBIND
 *   DHCP_RENEW_SENT     - FIXED (v4.3.3): DHCP-001 — Transition to DHCP_WAIT_RENEW
 *   DHCP_WAIT_RENEW     - FIXED (v4.3.3): DHCP-001 — Check for RENEW ACK, handle timeout
 *   DHCP_REBIND_SENT    - FIXED (v4.2.7): Transition to DHCP_WAIT_REBIND
 *   DHCP_WAIT_REBIND    - FIXED (v4.2.7): Check for REBIND ACK, handle timeout/retry
 *   DHCP_ERROR          - Wait then retry from start
 *
 * Also handles the existing v4.1.9 lease renewal check when in
 * DHCP_BOUND state, now with proper RENEW phase (v4.3.3) before
 * REBIND phase (v4.2.7) to prevent premature IP release.
 * ================================================================ */
void dhcp_poll(void) {
    /*
     * FIXED (v4.3.3): DHCP-001 — Complete DHCP REBIND state machine.
     * Previously REBIND only broadcast after T2, but the state machine
     * was incomplete — it skipped RENEW (unicast) entirely.  Now properly
     * transitions through RENEW -> REBIND -> INIT per RFC 2131.
     */

    /* FIXED (v4.5.2): V-06 — terminal state: the bounded retry budget is
     * exhausted, so stop polling entirely instead of logging forever. */
    if (dhcp_state == DHCP_GAVE_UP) {
        return;
    }

    if (dhcp_state == DHCP_BOUND) {
        if (dhcp_configured) {
            /* FIXED (v4.3.3): DHCP-001 — T1 expired: unicast RENEW */
            if (dhcp_renew_time != 0 && perf.uptime_ticks >= dhcp_renew_time) {
                log_printf(LOG_LEVEL_INFO, "dhcp: T1 expired, entering RENEW state\n");
                dhcp_renew_time = 0;  /* prevent re-entry */
                dhcp_state = DHCP_RENEW_SENT;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
                /*
                 * FIXED (v4.11.0): P2-62 — RENEW/REBIND are new DHCP
                 * transactions, not retransmissions of the original DORA
                 * exchange: RFC 2131 requires a fresh unpredictable XID per
                 * transaction.  Reusing the boot XID let an off-path
                 * attacker who had observed it forge the renewal reply.
                 * Retransmissions of THIS message (timeout path below) keep
                 * the same XID, which is the correct behaviour.
                 */
                dhcp_new_xid();
                if (dhcp_send_renew() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                }
            }
            /* FIXED (v4.3.3): DHCP-001 — T2 expired: broadcast REBIND */
            else if (dhcp_rebind_time != 0 && perf.uptime_ticks >= dhcp_rebind_time) {
                log_printf(LOG_LEVEL_INFO, "dhcp: T2 expired, entering REBIND state\n");
                dhcp_rebind_time = 0;  /* prevent re-entry */
                dhcp_state = DHCP_REBIND_SENT;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
                dhcp_new_xid();   /* FIXED (v4.11.0): P2-62 — new transaction */
                if (dhcp_send_rebind() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                }
            }
            /* FIXED (v4.3.3): DHCP-001 — Lease fully expired: restart
             * discovery.  FIXED (v4.6.0): RPT-§11.5 — keep the existing
             * address/mask/gateway/DNS configuration while re-discovering.
             * The old code zeroed the interface IP here, so a server that
             * stopped answering (or answered with short leases) left the
             * machine with no usable configuration for the whole retry
             * period instead of continuing on the last valid lease. */
            else if (dhcp_lease_expiry != 0 && perf.uptime_ticks >= dhcp_lease_expiry) {
                log_printf(LOG_LEVEL_WARN,
                           "dhcp: lease expired, restarting discovery "
                           "(keeping current configuration until renewed)\n");
                dhcp_lease_expiry = 0;
                dhcp_renew_time = 0;
                dhcp_rebind_time = 0;
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
            }
        }
    }

    switch (dhcp_state) {
    case DHCP_IDLE:
        /* Nothing to do */
        break;

    case DHCP_GAVE_UP:
        /* FIXED (v4.5.2): V-06 — unreachable (dhcp_poll returns early),
         * listed so the switch stays exhaustive. */
        break;

    /*
     * FIXED (v4.2.2): DHCP_DISCOVER_SENT - DISCOVER was just sent.
     * Transition to DHCP_WAIT_OFFER to begin receiving.
     */
    case DHCP_DISCOVER_SENT:
        dhcp_state = DHCP_WAIT_OFFER;
        dhcp_timeout_ticks = 0;
        break;

    /*
     * FIXED (v4.2.2): DHCP_WAIT_OFFER - Non-blocking wait for OFFER.
     * If OFFER received, send REQUEST and transition to DHCP_REQUEST_SENT.
     * If timeout, retry DISCOVER (up to DHCP_MAX_RETRIES).
     */
    case DHCP_WAIT_OFFER: {
        int timeout = dhcp_get_timeout();

        if (dhcp_try_receive_offer() == 0) {
            /* OFFER received - send REQUEST */
            if (dhcp_send_request() < 0) {
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
                break;
            }
            dhcp_state = DHCP_REQUEST_SENT;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            break;
        }

        dhcp_timeout_ticks++;
        if (dhcp_timeout_ticks >= timeout) {
            if (dhcp_retry_count < DHCP_MAX_RETRIES) {
                dhcp_retry_count++;
                log_printf(LOG_LEVEL_INFO,
                           "dhcp: OFFER timeout, retry %d/%d\n",
                           dhcp_retry_count, DHCP_MAX_RETRIES);
                if (dhcp_send_discover() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                    break;
                }
                dhcp_state = DHCP_DISCOVER_SENT;
                dhcp_timeout_ticks = 0;
            } else {
                log_printf(LOG_LEVEL_ERR, "dhcp: no OFFER after %d retries\n",
                           DHCP_MAX_RETRIES);
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
            }
        }
        break;
    }

    /*
     * FIXED (v4.2.2): DHCP_REQUEST_SENT - REQUEST was just sent.
     * Transition to DHCP_WAIT_ACK to begin receiving.
     */
    case DHCP_REQUEST_SENT:
        dhcp_state = DHCP_WAIT_ACK;
        dhcp_timeout_ticks = 0;
        break;

    /*
     * FIXED (v4.2.2): DHCP_WAIT_ACK - Non-blocking wait for ACK/NAK.
     * If ACK received, configure interface and transition to DHCP_BOUND.
     * If NAK received, transition to DHCP_ERROR.
     * If timeout, retry REQUEST (up to DHCP_MAX_RETRIES).
     */
    case DHCP_WAIT_ACK: {
        int timeout = dhcp_get_timeout();
        uint8_t buf[DHCP_RX_BUF_SIZE];
        int ack_len = 0;

        int result = dhcp_try_receive_ack(buf, (int)sizeof(buf), &ack_len);
        if (result == 0) {
            /* ACK received */
            dhcp_configure_interface(buf, ack_len);
            dhcp_state = DHCP_BOUND;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            log_printf(LOG_LEVEL_INFO, "dhcp: configuration complete\n");
            break;
        } else if (result == 1) {
            /* NAK received */
            dhcp_state = DHCP_ERROR;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            break;
        }

        dhcp_timeout_ticks++;
        if (dhcp_timeout_ticks >= timeout) {
            if (dhcp_retry_count < DHCP_MAX_RETRIES) {
                dhcp_retry_count++;
                log_printf(LOG_LEVEL_INFO,
                           "dhcp: ACK timeout, retry %d/%d\n",
                           dhcp_retry_count, DHCP_MAX_RETRIES);
                if (dhcp_send_request() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                    break;
                }
                dhcp_state = DHCP_REQUEST_SENT;
                dhcp_timeout_ticks = 0;
            } else {
                log_printf(LOG_LEVEL_ERR, "dhcp: no ACK after %d retries\n",
                           DHCP_MAX_RETRIES);
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
            }
        }
        break;
    }

    case DHCP_BOUND:
        /* Lease renewal is checked at the top of dhcp_poll() */
        break;

    /*
     * FIXED (v4.3.3): DHCP-001 — DHCP_RENEW_SENT state.
     * After sending a unicast REQUEST to the original server,
     * transition to DHCP_WAIT_RENEW to listen for an ACK.
     */
    case DHCP_RENEW_SENT:
        dhcp_state = DHCP_WAIT_RENEW;
        dhcp_timeout_ticks = 0;
        break;

    /*
     * FIXED (v4.3.3): DHCP-001 — DHCP_WAIT_RENEW state.
     * Non-blocking wait for an ACK from the original DHCP server.
     * If ACK received, re-apply configuration and go back to DHCP_BOUND.
     * If timeout, retry renew (up to DHCP_MAX_RETRIES).  If RENEW
     * exhausts all retries, fall through to REBIND (broadcast).
     */
    case DHCP_WAIT_RENEW: {
        int timeout = dhcp_get_timeout();
        uint8_t buf[DHCP_RX_BUF_SIZE];
        int ack_len = 0;

        int result = dhcp_try_receive_ack(buf, (int)sizeof(buf), &ack_len);
        if (result == 0) {
            /* ACK received — re-apply configuration */
            dhcp_configure_interface(buf, ack_len);
            dhcp_state = DHCP_BOUND;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            log_printf(LOG_LEVEL_INFO, "dhcp: RENEW successful, lease renewed\n");
            break;
        } else if (result == 1) {
            /* NAK received — fall through to REBIND */
            log_printf(LOG_LEVEL_ERR, "dhcp: RENEW NAK received, entering REBIND\n");
            dhcp_state = DHCP_REBIND_SENT;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            dhcp_new_xid();   /* FIXED (v4.11.0): P2-62 — new transaction */
            if (dhcp_send_rebind() < 0) {
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
            }
            break;
        }

        dhcp_timeout_ticks++;
        if (dhcp_timeout_ticks >= timeout) {
            if (dhcp_retry_count < DHCP_MAX_RETRIES) {
                dhcp_retry_count++;
                log_printf(LOG_LEVEL_INFO,
                           "dhcp: RENEW timeout, retry %d/%d\n",
                           dhcp_retry_count, DHCP_MAX_RETRIES);
                if (dhcp_send_renew() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                    break;
                }
                dhcp_state = DHCP_RENEW_SENT;
                dhcp_timeout_ticks = 0;
            } else {
                /* FIXED (v4.3.3): DHCP-001 — RENEW failed, fall through to REBIND */
                log_printf(LOG_LEVEL_ERR,
                           "dhcp: RENEW failed after %d retries, "
                           "entering REBIND (broadcast)\n",
                           DHCP_MAX_RETRIES);
                dhcp_state = DHCP_REBIND_SENT;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
                dhcp_new_xid();   /* FIXED (v4.11.0): P2-62 — new transaction */
                if (dhcp_send_rebind() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                }
            }
        }
        break;
    }

    /*
     * FIXED (v4.2.7): BUG-DHCP-REBIND — DHCP_REBIND_SENT state.
     * After sending a broadcast REQUEST (without server ID), transition
     * to DHCP_WAIT_REBIND to listen for an ACK from any server.
     */
    case DHCP_REBIND_SENT:
        dhcp_state = DHCP_WAIT_REBIND;
        dhcp_timeout_ticks = 0;
        break;

    /*
     * FIXED (v4.2.7): BUG-DHCP-REBIND — DHCP_WAIT_REBIND state.
     * Non-blocking wait for an ACK from any DHCP server.  If ACK
     * received, re-apply configuration and go back to DHCP_BOUND.
     * If timeout, retry rebind (up to DHCP_MAX_RETRIES).  Only if
     * rebind exhausts all retries do we release the IP and go to
     * DHCP_ERROR, which will eventually restart from INIT.
     */
    case DHCP_WAIT_REBIND: {
        int timeout = dhcp_get_timeout();
        uint8_t buf[DHCP_RX_BUF_SIZE];
        int ack_len = 0;

        int result = dhcp_try_receive_ack(buf, (int)sizeof(buf), &ack_len);
        if (result == 0) {
            /* ACK received — re-apply configuration */
            dhcp_configure_interface(buf, ack_len);
            dhcp_state = DHCP_BOUND;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            log_printf(LOG_LEVEL_INFO, "dhcp: REBIND successful, lease renewed\n");
            break;
        } else if (result == 1) {
            /* NAK received — give up, go to ERROR */
            log_printf(LOG_LEVEL_ERR, "dhcp: REBIND NAK received\n");
            dhcp_state = DHCP_ERROR;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            break;
        }

        dhcp_timeout_ticks++;
        if (dhcp_timeout_ticks >= timeout) {
            if (dhcp_retry_count < DHCP_MAX_RETRIES) {
                dhcp_retry_count++;
                log_printf(LOG_LEVEL_INFO,
                           "dhcp: REBIND timeout, retry %d/%d\n",
                           dhcp_retry_count, DHCP_MAX_RETRIES);
                if (dhcp_send_rebind() < 0) {
                    dhcp_state = DHCP_ERROR;
                    dhcp_retry_count = 0;
                    dhcp_timeout_ticks = 0;
                    break;
                }
                dhcp_state = DHCP_REBIND_SENT;
                dhcp_timeout_ticks = 0;
            } else {
                log_printf(LOG_LEVEL_ERR,
                           "dhcp: REBIND failed after %d retries, "
                           "restarting discovery (keeping configuration)\n",
                           DHCP_MAX_RETRIES);
                /* FIXED (v4.6.0): RPT-§11.5 — do NOT zero the interface
                 * configuration: the last valid lease stays in use while
                 * the client re-discovers, instead of dropping the host off
                 * the network for the whole retry window. */
                dhcp_state = DHCP_ERROR;
                dhcp_retry_count = 0;
                dhcp_timeout_ticks = 0;
            }
        }
        break;
    }

    /*
     * FIXED (v4.2.2): DHCP_ERROR - Wait for a delay, then retry
     * from the beginning.
     */
    case DHCP_ERROR:
        dhcp_timeout_ticks++;
        if (dhcp_timeout_ticks >= DHCP_ERROR_RETRY_DELAY) {
            if (dhcp_error_cycles >= DHCP_MAX_ERROR_CYCLES) {
                /* FIXED (v4.5.2): V-06 — give up instead of flooding the
                 * log and spinning forever on a network with no DHCP
                 * server (e.g. the default QEMU machine with no NIC). */
                log_printf(LOG_LEVEL_WARN,
                           "dhcp: no DHCP server after %d attempts, giving up "
                           "(leaving static/default addressing)\n",
                           DHCP_MAX_ERROR_CYCLES + 1);
                dhcp_state = DHCP_GAVE_UP;
                dhcp_timeout_ticks = 0;
                dhcp_retry_count = 0;
                break;
            }
            dhcp_error_cycles++;
            log_printf(LOG_LEVEL_INFO, "dhcp: retrying after error (%d/%d)\n",
                       dhcp_error_cycles, DHCP_MAX_ERROR_CYCLES);
            /* Reset state and start fresh */
            dhcp_state = DHCP_IDLE;
            dhcp_retry_count = 0;
            dhcp_timeout_ticks = 0;
            dhcp_configured = 0;
            dhcp_lease_expiry = 0;
            dhcp_renew_time = 0;   /* FIXED (v4.3.3): DHCP-001 */
            dhcp_rebind_time = 0;  /* FIXED (v4.3.3): DHCP-001 */
            dhcp_start();
        }
        break;
    }
}