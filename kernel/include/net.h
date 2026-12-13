/*
 * net.h - TCP/IP Network Protocol Stack Header
 */
#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stddef.h>

/* M1: the readiness wait queue takes a task pointer; net.h must stay
 * includable without sched.h (it is pulled into pure protocol code). */
struct task_struct;

/* ================================================================
 * Ethernet
 * ================================================================ */
#define ETH_IPV4  0x0800
#define ETH_ARP   0x0806
#define ETH_IPV6  0x86DD

struct eth_hdr {
    uint8_t  dst_mac[6];
    uint8_t  src_mac[6];
    uint16_t ethertype;
} __attribute__((packed));

/* ================================================================
 * ARP
 * ================================================================ */
#define ARP_REQUEST  1
#define ARP_REPLY    2
#define ARP_HTYPE_ETH 1

struct arp_hdr {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t oper;
    uint8_t  sha[6];
    uint8_t  spa[4];
    uint8_t  tha[6];
    uint8_t  tpa[4];
} __attribute__((packed));

/* ================================================================
 * IPv4
 * ================================================================ */
#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

struct ipv4_hdr {
    uint8_t  version_ihl;
    uint8_t  dscp_ecn;
    uint16_t total_len;
    uint16_t id;
    uint16_t flags_frag;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint8_t  src_ip[4];
    uint8_t  dst_ip[4];
} __attribute__((packed));

/* ================================================================
 * ICMP
 * ================================================================ */
#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8

struct icmp_hdr {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    union {
        uint32_t rest;
        struct {
            uint16_t id;
            uint16_t seq;
        } echo;
    };
} __attribute__((packed));

/* ================================================================
 * UDP
 * ================================================================ */
struct udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed));

/* ================================================================
 * TCP
 * ================================================================ */
#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10
#define TCP_URG  0x20

/* Forward declaration for congestion control API */
struct tcp_socket;

struct tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint16_t data_offset_flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
} __attribute__((packed));

/* TCP states */
enum tcp_state {
    TCP_CLOSED,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RECEIVED,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT1,
    TCP_FIN_WAIT2,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
};

/* ================================================================
 * TCP Options (RFC 1323 / RFC 2018)
 * ================================================================ */
#define TCP_OPT_EOL            0
#define TCP_OPT_NOP            1
#define TCP_OPT_MSS            2
#define TCP_OPT_WINDOW_SCALE   3
#define TCP_OPT_SACK_PERM      4
#define TCP_OPT_SACK           5
#define TCP_OPT_TIMESTAMP      8

struct tcp_option {
    uint8_t  kind;
    uint8_t  length;
    uint8_t  data[];
} __attribute__((packed));

/* TCP option MSS (kind=2, length=4) */
struct tcp_opt_mss {
    uint8_t  kind;
    uint8_t  length;
    uint16_t mss;
} __attribute__((packed));

/* TCP option Window Scale (kind=3, length=3) */
struct tcp_opt_window_scale {
    uint8_t  kind;
    uint8_t  length;
    uint8_t  shift_cnt;
} __attribute__((packed));

/* TCP option SACK Permitted (kind=4, length=2) */
struct tcp_opt_sack_perm {
    uint8_t  kind;
    uint8_t  length;
} __attribute__((packed));

/* TCP option Timestamp (kind=8, length=10) */
struct tcp_opt_timestamp {
    uint8_t  kind;
    uint8_t  length;
    uint32_t ts_val;
    uint32_t ts_ecr;
} __attribute__((packed));

/* TCP option SACK (kind=5, variable length) */
struct tcp_opt_sack {
    uint8_t  kind;
    uint8_t  length;
    /* Followed by 8-byte blocks (left_edge, right_edge) */
} __attribute__((packed));

/* TCP congestion control states */
enum tcp_cong_state {
    TCP_CONG_SLOW_START,
    TCP_CONG_AVOIDANCE,
    TCP_CONG_RECOVERY,
    TCP_CONG_LOSS       /* FIXED (v4.3.4): TCP-003 — NewReno timeout recovery */
};

