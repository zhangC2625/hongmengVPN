#ifndef NATIVE_CORE_LWIPOPTS_H
#define NATIVE_CORE_LWIPOPTS_H

/* Pure user-space TUN stack: NO_SYS=1 (single epoll thread, zero extra lwIP threads). */
#define NO_SYS                          1
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_TIMERS                     1
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0
#define LWIP_NETIF_API                  0
#define LWIP_NETIF_STATUS_CALLBACK      0
#define LWIP_NETIF_LINK_CALLBACK        0
#define LWIP_NETIF_LOOPBACK             0
#define LWIP_HAVE_LOOPIF                0

/* Protocols needed for TUN -> proxy forwarding */
#define LWIP_IPV4                       1
#define LWIP_IPV6                       1
#define LWIP_IPV6_FORWARD               0
#define LWIP_IPV6_MLD                   0
#define LWIP_IPV6_AUTOCONFIG            0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT   0
#define LWIP_IPV6_NUM_ADDRESSES         2
#define LWIP_ARP                        0
#define LWIP_ETHERNET                   0
#define LWIP_ICMP                       1
#define LWIP_ICMP6                      1
#define LWIP_RAW                        1
#define LWIP_UDP                        1
#define LWIP_UDPLITE                    0
#define LWIP_TCP                        1
#define LWIP_DHCP                       0
#define LWIP_AUTOIP                     0
#define LWIP_IGMP                       0
#define LWIP_DNS                        0
#define LWIP_SNMP                       0

/* Strict low-memory mobile pool sizing */
#define MEM_LIBC_MALLOC                 1
#define MEMP_MEM_MALLOC                 1
#define MEM_ALIGNMENT                   8
#define PBUF_POOL_SIZE                  64
#define PBUF_POOL_BUFSIZE               1536
#define TCP_MSS                         1360
#define TCP_WND                         (64 * 1024)
#define TCP_SND_BUF                     (64 * 1024)
#define TCP_SND_QUEUELEN                128
#define TCP_OVERSIZE                    TCP_MSS
#define TCP_QUEUE_OOSEQ                 1
#define TCP_LISTEN_BACKLOG              0
#define TCP_SYNMAXRTX                   4
#define TCP_MAXRTX                      6
#define MEMP_NUM_TCP_PCB                128
#define MEMP_NUM_TCP_PCB_LISTEN         2
#define MEMP_NUM_TCP_SEG                128
#define MEMP_NUM_UDP_PCB                64
#define MEMP_NUM_RAW_PCB                4
#define MEMP_NUM_PBUF                   64
#define MEMP_NUM_SYS_TIMEOUT            16
#define IP_REASSEMBLY                   1
#define IP_FRAG                         1
#define IP_REASS_MAX_PBUFS              16
#define LWIP_IPV6_REASS                 1
#define LWIP_IPV6_FRAG                  1
#define LWIP_CHECKSUM_ON_COPY           1
#define LWIP_WND_SCALE                  1
#define TCP_RCV_SCALE                   2

/* Zero stats, zero debug logs */
#define LWIP_STATS                      0
#define LWIP_STATS_DISPLAY              0
#define LWIP_DEBUG                      0
#define LWIP_NOASSERT                   1
#define LWIP_PLATFORM_DIAG(x)
#define LWIP_PLATFORM_ASSERT(x)

/* Checksum: calculate software checksums on TUN packets */
#define CHECKSUM_GEN_IP                 1
#define CHECKSUM_GEN_UDP                1
#define CHECKSUM_GEN_TCP                1
#define CHECKSUM_GEN_ICMP               1
#define CHECKSUM_GEN_ICMP6              1
#define CHECKSUM_CHECK_IP               0
#define CHECKSUM_CHECK_UDP              0
#define CHECKSUM_CHECK_TCP              0
#define CHECKSUM_CHECK_ICMP             0
#define CHECKSUM_CHECK_ICMP6            0

/* Byte order (ARM64 Linux/OHOS is little endian) */
#ifndef BYTE_ORDER
#define BYTE_ORDER                      LITTLE_ENDIAN
#endif

#define LWIP_CHKSUM_ALGORITHM           3
#define LWIP_TIMEVAL_PRIVATE            0
#define LWIP_POSIX_SOCKETS_IO_NAMES     0
#define LWIP_DISABLE_TCP_SANITY_CHECKS  0
#define LWIP_DISABLE_MEMP_SANITY_CHECKS 0

#endif /* NATIVE_CORE_LWIPOPTS_H */
