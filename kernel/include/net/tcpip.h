/*
 * NeolyxOS TCP/IP Protocol Stack
 * 
 * Protocols:
 *   - IPv4 (IPv6 future)
 *   - ICMP (ping)
 *   - UDP (datagram)
 *   - TCP (reliable stream)
 *   - ARP (address resolution)
 *   - DHCP (auto-configuration)
 *   - DNS (name resolution)
 * 
 * Copyright (c) 2025 KetiveeAI.
 */

#ifndef NEOLYX_TCPIP_H
#define NEOLYX_TCPIP_H

#include <stdint.h>
#include "net/network.h"
#include "core/nx_sock.h"

/* ============ IP Protocol Numbers ============ */

#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17

/* ============ Ports ============ */

#define PORT_FTP_DATA   20
#define PORT_FTP        21
#define PORT_SSH        22
#define PORT_TELNET     23
#define PORT_SMTP       25
#define PORT_DNS        53
#define PORT_DHCP_S     67
#define PORT_DHCP_C     68
#define PORT_HTTP       80
#define PORT_HTTPS      443
#define PORT_NTP        123

/* ============ IPv4 Header ============ */

typedef struct {
    uint8_t version_ihl;        /* Version (4) + IHL (5) */
    uint8_t tos;                /* Type of Service */
    uint16_t total_length;      /* Total Length */
    uint16_t id;                /* Identification */
    uint16_t flags_frag;        /* Flags + Fragment Offset */
    uint8_t ttl;                /* Time To Live */
    uint8_t protocol;           /* Protocol */
    uint16_t checksum;          /* Header Checksum */
    ipv4_addr_t src;            /* Source Address */
    ipv4_addr_t dst;            /* Destination Address */
} __attribute__((packed)) ipv4_header_t;

#define IPV4_HEADER_LEN 20

/* ============ ICMP Header ============ */

typedef struct {
    uint8_t type;
    uint8_t code;
    uint16_t checksum;
    uint16_t id;
    uint16_t sequence;
} __attribute__((packed)) icmp_header_t;

#define ICMP_ECHO_REQUEST   8
#define ICMP_ECHO_REPLY     0

/* ============ UDP Header ============ */

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed)) udp_header_t;

#define UDP_HEADER_LEN 8

/* ============ TCP Header ============ */

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint8_t data_offset;        /* 4 bits + reserved */
    uint8_t flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed)) tcp_header_t;

#define TCP_HEADER_LEN 20

/* TCP Flags */
#define TCP_FIN     0x01
#define TCP_SYN     0x02
#define TCP_RST     0x04
#define TCP_PSH     0x08
#define TCP_ACK     0x10
#define TCP_URG     0x20

/* ============ ARP Header ============ */

typedef struct {
    uint16_t hw_type;           /* 1 = Ethernet */
    uint16_t proto_type;        /* 0x0800 = IPv4 */
    uint8_t hw_len;             /* 6 for MAC */
    uint8_t proto_len;          /* 4 for IPv4 */
    uint16_t operation;         /* 1 = request, 2 = reply */
    mac_addr_t sender_mac;
    ipv4_addr_t sender_ip;
    mac_addr_t target_mac;
    ipv4_addr_t target_ip;
} __attribute__((packed)) arp_header_t;

#define ARP_REQUEST 1
#define ARP_REPLY   2

/* ============ DHCP Header ============ */

typedef struct {
    uint8_t op;                 /* 1 = BOOTREQUEST, 2 = BOOTREPLY */
    uint8_t htype;              /* 1 = Ethernet */
    uint8_t hlen;               /* 6 = MAC length */
    uint8_t hops;               /* 0 for client */
    uint32_t xid;               /* Transaction ID */
    uint16_t secs;              /* Seconds elapsed */
    uint16_t flags;             /* Flags (0x8000 = broadcast) */
    uint32_t ciaddr;            /* Client IP (if known) */
    uint32_t yiaddr;            /* 'Your' IP (offered) */
    uint32_t siaddr;            /* Server IP */
    uint32_t giaddr;            /* Gateway IP */
    uint8_t chaddr[16];         /* Client MAC (padded) */
    uint8_t sname[64];          /* Server name */
    uint8_t file[128];          /* Boot filename */
    uint8_t options[312];       /* DHCP options */
} __attribute__((packed)) dhcp_packet_t;

