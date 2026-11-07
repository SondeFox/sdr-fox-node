// SPDX-License-Identifier: MIT OR Apache-2.0
//
// lwIP for the X1: NO_SYS (main loop only), IPv4, one Ethernet netif over
// USB NCM, TCP for rtl_tcp (one client, ~4 Mbit/s) and HTTP, UDP for DHCP
// server and mDNS.
#pragma once

#include <stdint.h>

uint32_t hw_rand(void);

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_NETCONN 0
#define LWIP_SOCKET 0
#define LWIP_STATS 0
#define LWIP_TIMERS 1

#define MEM_ALIGNMENT 4
#define MEM_SIZE (40 * 1024)
#define MEMP_NUM_PBUF 32
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_TCP_PCB 8
#define MEMP_NUM_TCP_PCB_LISTEN 3
#define MEMP_NUM_TCP_SEG 64
#define MEMP_NUM_SYS_TIMEOUT (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)
#define PBUF_POOL_SIZE 12
#define PBUF_POOL_BUFSIZE 1536

#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_ARP 1
#define LWIP_ETHERNET 1
#define LWIP_ICMP 1
#define LWIP_RAW 0
#define LWIP_DHCP 0
#define LWIP_AUTOIP 0
#define LWIP_IGMP 1
#define LWIP_DNS 0
#define LWIP_UDP 1
// DHCP server: clients send from 0.0.0.0, which ip4_input drops as a
// broadcast source unless link-layer-addressed UDP is accepted for port 67
// (as in TinyUSB's net_lwip_webserver lwipopts.h).
#define LWIP_IP_ACCEPT_UDP_PORT(port) ((port) == PP_NTOHS(67))
#define LWIP_TCP 1
#define LWIP_BROADCAST_PING 0
#define IP_REASSEMBLY 0
#define IP_FRAG 0
#define ETHARP_SUPPORT_STATIC_ENTRIES 0

#define TCP_MSS 1460
#define TCP_WND (4 * TCP_MSS)
// Up to ~20 KB in flight to the host: enough for USB scheduling gaps at
// 0.5 MB/s, small enough that a stalled client cannot exhaust MEM_SIZE.
#define TCP_SND_BUF (14 * TCP_MSS)
#define TCP_SND_QUEUELEN (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_SNDLOWAT (TCP_SND_BUF / 4)
#define TCP_OVERSIZE TCP_MSS
#define LWIP_TCP_KEEPALIVE 1
#define TCP_LISTEN_BACKLOG 1
#define LWIP_TCP_SACK_OUT 0
#define LWIP_WND_SCALE 0

#define LWIP_NETIF_HOSTNAME 1
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK 0
#define LWIP_NETIF_EXT_STATUS_CALLBACK 1
#define LWIP_NUM_NETIF_CLIENT_DATA 1
#define LWIP_SINGLE_NETIF 1

#define LWIP_MDNS_RESPONDER 1
#define LWIP_MDNS_SEARCH 0
#define MDNS_MAX_SERVICES 4

#define LWIP_RAND() hw_rand()

#define CHECKSUM_GEN_IP 1
#define CHECKSUM_GEN_UDP 1
#define CHECKSUM_GEN_TCP 1
#define CHECKSUM_GEN_ICMP 1
#define CHECKSUM_CHECK_IP 1
#define CHECKSUM_CHECK_UDP 1
#define CHECKSUM_CHECK_TCP 1
#define LWIP_CHKSUM_ALGORITHM 3