/* FIXED (v4.3.4): TCP-002 — TCP Selective Acknowledgment (SACK).
 * SACK allows the receiver to acknowledge non-contiguous segments,
 * so the sender only retransmits the actually lost segments.
 * SACK option format (RFC 2018):
 *   Kind: 5, Length: variable, Blocks: [left_edge, right_edge] pairs
 *   Each block is 8 bytes (2x uint32_t), max 4 blocks in 40-byte option space.
 */
#define TCP_MAX_SACK_BLOCKS 4

struct tcp_sack_block {
    uint32_t left_edge;   /* first sequence number in block */
    uint32_t right_edge;  /* sequence number after last in block */
};

/* FIXED (v4.3.4): TCP-002 — SACK block storage per connection */
struct tcp_sack_state {
    struct tcp_sack_block blocks[TCP_MAX_SACK_BLOCKS];
    int num_blocks;
    int sack_ok;  /* SACK permitted negotiated */
};

/* FIXED (v4.3.4): TCP-003 — TCP NewReno congestion control.
 * NewReno improves upon Reno by using partial ACKs to detect
 * multiple losses in a single window, avoiding the timeout
 * when multiple segments are lost.
 *
 * States:
 *   TCP_CA_OPEN      — normal operation
 *   TCP_CA_RECOVERY  — in Fast Recovery
 *   TCP_CA_LOSS      — in timeout recovery
 */
enum tcp_ca_state {
    TCP_CA_OPEN,
    TCP_CA_RECOVERY,
    TCP_CA_LOSS,
};

struct tcp_congestion {
    uint32_t cwnd;          /* congestion window (bytes) */
    uint32_t ssthresh;      /* slow start threshold */
    uint32_t recover;       /* NewReno: recovery point */
    uint32_t high_seq;      /* highest sequence sent */
    uint32_t dup_ack_count; /* duplicate ACK counter */
    uint32_t last_ack;      /* last ACK received */
    enum tcp_ca_state state;
};

/* ================================================================
 * IPv6 (RFC 2460)
 * ================================================================ */
#define IPV6_ADDR_LEN 16

typedef struct ipv6_addr {
    uint8_t  addr[16];
} ipv6_addr_t;

struct ipv6_hdr {
    uint8_t  version_traffic_flow[4];  /* Version(4), Traffic Class(8), Flow Label(20) */
    uint16_t payload_len;
    uint8_t  next_header;
    uint8_t  hop_limit;
    uint8_t  src_addr[16];
    uint8_t  dst_addr[16];
} __attribute__((packed));

#define IPV6_PROTO_ICMPV6  58
#define IPV6_PROTO_TCP      6
#define IPV6_PROTO_UDP     17