/* DHCP Message Types */
#define DHCP_DISCOVER   1
#define DHCP_OFFER      2
#define DHCP_REQUEST    3
#define DHCP_DECLINE    4
#define DHCP_ACK        5
#define DHCP_NAK        6
#define DHCP_RELEASE    7
#define DHCP_INFORM     8

/* DHCP Option Codes */
#define DHCP_OPT_PAD            0
#define DHCP_OPT_SUBNET         1
#define DHCP_OPT_ROUTER         3
#define DHCP_OPT_DNS            6
#define DHCP_OPT_HOSTNAME       12
#define DHCP_OPT_DOMAIN         15
#define DHCP_OPT_BROADCAST      28
#define DHCP_OPT_REQUESTED_IP   50
#define DHCP_OPT_LEASE_TIME     51
#define DHCP_OPT_MSG_TYPE       53
#define DHCP_OPT_SERVER_ID      54
#define DHCP_OPT_PARAM_LIST     55
#define DHCP_OPT_END            255

/* DHCP Magic Cookie */
#define DHCP_MAGIC_COOKIE       0x63825363

/* ============ DHCP API ============ */

/**
 * Perform DHCP discovery and configuration.
 * Returns 0 on success, -1 on failure.
 */
int dhcp_discover(net_interface_t *iface);

/**
 * Process incoming DHCP response.
 */
void dhcp_input(net_interface_t *iface, void *data, uint32_t len);

/* ============ Socket Types ============ */

typedef enum {
    SOCK_STREAM = 1,    /* TCP */
    SOCK_DGRAM = 2,     /* UDP */
    SOCK_RAW = 3,       /* Raw IP */
} socket_type_t;

/* ============ Socket Address ============ */

/* Same layout as the public nx_sockaddr_in_t (core/nx_sock.h) */
typedef struct {
    uint16_t family;        /* AF_INET */
    uint16_t port;          /* Network byte order */
    ipv4_addr_t addr;
    uint8_t zero[8];
} sockaddr_in_t;

_Static_assert(sizeof(sockaddr_in_t) == sizeof(nx_sockaddr_in_t),
               "sockaddr_in_t must match nx_sockaddr_in_t");

#define TCP_OOO_MAX 4       /* out-of-order ranges kept per connection */

#define AF_INET 2

/* ============ Socket ============ */

