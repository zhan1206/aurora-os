/*
 * tcp_cong.c - TCP Reno Congestion Control Implementation
 *
 * Implements TCP Reno congestion control algorithm:
 *   - Slow Start (cwnd doubles each RTT)
 *   - Congestion Avoidance (cwnd increases linearly)
 *   - Fast Retransmit (3 duplicate ACKs trigger retransmission)
 *   - Fast Recovery (RFC 5681)
 *   - RTT/RTO estimation per RFC 6298 (SRTT/RTTVAR, Karn's rule against
 *     using retransmitted segments), with exponential timeout backoff
 *
 * FIXED (v4.11.0): P2-58 — the header used to advertise RFC 1323 window
 * scaling that was never negotiated (window_scale stayed 0) and a Karn
 * algorithm whose entry points nothing ever called.  The RTT hooks are now
 * wired into net.c's transmit/ACK/timeout paths (see tcp_retransmit_timer);
 * the window-scale accessors remain storage only, which this comment now
 * states instead of claiming otherwise.
 */
#include "net.h"
#include "log.h"
#include "string.h"
#include "../smp.h"
#include "../mem.h"   /* FIXED (v4.5.1): P2-TCP-DYNAMIC — kmalloc/kfree */
#include "../perf.h"  /* FIXED (v4.11.0): P2-58 — RTT timestamps (100 Hz) */
#include <stdint.h>

/* ================================================================
 * TCP Congestion Control Constants
 * ================================================================ */
#define TCP_MSS             1460       /* Maximum Segment Size */
#define TCP_INITIAL_CWND    (2 * TCP_MSS)  /* Initial congestion window */
#define TCP_INITIAL_SSTHRESH  65535    /* Initial slow start threshold */

/* RTT estimation constants (RFC 6298) */
#define TCP_RTT_ALPHA       7         /* Alpha = 1/8 (in 1/8 units: 1) */
#define TCP_RTT_BETA        3         /* Beta  = 1/4 (in 1/4 units: 1) */
#define TCP_RTO_INITIAL     1000      /* Initial RTO in ms (RFC 6298 §2.1) */
#define TCP_RTO_MIN         1000      /* Minimum RTO in ms (RFC 6298 §2.4) */
#define TCP_RTO_MAX         60000     /* Maximum RTO in ms */

/* ================================================================
 * TCP Congestion State per Socket
 * ================================================================ */
struct tcp_cong_data {
    struct tcp_cong_data *next; /* FIXED (v4.5.1): P2-TCP-DYNAMIC — list link */
    uint32_t cwnd;           /* Congestion window (bytes) */
    uint32_t ssthresh;       /* Slow start threshold (bytes) */
    uint32_t rtt;            /* Smoothed round-trip time (ms) */
    uint32_t rttvar;         /* RTT mean deviation (ms) */
    uint32_t srto;           /* Retransmission timeout (ms) */
    uint32_t rtt_seq;        /* Sequence number being timed */
    uint32_t rtt_ts;         /* Timestamp when timed segment was sent */
    int      rtt_measuring;  /* Whether we are measuring RTT */
    int      dup_ack_count;  /* Duplicate ACK counter */
    uint32_t last_ack;       /* Last received ACK number */
    uint32_t recover_seq;    /* Recovery sequence number */
    uint32_t high_seq;       /* FIXED (v4.3.4): TCP-003 — highest seq sent */
    int      cong_state;     /* Current congestion state */
    int      window_scale;   /* Window scale shift count */
    int      sack_ok;        /* SACK permitted */
    int      timestamp_ok;   /* Timestamp option supported */
    uint32_t recent_ts;      /* Most recent timestamp from peer */
    uint32_t last_ts_sent;   /* Last timestamp we sent */
    int      sock_id;        /* FIXED (v4.2.1): socket ID for slot validation (BUG-NET-H6) */
};

/* ================================================================
 * Congestion data storage
 * ================================================================ */
