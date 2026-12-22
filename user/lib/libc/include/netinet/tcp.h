/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NETINET_TCP_H
#define _NETINET_TCP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// TCP-level (IPPROTO_TCP) sockopts — must match kernel/net/net.h.
#define TCP_NODELAY     1
#define TCP_MAXSEG      2
#define TCP_KEEPIDLE    4
#define TCP_KEEPINTVL   5
#define TCP_KEEPCNT     6
#define TCP_CORK        3       // hold back partial segments while set
#define TCP_SYNCNT      7       // SYN retransmissions before giving up
#define TCP_LINGER2     8       // orphaned FIN_WAIT2 lifetime, seconds
#define TCP_DEFER_ACCEPT 9      // seconds to wait for data before accept()
#define TCP_WINDOW_CLAMP 10     // bound on the advertised window
#define TCP_INFO        11
#define TCP_QUICKACK    12      // acknowledge at once instead of delaying
#define TCP_USER_TIMEOUT 18     // ms unacknowledged data may stay queued
#define TCP_NOTSENT_LOWAT 25    // poll writable below this many unsent bytes
/* Options this system does not implement: ENOPROTOOPT. */
#define TCP_REPAIR      19
#define TCP_FASTOPEN    23
#define TCP_ULP         31
#define TCP_FASTOPEN_CONNECT 30
#define TCP_CONGESTION  13      // char[TCP_CA_NAME_MAX]: "cubic", "reno"
#define TCP_CA_NAME_MAX 16

// tcpi_options bits
#define TCPI_OPT_TIMESTAMPS  1
#define TCPI_OPT_SACK        2
#define TCPI_OPT_WSCALE      4
#define TCPI_OPT_ECN         8
#define TCPI_OPT_ECN_SEEN    16

// Connection state values (tcpi_state).
#define TCP_ESTABLISHED   1
#define TCP_SYN_SENT      2
#define TCP_SYN_RECV      3
#define TCP_FIN_WAIT1     4
#define TCP_FIN_WAIT2     5
#define TCP_TIME_WAIT     6
#define TCP_CLOSE         7
#define TCP_CLOSE_WAIT    8
#define TCP_LAST_ACK      9
#define TCP_LISTEN        10
#define TCP_CLOSING       11

struct tcp_info {
    uint8_t  tcpi_state;
    uint8_t  tcpi_ca_state;
    uint8_t  tcpi_retransmits;
    uint8_t  tcpi_probes;
    uint8_t  tcpi_backoff;
    uint8_t  tcpi_options;
    uint8_t  tcpi_snd_wscale_rcv_wscale;
    uint8_t  tcpi_pad0;
    uint32_t tcpi_rto;
    uint32_t tcpi_ato;
    uint32_t tcpi_snd_mss;
    uint32_t tcpi_rcv_mss;
    uint32_t tcpi_unacked;
    uint32_t tcpi_sacked;
    uint32_t tcpi_lost;
    uint32_t tcpi_retrans;
    uint32_t tcpi_fackets;
    uint32_t tcpi_last_data_sent;
    uint32_t tcpi_last_ack_sent;
    uint32_t tcpi_last_data_recv;
    uint32_t tcpi_last_ack_recv;
    uint32_t tcpi_pmtu;
    uint32_t tcpi_rcv_ssthresh;
    uint32_t tcpi_rtt;
    uint32_t tcpi_rttvar;
    uint32_t tcpi_snd_ssthresh;
    uint32_t tcpi_snd_cwnd;
    uint32_t tcpi_advmss;
    uint32_t tcpi_reordering;
    uint32_t tcpi_rcv_rtt;
    uint32_t tcpi_rcv_space;
    uint32_t tcpi_total_retrans;
    uint64_t tcpi_pacing_rate;      // bytes per second
    uint64_t tcpi_max_pacing_rate;
    uint64_t tcpi_bytes_acked;
    uint64_t tcpi_bytes_received;
    uint32_t tcpi_segs_out;
    uint32_t tcpi_segs_in;
    uint32_t tcpi_notsent_bytes;
    uint32_t tcpi_min_rtt;
    uint32_t tcpi_data_segs_in;
    uint32_t tcpi_data_segs_out;
    uint64_t tcpi_delivery_rate;
    uint64_t tcpi_busy_time;
    uint64_t tcpi_rwnd_limited;
    uint64_t tcpi_sndbuf_limited;
    uint32_t tcpi_delivered;
    uint32_t tcpi_delivered_ce;
    uint64_t tcpi_bytes_sent;
    uint64_t tcpi_bytes_retrans;
    uint32_t tcpi_dsack_dups;
    uint32_t tcpi_reord_seen;
    uint32_t tcpi_rcv_ooopack;
    uint32_t tcpi_snd_wnd;
    uint32_t tcpi_rcv_wnd;
    uint32_t tcpi_rehash;
    uint16_t tcpi_total_rto;
    uint16_t tcpi_total_rto_recoveries;
    uint32_t tcpi_total_rto_time;
};

#ifdef __cplusplus
}
#endif

#endif /* _NETINET_TCP_H */