typedef struct socket {
    int fd;
    socket_type_t type;
    int protocol;
    
    /* Local binding */
    ipv4_addr_t local_ip;
    uint16_t local_port;
    
    /* Remote (connected) */
    ipv4_addr_t remote_ip;
    uint16_t remote_port;
    int connected;
    
    /* TCP State */
    int tcp_state;
    uint32_t seq_num;           /* next sequence number to send (snd_nxt) */
    uint32_t ack_num;           /* next sequence number expected (rcv_nxt) */
    
    /* Buffers. TCP: byte stream. UDP: datagrams, each stored as a
     * 2-byte length followed by the payload. */
    uint8_t *rx_buffer;
    uint32_t rx_len;
    uint32_t rx_capacity;
    
    /* Interface */
    net_interface_t *iface;
    
    struct socket *next;
    
    /* Owner: only this process may use the descriptor */
    uint32_t owner_pid;
    
    /* TCP send side: bytes in tx_buffer[0..tx_len) start at sequence
     * snd_una and are kept until the peer acknowledges them. */
    uint32_t snd_una;
    uint32_t snd_wnd;           /* peer's advertised window */
    uint8_t *tx_buffer;
    uint32_t tx_len;
    uint32_t tx_capacity;
    uint8_t  fin_pending;       /* close() asked for a FIN not yet sent */
    uint8_t  fin_sent;
    uint8_t  peer_fin;          /* peer closed its side: EOF after rx drains */
    uint8_t  rst_seen;          /* connection reset or refused */
    uint16_t peer_mss;
    uint16_t retries;
    uint32_t rto_ms;
    uint64_t rto_deadline_ms;   /* 0 = no retransmission timer */
    uint64_t state_deadline_ms; /* TIME_WAIT / FIN_WAIT timeouts */
    uint8_t  user_closed;       /* fd released; free when the connection ends */

    /* Per-socket options (sock.setopt, core/nx_sock.h) */
    uint32_t connect_timeout_ms;
    uint32_t send_timeout_ms;
    uint32_t recv_timeout_ms;
    uint8_t  nonblock_connect;

    /* Connection outcome */
    uint8_t  connect_started;   /* connect() sent a SYN on this socket */
    uint8_t  connect_reported;  /* connect() already returned 0 once */
    uint8_t  dup_acks;          /* duplicate ACKs in a row (fast retransmit at 3) */
    int      sock_err;          /* ECONNREFUSED / ECONNRESET / ETIMEDOUT once failed */
    uint64_t connect_deadline_ms;

    /* Out-of-order receive: byte ranges [start, end) in sequence space
     * past ack_num, stored in rx_buffer at rx_len + (seq - ack_num) */
    uint32_t ooo_start[TCP_OOO_MAX];
    uint32_t ooo_end[TCP_OOO_MAX];
    uint8_t  ooo_count;
    uint8_t  ooo_fin;           /* a FIN was seen at ooo_fin_seq */
    uint32_t ooo_fin_seq;

    /* RTT estimation (RFC 6298, Karn's rule) */
    uint8_t  rtt_active;
    uint32_t rtt_seq;
    uint64_t rtt_start_ms;
    uint32_t srtt_ms;
    uint32_t rttvar_ms;
    uint32_t rto_base_ms;       /* RTO from the estimate, before backoff */
} socket_t;

/* TCP States */
#define TCP_CLOSED      0
#define TCP_LISTEN      1
#define TCP_SYN_SENT    2
#define TCP_SYN_RCVD    3
#define TCP_ESTABLISHED 4
#define TCP_FIN_WAIT_1  5
#define TCP_FIN_WAIT_2  6
#define TCP_CLOSE_WAIT  7
#define TCP_CLOSING     8
#define TCP_LAST_ACK    9
#define TCP_TIME_WAIT   10

/* ============ TCP/IP Stack API ============ */

/**
 * Initialize TCP/IP stack.
 */
void tcpip_init(void);

/**
 * Process incoming packet.
 */
void tcpip_input(net_interface_t *iface, void *data, uint32_t len);

/**
 * Calculate checksum.
 */
uint16_t tcpip_checksum(const void *data, uint32_t len);

/* ============ IP Layer ============ */

/**
 * Send IP packet.
 */
int ip_send(net_interface_t *iface, ipv4_addr_t dst, uint8_t proto,
            const void *data, uint32_t len);

/**
 * Process IP packet.
 */
void ip_input(net_interface_t *iface, void *data, uint32_t len);

/* ============ ICMP Layer ============ */

/**
 * Send ICMP echo (ping).
 */
int icmp_ping(net_interface_t *iface, ipv4_addr_t dst, uint16_t seq);

/**
 * Process ICMP packet.
 */
void icmp_input(net_interface_t *iface, ipv4_header_t *ip, void *data, uint32_t len);

/* ============ UDP Layer ============ */

/**
 * Send UDP packet.
 */
int udp_send(socket_t *sock, const void *data, uint32_t len);