/* FIXED (v4.5.1): P2-TCP-DYNAMIC — dynamic list replaces the fixed
 * tcp_cong_data[16] array, so congestion state scales with sockets. */
static struct tcp_cong_data *tcp_cong_head = NULL;
static spinlock_t tcp_cong_lock;

/* ================================================================
 * Init
 * ================================================================ */
void tcp_cong_init(void) {
    spin_init(&tcp_cong_lock);
    tcp_cong_head = NULL;

    log_printf(LOG_LEVEL_INFO, "tcp_cong: TCP Reno congestion control initialized\n");
}

/* ================================================================
 * Internal: Initialize congestion data for a new socket
 * ================================================================ */
void tcp_cong_socket_init(int sock_id) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);

    /* Find existing congestion state, or allocate a fresh node. */
    struct tcp_cong_data *cd = NULL;
    for (struct tcp_cong_data *c = tcp_cong_head; c; c = c->next) {
        if (c->sock_id == sock_id) { cd = c; break; }
    }
    if (!cd) {
        cd = kmalloc(sizeof(*cd));
        if (!cd) { spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags); return; }
        memset(cd, 0, sizeof(*cd));
        cd->sock_id = sock_id;
        cd->next = tcp_cong_head;
        tcp_cong_head = cd;
    }

    cd->cwnd = TCP_INITIAL_CWND;
    cd->ssthresh = TCP_INITIAL_SSTHRESH;
    cd->rtt = 0;
    cd->rttvar = 0;
    cd->srto = TCP_RTO_INITIAL;
    cd->rtt_measuring = 0;
    cd->dup_ack_count = 0;
    cd->last_ack = 0;
    cd->cong_state = TCP_CONG_SLOW_START;
    cd->high_seq = 0;  /* FIXED (v4.3.4): TCP-003 */
    cd->window_scale = 0;
    cd->sack_ok = 0;
    cd->timestamp_ok = 0;

    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* FIXED (v4.5.1): P2-TCP-DYNAMIC — release a socket's congestion state
 * (called from tcp_socket_free in net.c when a socket is destroyed). */