/* IPv6 address helpers */
#define IPV6_IS_UNSPECIFIED(a)  \
    (memcmp((a)->addr, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0)
#define IPV6_IS_LOOPBACK(a)     \
    (memcmp((a)->addr, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\x01", 16) == 0)
#define IPV6_IS_LINKLOCAL(a)    \
    (((a)->addr[0] == 0xFE) && ((a)->addr[1] == 0x80))

/* ================================================================
 * Network Interface
 * ================================================================ */
#define NETIF_FLAG_UP      0x0001
#define NETIF_FLAG_RUNNING 0x0002

struct net_if {
    char     name[32];
    uint8_t  ip[4];
    uint8_t  mac[6];
    uint8_t  netmask[4];
    uint8_t  gateway[4];
    uint8_t  dns_server[4];
    int      mtu;
    int      flags;
    struct net_device *netdev;
};

/* ================================================================
 * DHCP (RFC 2131)
 * ================================================================ */
#define DHCP_CLIENT_PORT  68
#define DHCP_SERVER_PORT  67
#define DHCP_MAGIC_COOKIE 0x63825363

#define DHCP_DISCOVER  1
#define DHCP_OFFER     2
#define DHCP_REQUEST   3
#define DHCP_ACK       5
#define DHCP_NAK       6

#define DHCP_OPT_SUBNET_MASK  1
#define DHCP_OPT_ROUTER       3
#define DHCP_OPT_DNS          6
#define DHCP_OPT_REQ_IP       50
#define DHCP_OPT_LEASE_TIME   51  /* FIXED (v4.1.9): DHCP lease time option */
#define DHCP_OPT_MSG_TYPE     53
#define DHCP_OPT_SERVER_ID    54
#define DHCP_OPT_END          255

struct dhcp_hdr {
    uint8_t  op;
    uint8_t  htype;
    uint8_t  hlen;
    uint8_t  hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint8_t  ciaddr[4];
    uint8_t  yiaddr[4];
    uint8_t  siaddr[4];
    uint8_t  giaddr[4];
    uint8_t  chaddr[16];
    uint8_t  sname[64];
    uint8_t  file[128];
    uint32_t magic;
} __attribute__((packed));

/* ================================================================
 * DNS
 * ================================================================ */
#define DNS_PORT           53
#define DNS_QRY_STANDARD   0x0100
#define DNS_TYPE_A         1
#define DNS_CLASS_IN       1

struct dns_header {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} __attribute__((packed));

/* ================================================================
 * HTTP
 * ================================================================ */
#define HTTP_DEFAULT_PORT  80

/* ================================================================
 * Network API
 * ================================================================ */
void net_init(void);
void net_poll(void);
void echo_server_task(void);  /* FIXED (v4.5.2): P2-ECHO-SERVER — port 7 echo */

/* ARP */
int arp_lookup(const uint8_t ip[4], uint8_t mac_out[6]);

/* IPv4 */
int ip_send(const uint8_t dst_ip[4], uint8_t protocol,
            const void *data, uint16_t len);
int ip_send_src(const uint8_t src_ip[4], const uint8_t dst_ip[4],
                uint8_t protocol, const void *data, uint16_t len);

/* UDP */
int udp_send(uint16_t src_port, const uint8_t dst_ip[4],
             uint16_t dst_port, const void *data, uint16_t len);
int udp_send_src(const uint8_t src_ip[4], uint16_t src_port,
                 const uint8_t dst_ip[4], uint16_t dst_port,
                 const void *data, uint16_t len);

/* TCP */
int  tcp_socket_create(void);
int  tcp_connect(int sock, const uint8_t dst_ip[4], uint16_t dst_port);
int  tcp_send(int sock, const void *data, int len);
int  tcp_recv(int sock, void *buf, int max_len);
int  tcp_close(int sock);
int  tcp_bind(int sock, uint16_t port);
int  tcp_accept(int sock, uint8_t remote_ip[4], uint16_t *remote_port);
int  tcp_listen(int sock, int backlog);
int  tcp_shutdown(int sock, int how);

/* ================================================================
 * FIXED (v4.6.0): RPT-§11.4 — TCP connection lifecycle queries.
 *
 * sys-abi owns fd refcounting (its own registry calls tcp_close() once,
 * on the last close): net-stack therefore keeps the existing signatures
 * and treats tcp_close() as "owner released the handle".  These two
 * queries exist for the in-tree consumers (http.c) and for poll()
 * readiness; they never extend an id's lifetime.
 *
 * tcp_close() contract (v4.6.0): always releases the handle — it now
 * finishes the close for every TCP state (non-ESTABLISHED states are
 * torn down instead of returning -1), and once the TCP state machine
 * reaches CLOSED the socket object is freed.  Callers must not use the
 * id after tcp_close() returns, exactly as before.
 * ================================================================ */
int  tcp_peer_closed(int id);     /* 1 after the peer's FIN was received */
int  tcp_socket_state(int id);    /* enum tcp_state, or -1 if the id is dead */

/* UDP recvfrom */
int  udp_recvfrom(uint16_t port, void *buf, int max_len,
                  uint8_t src_ip[4], uint16_t *src_port);

/* ================================================================
 * M1 — socket readiness for poll()/epoll().
 *
 * Neutral bitmask (the syscall layer maps it to POLLIN/POLLOUT/POLLHUP):
 * the net stack does not include the POSIX poll ABI.
 * ================================================================ */
#define NET_POLL_IN   0x01
#define NET_POLL_OUT  0x02
#define NET_POLL_HUP  0x04
#define NET_POLL_ERR  0x08

short tcp_poll_ready(int id);
short udp_poll_ready(uint16_t port);

/* Readiness wake queue: epoll_wait parks here instead of polling. */
void net_poll_wakeup_all(void);
int  net_poll_waiter_add(struct task_struct *t);
void net_poll_waiter_remove(struct task_struct *t);

/* ================================================================
 * M2 — RFC 5961 blind-reset defence: selftest hooks.
 * ================================================================ */
int tcp_test_open_established(uint16_t local_port, uint16_t remote_port,
                              uint32_t rcv_nxt, uint32_t snd_nxt);
int tcp_test_inject(const uint8_t src_ip[4], uint16_t src_port,
                    const uint8_t dst_ip[4], uint16_t dst_port,
                    uint32_t seq, uint32_t ack, uint8_t flags,
                    const void *payload, int payload_len);

/*
 * FIXED (v4.12.0): §6.B B3 — the UDP fd encoding macros that used to live
 * here (UDP_SOCKET_PORT_MASK / _SLOT_SHIFT / _SLOT_MASK / GET_PORT /
 * GET_SLOT / MAKE / IS_UDP) were dead: the real encoding is FD_UDP_MAKE() in
 * syscall.h, which is what file.c and sys_socket() actually use.  Keeping a
 * second, subtly different definition of the same wire format is worse than
 * having none — UDP_SOCKET_MAKE(port) could not even encode the registry slot
 * its own SLOT_SHIFT described.  The magic value stays because the comment in
 * syscall.c refers to it; the canonical macros are FD_UDP_*.
 */
#define UDP_SOCKET_MAGIC        0x55445053

/* FIXED (v4.5.1): P1-SOCKOPT — UDP registry + socket options */
int  udp_socket_create(void);
void udp_socket_close(int slot);
/* FIXED (v4.11.0): P2-59 — returns 0 on success and -1 when the port is
 * already owned by another live UDP socket (EADDRINUSE), so a caller can
 * pick a different port instead of silently becoming a second deaf binder. */
int  udp_socket_bind(int slot, uint16_t port);
int  udp_setopt(int slot, int optname, int val);
int  udp_getopt(int slot, int optname, int *val);
int  tcp_setopt(int id, int optname, int val);
int  tcp_getopt(int id, int optname, int *val);

/* Socket name resolution */
int  tcp_getsockname(int sock, uint8_t local_ip[4], uint16_t *local_port);
int  tcp_getpeername(int sock, uint8_t remote_ip[4], uint16_t *remote_port);
int  tcp_is_connected(int sock);  /* FIXED (v4.5.2): P2-TCP-CONNSTATE */

/* Utility */
struct net_if *net_get_interface(int index);
int net_get_interface_count(void);

/* FIXED (v4.3.7): BUG-3D — ICMP echo reply statistics */
uint32_t net_icmp_echo_reply_count(void);

/* ================================================================
 * IPv6 API
 * ================================================================ */
void ipv6_init(void);
int  ipv6_addr_from_str(const char *str, ipv6_addr_t *addr);
void ipv6_addr_to_str(const ipv6_addr_t *addr, char *buf, size_t bufsz);
int  ipv6_send(const ipv6_addr_t *dst, uint8_t next_header,
               const void *data, uint16_t len);
int  ipv6_recv(void *buf, int max_len, ipv6_addr_t *src, ipv6_addr_t *dst);

/* IPv6 Neighbor Discovery */
void ndp_init(void);
int  ndp_lookup(const ipv6_addr_t *ip, uint8_t mac_out[6]);
int  ndp_send_solicitation(const ipv6_addr_t *target);
void ipv6_neighbor_age(void);  /* FIXED (v4.2.9): BUG-IPV6-NEIGH — cache aging */

/* IPv6 packet handler (called from Ethernet layer).
 * FIXED (v4.6.0): RPT-§11.5 — the Ethernet source MAC is passed down so
 * received ND/echo traffic can populate the neighbour cache without a
 * second round trip, and so ipv6_send() never has to guess a unicast MAC. */
void ipv6_handle_packet(struct net_device *netdev, const uint8_t *data,
                        int len, const uint8_t src_mac[6]);

/*
 * 1.0 backlog S3 — IPv6 receive wiring, local delivery and ping6.
 *
 * ipv6_input() is the packet-level receive entry (no Ethernet header): the
 * ::1 transmit path feeds its own packets through it (real loopback), and
 * the self-test injects a synthetic Echo Request through it.  Locally
 * addressed upper-layer payloads are queued for ipv6_recv(); ipv6_ping()
 * drives ICMPv6 Echo Requests through ipv6_send() and collects the replies
 * through ipv6_recv().  ipv6_selftest() is the branch's self-test hook.
 */
#define IPV6_PING_MAX 8

struct ipv6_ping_stats {
    int      transmitted;
    int      received;
    uint32_t rtt_ms[IPV6_PING_MAX];   /* per-sequence, valid where got[i] */
    uint8_t  got[IPV6_PING_MAX];
};

int  ipv6_input(const uint8_t *data, int len);
int  ipv6_ping(const char *target, int count, struct ipv6_ping_stats *stats);
int  ipv6_selftest(void);

/* ================================================================
 * TCP Congestion Control API
 * ================================================================ */
void tcp_cong_init(void);
void tcp_cong_on_ack(int sock, uint32_t ack_seq, int dup_ack_count);
void tcp_cong_on_timeout(int sock);

/* FIXED (v4.11.0): P2-58 — per-socket state/RTO/RTT hooks are now part of
 * the public contract because net.c wires them into the transmit and
 * retransmit paths (they used to be unreferenced dead code). */
void     tcp_cong_socket_init(int sock_id);
void     tcp_cong_socket_free(int sock_id);
void     tcp_cong_set_initial_snd_una(int sock_id, uint32_t snd_una);
uint32_t tcp_cong_get_effective_window(int sock, uint16_t rcv_window);
uint32_t tcp_cong_get_rto(int sock);          /* RFC 6298 RTO, ms */
void     tcp_cong_start_rtt_measure(int sock, uint32_t seq);
void     tcp_cong_complete_rtt_measure(int sock, uint32_t ack_seq);

/* FIXED (v4.3.4): TCP-002 — SACK option parsing and generation */
int tcp_parse_sack(const uint8_t *options, int opt_len,
                   struct tcp_sack_block *blocks, int *num_blocks);
int tcp_write_sack(uint8_t *options, struct tcp_sack_state *sack);

/* FIXED (v4.3.4): TCP-003 — NewReno congestion control */
void tcp_cong_newreno_on_ack(struct tcp_socket *sock, uint32_t ack);
void tcp_enter_fast_recovery(struct tcp_socket *sock);
void tcp_retransmit_lost(struct tcp_socket *sock, uint32_t ack);

/* DHCP */
int dhcp_init(void);
void dhcp_start(void);  /* FIXED (v4.2.2): Async DHCP state machine entry */
void dhcp_poll(void);   /* FIXED (v4.1.9): Periodic lease renewal check */
                        /* FIXED (v4.2.2): Now also advances async state machine */
int  dhcp_is_bound(void);   /* FIXED (v4.5.2): 1 once an address is acquired */
int  dhcp_is_active(void);  /* FIXED (v4.5.2): 1 while the client is running */

/* DNS */
int  dns_query(const char *hostname, uint8_t ip_out[4]);
int  dns_resolve(const char *hostname, uint32_t *ip_out);  /* FIXED (v4.3.3): DNS-001 */
void dns_set_server(const uint8_t ip[4]);
void dns_init(void);  /* FIXED (v4.2.2): initialize DNS cache lock */

/* HTTP */
/* FIXED (v4.3.9): RUN-03 — timeout_ms parameter to prevent hangs */
int  http_get(const char *url, char *response_buf, size_t buf_size, int timeout_ms);

/* FIXED (v4.5.1): P2-PING — outgoing ICMP echo request + reply stats */
int  icmp_ping_send(const uint8_t dst_ip[4], uint16_t *seq_out);
uint32_t net_icmp_echo_reply_count(void);
uint32_t net_icmp_echo_reply_recv_count(void);

#endif /* NET_H */