/**
 * Process UDP packet.
 */
void udp_input(net_interface_t *iface, ipv4_header_t *ip, void *data, uint32_t len);

/* ============ TCP Layer ============ */

/**
 * Send TCP data.
 */
int tcp_send(socket_t *sock, const void *data, uint32_t len);

/**
 * Process TCP packet.
 */
void tcp_input(net_interface_t *iface, ipv4_header_t *ip, void *data, uint32_t len);

/**
 * TCP connect (client).
 */
int tcp_connect(socket_t *sock);

/**
 * TCP accept (server).
 */
socket_t *tcp_accept(socket_t *listen_sock);

/* ============ ARP Layer ============ */

/**
 * ARP lookup.
 */
int arp_resolve(net_interface_t *iface, ipv4_addr_t ip, mac_addr_t *mac);

/**
 * Process ARP packet.
 */
void arp_input(net_interface_t *iface, void *data, uint32_t len);

/**
 * Broadcast one ARP request for `ip` without waiting for the reply.
 */
int arp_request(net_interface_t *iface, ipv4_addr_t ip);

/* ============ Stack Services ============ */

/**
 * Protocol timers (ARP expiry, TCP retransmission and close timeouts).
 * Run by the network service thread.
 */
void tcpip_timers(void);

/**
 * Pseudo-random 32-bit value (not cryptographic).
 */
uint32_t net_random32(void);

/**
 * Kernel-internal UDP request/response: send `query` from a fresh
 * ephemeral port to dst:dport and wait up to timeout_ms for one reply
 * from dst:dport. Returns the reply length copied into resp, 0 on
 * timeout, or a negative errno.
 */
int net_udp_query(net_interface_t *iface, ipv4_addr_t dst, uint16_t dport,
                  const void *query, uint32_t qlen,
                  void *resp, uint32_t resp_cap, uint32_t timeout_ms);

/* ============ Socket API ============ */

/**
 * Create a socket.
 */
int socket_create(socket_type_t type, int protocol);

/**
 * Bind socket to address.
 */
int socket_bind(int fd, sockaddr_in_t *addr);

/**
 * Listen for connections.
 */
int socket_listen(int fd, int backlog);

/**
 * Accept connection.
 */
int socket_accept(int fd, sockaddr_in_t *addr);

/**
 * Connect to remote. TCP: blocks until the handshake completes (0), the
 * peer refuses (-ECONNREFUSED) or the connect timeout ends (-ETIMEDOUT);
 * with NX_SO_NONBLOCK_CONNECT returns -EINPROGRESS at once.
 * UDP: records the destination for send().
 */
int socket_connect(int fd, sockaddr_in_t *addr);

/**
 * Send data.
 */
int socket_send(int fd, const void *data, uint32_t len);

/**
 * Receive data. Returns bytes copied, 0 at end of stream (peer closed,
 * TCP), -EAGAIN when nothing arrived within the receive timeout (default
 * 0: never waits), or another negative errno.
 */
int socket_recv(int fd, void *buf, uint32_t len);

/**
 * Send to address (UDP).
 */
int socket_sendto(int fd, const void *data, uint32_t len, sockaddr_in_t *addr);

/**
 * Receive from address (UDP).
 */
int socket_recvfrom(int fd, void *buf, uint32_t len, sockaddr_in_t *addr);

/**
 * Close socket.
 */
int socket_close(int fd);

/**
 * sock.setopt (48): set an NX_SO_* option on a socket the caller owns.
 */
int socket_setopt(int fd, uint32_t name, uint32_t value);

/**
 * sock.poll (49) on kernel copies of the entries: fills revents, returns
 * how many entries are ready, 0 after timeout_ms. Validated by the caller.
 */
int socket_poll(nx_sock_pollfd_t *fds, uint32_t count, uint32_t timeout_ms);

#endif /* NEOLYX_TCPIP_H */