void tcp_cong_socket_free(int sock_id) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data **pp = &tcp_cong_head;
    while (*pp && (*pp)->sock_id != sock_id) pp = &(*pp)->next;
    if (*pp) {
        struct tcp_cong_data *victim = *pp;
        *pp = victim->next;
        kfree(victim);
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* FIXED (v4.6.0): RPT-§11.4 — seed the ACK bookkeeping at handshake time.
 *
 * tcp_cong_socket_init() starts last_ack/high_seq at 0.  The first ACK
 * after the 3-way handshake would then look like it acknowledged the whole
 * 32-bit ISN range, and tcp_cong_on_ack() would grow cwnd by ~isn bytes in
 * one step (effectively disabling congestion control).  net.c calls this
 * right after establishing the connection with the real snd_una. */
static struct tcp_cong_data *tcp_cong_find_slot(int sock_id);  /* defined below */

void tcp_cong_set_initial_snd_una(int sock, uint32_t snd_una) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (cd) {
        cd->last_ack = snd_una;
        cd->high_seq = snd_una;
        cd->dup_ack_count = 0;
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* ================================================================
 * Internal: Find congestion data for a socket
 * ================================================================ */
static struct tcp_cong_data *tcp_cong_find_slot(int sock_id) {
    for (struct tcp_cong_data *cd = tcp_cong_head; cd; cd = cd->next) {
        if (cd->sock_id == sock_id) return cd;
    }
    return NULL;
}

/* Serial-number comparison for ACK values (RFC 1982). */
static inline int cong_seq_gt(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

/* FIXED (v4.6.0): RPT-§11.4 — every tcp_cong_* entry point is reachable
 * from the retransmit timer IRQ (tcp_retransmit_timer → tcp_cong_on_timeout)
 * while the same lock is held from task context (tcp_process_ack →
 * tcp_cong_on_ack).  A plain spin_lock here self-deadlocked whenever the
 * timer interrupted a task inside one of these critical sections — the
 * same class of bug v4.5.2 fixed for tcp_lock but only half-way (the
 * report's "timer IRQ path holds an ordinary spin_lock" finding).
 * All critical sections below now disable interrupts on the local CPU via
 * spin_lock_irqsave_ex()/spin_unlock_irqrestore_ex(). */

/* ================================================================
 * RTT Estimation (Karn's algorithm)
 * ================================================================ */
static void tcp_cong_update_rtt(struct tcp_cong_data *cd, uint32_t measured_rtt) {
    if (measured_rtt == 0) {
        return;  /* RTT=0 is invalid, skip update */
    }
    if (cd->rtt == 0) {
        /* First RTT measurement */
        cd->rtt = measured_rtt;
        cd->rttvar = measured_rtt / 2;
    } else {
        /* RFC 6298: SRTT = (1 - alpha) * SRTT + alpha * R' */
        /* Using alpha = 1/8: SRTT = 7/8 * SRTT + 1/8 * R' */
        int32_t diff = (int32_t)measured_rtt - (int32_t)cd->rtt;
        if (diff < 0) diff = -diff;
        cd->rttvar = (3 * cd->rttvar + (uint32_t)diff) / 4;
        cd->rtt = (7 * cd->rtt + measured_rtt) / 8;
    }

    /* RTO = SRTT + 4 * RTTVAR */
    cd->srto = cd->rtt + 4 * cd->rttvar;
    if (cd->srto < TCP_RTO_MIN) cd->srto = TCP_RTO_MIN;
    if (cd->srto > TCP_RTO_MAX) cd->srto = TCP_RTO_MAX;
}

/* ================================================================
 * Congestion Control on ACK — Reno / NewReno
 *
 * FIXED (v4.6.0): RPT-§11.4 — correctness rewrite:
 *  - cwnd grows only on a NEW ACK; duplicate ACKs must not inflate the
 *    window (the old code ran the slow-start/avoidance growth path for
 *    duplicate ACKs too, so a loss burst inflated instead of shrinking);
 *  - fast retransmit is decided from the CURRENT congestion state, not
 *    from a snapshot taken before the state machine ran;
 *  - an ACK that does not advance last_ack is ignored.
 * ================================================================ */
void tcp_cong_on_ack(int sock, uint32_t ack_seq, int dup_ack_count) {
    (void)dup_ack_count;   /* duplicate counting is tracked below */
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (!cd || cd->cwnd == 0) {
        spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
        return;
    }

    if (ack_seq == cd->last_ack) {
        /* Duplicate ACK: count only (no window growth). */
        cd->dup_ack_count++;
    } else if (cong_seq_gt(ack_seq, cd->last_ack)) {
        uint32_t newly_acked = ack_seq - cd->last_ack;
        cd->dup_ack_count = 0;

        if (cong_seq_gt(ack_seq, cd->high_seq)) cd->high_seq = ack_seq;

        /* FIXED (v4.2.1): Reset RTO backoff on successful ACK. */
        if (cd->srto > TCP_RTO_INITIAL && cd->rtt > 0) {
            cd->srto = cd->rtt + 4 * cd->rttvar;
            if (cd->srto < TCP_RTO_MIN) cd->srto = TCP_RTO_MIN;
            if (cd->srto > TCP_RTO_MAX) cd->srto = TCP_RTO_MAX;
        }

        switch (cd->cong_state) {
        case TCP_CONG_SLOW_START:
            /* Slow start: grow by the number of bytes acknowledged. */
            cd->cwnd += newly_acked;
            if (cd->cwnd >= cd->ssthresh) {
                cd->cwnd = cd->ssthresh;
                cd->cong_state = TCP_CONG_AVOIDANCE;
            }
            break;

        case TCP_CONG_AVOIDANCE: {
            /* Congestion avoidance: cwnd += MSS*MSS/cwnd per ACK. */
            uint32_t inc = (uint32_t)(((uint64_t)TCP_MSS * TCP_MSS) / cd->cwnd);
            if (inc == 0) inc = 1;
            cd->cwnd += inc;
            break;
        }

        case TCP_CONG_RECOVERY:
            if (cong_seq_gt(cd->recover_seq, ack_seq)) {
                /* Partial ACK (NewReno): another segment was lost in the
                 * same window — retransmit it and deflate the window. */
                cd->ssthresh = cd->cwnd / 2;
                if (cd->ssthresh < 2 * TCP_MSS) cd->ssthresh = 2 * TCP_MSS;
                cd->cwnd = cd->ssthresh + 3 * TCP_MSS;
                cd->dup_ack_count = 0;
            } else {
                /* Full ACK: leave fast recovery. */
                cd->cwnd = cd->ssthresh;
                cd->cong_state = TCP_CONG_AVOIDANCE;
                cd->dup_ack_count = 0;
            }
            break;

        case TCP_CONG_LOSS:
            if (cong_seq_gt(ack_seq, cd->recover_seq) ||
                ack_seq == cd->recover_seq) {
                cd->cong_state = TCP_CONG_SLOW_START;
                cd->dup_ack_count = 0;
            }
            break;
        }
        cd->last_ack = ack_seq;
    }

    /* Fast Retransmit: the third duplicate ACK of an outstanding segment.
     * net.c then re-sends from snd_una (tcp_enter_fast_recovery()). */
    if (cd->dup_ack_count == 3 &&
        cd->cong_state != TCP_CONG_RECOVERY && cd->cong_state != TCP_CONG_LOSS) {
        cd->ssthresh = cd->cwnd / 2;
        if (cd->ssthresh < 2 * TCP_MSS) cd->ssthresh = 2 * TCP_MSS;
        cd->cwnd = cd->ssthresh + 3 * TCP_MSS;
        cd->recover_seq = cd->high_seq;
        cd->cong_state = TCP_CONG_RECOVERY;
        log_printf(LOG_LEVEL_DEBUG,
                   "tcp_cong: fast retransmit sock=%d cwnd=%u ssthresh=%u recover=%u\n",
                   sock, cd->cwnd, cd->ssthresh, cd->recover_seq);
    }

    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* ================================================================
 * Congestion Control on Timeout — NewReno (FIXED v4.3.4: TCP-003)
 * ================================================================ */
void tcp_cong_on_timeout(int sock) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (!cd || cd->cwnd == 0) {
        spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
        return;
    }

    /* Set ssthresh to max(cwnd/2, 2*MSS) */
    cd->ssthresh = cd->cwnd / 2;
    if (cd->ssthresh < 2 * TCP_MSS) {
        cd->ssthresh = 2 * TCP_MSS;
    }

    /* Reset congestion window to 1 MSS */
    cd->cwnd = TCP_MSS;

    /* Back off RTO (exponential backoff).
     * FIXED (v4.2.1): srto is reset on successful ACK in tcp_cong_on_ack
     * to prevent permanent RTO inflation after a single timeout. (BUG-NET-M11) */
    cd->srto = cd->srto * 2;
    if (cd->srto > TCP_RTO_MAX) {
        cd->srto = TCP_RTO_MAX;
    }

    /* FIXED (v4.3.4): TCP-003 — Enter TCP_CONG_LOSS state */
    cd->recover_seq = cd->high_seq;  /* NewReno: recovery point */
    cd->cong_state = TCP_CONG_LOSS;
    cd->dup_ack_count = 0;
    cd->rtt_measuring = 0;  /* Karn: don't use RTT from retransmitted segments */

    log_printf(LOG_LEVEL_DEBUG,
               "tcp_cong: timeout sock=%d, cwnd=%u, ssthresh=%u, rto=%u\n",
               sock, cd->cwnd, cd->ssthresh, cd->srto);

    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* ================================================================
 * Window Scale Option (RFC 1323) - Helpers
 * ================================================================ */
void tcp_cong_set_window_scale(int sock, int shift_cnt) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (cd) {
        if (shift_cnt >= 0 && shift_cnt <= 14) {
            cd->window_scale = shift_cnt;
        }
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

int tcp_cong_get_window_scale(int sock) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    int scale = 0;
    if (cd) {
        scale = cd->window_scale;
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
    return scale;
}

/* ================================================================
 * Get effective send window (min of cwnd and receiver window)
 *
 * FIXED (v4.6.0): RPT-§11.4 — the old version floored the result at one
 * MSS, so a peer advertising a ZERO window still got a full segment every
 * call (and the caller had no way to tell "blocked").  Return the true
 * minimum, including 0; tcp_send() treats 0 as "cannot send now".
 * ================================================================ */
uint32_t tcp_cong_get_effective_window(int sock, uint16_t rcv_window) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    uint32_t eff_win = TCP_MSS;

    if (cd) {
        /* Scale the receiver window if window scale option is in use */
        uint32_t scaled_rwnd = (uint32_t)rcv_window << cd->window_scale;
        eff_win = cd->cwnd;
        if (scaled_rwnd < eff_win) eff_win = scaled_rwnd;
    } else {
        eff_win = 0;   /* no congestion state: do not send */
    }

    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
    return eff_win;
}

/* ================================================================
 * Get current RTO for a socket
 * ================================================================ */
uint32_t tcp_cong_get_rto(int sock) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    uint32_t rto = TCP_RTO_INITIAL;
    if (cd) {
        rto = cd->srto;
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
    return rto;
}

/* ================================================================
 * Start RTT measurement for a sequence number
 *
 * FIXED (v4.11.0): P2-58 — this used to store the literal 0 as the
 * timestamp, so any completed measurement would have produced a bogus
 * sample; it also had no caller.  net.c now starts a measurement for every
 * first-transmission data segment (never for a retransmission: Karn's
 * rule), and the completion side computes the real elapsed time.
 * ================================================================ */
void tcp_cong_start_rtt_measure(int sock, uint32_t seq) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (cd && !cd->rtt_measuring) {
        cd->rtt_seq = seq;
        cd->rtt_measuring = 1;
        /* 100 Hz tick counter → milliseconds.  One sample in flight at a
         * time is enough for RFC 6298 (net.c only starts one per ACK gap). */
        cd->rtt_ts = (uint32_t)(perf.uptime_ticks * 10u);
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}

/* ================================================================
 * Complete RTT measurement when ACK is received
 *
 * FIXED (v4.11.0): P2-58 — the old body ignored `ack_seq` and took the RTT
 * as a caller-supplied argument that no caller ever provided.  Now the
 * sample is only taken when the ACK actually acknowledges the timed
 * sequence number (ACK covers seq+1), so a later ACK cannot report a
 * shorter-than-real RTT; retransmission clears rtt_measuring in
 * tcp_cong_on_timeout(), which implements Karn's rule.
 * ================================================================ */
void tcp_cong_complete_rtt_measure(int sock, uint32_t ack_seq) {
    uint64_t cflags = spin_lock_irqsave_ex(&tcp_cong_lock);
    struct tcp_cong_data *cd = tcp_cong_find_slot(sock);
    if (cd && cd->rtt_measuring && cong_seq_gt(ack_seq, cd->rtt_seq)) {
        uint32_t now_ms = (uint32_t)(perf.uptime_ticks * 10u);
        uint32_t sample = now_ms - cd->rtt_ts;
        tcp_cong_update_rtt(cd, sample);
        cd->rtt_measuring = 0;
    }
    spin_unlock_irqrestore_ex(&tcp_cong_lock, cflags);
}