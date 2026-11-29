#ifndef JELLYOS_LWIPOPTS_H
#define JELLYOS_LWIPOPTS_H

// Minimal lwIP configuration for JellyOS: raw API only, no sockets, no threads.
// Based on pico-examples pico_w/wifi/lwipopts_examples_common.h, trimmed to what a
// handful of UDP datagrams per second and the web page's HTTP requests need.

#define NO_SYS 1
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0

#define MEM_LIBC_MALLOC 0 // required by the threadsafe_background arch
#define MEM_ALIGNMENT 4
#define MEM_SIZE 16000 // room for the copies of the generated web answers, see below
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_TCP_PCB 8          // a phone's browser opens a few connections at once
#define MEMP_NUM_TCP_PCB_LISTEN 2
#define MEMP_NUM_TCP_SEG 32
#define MEMP_NUM_SYS_TIMEOUT 12
#define PBUF_POOL_SIZE 16

#define LWIP_ARP 1
#define LWIP_ETHERNET 1
#define LWIP_ICMP 1
#define LWIP_RAW 1
#define LWIP_UDP 1
#define LWIP_TCP 1
#define TCP_MSS 1460
#define TCP_WND (4 * TCP_MSS)
#define TCP_SND_BUF (4 * TCP_MSS)

#define LWIP_DHCP 1 // stations get their lease from the AP jelly
#define LWIP_DNS 1
#define LWIP_IPV4 1
#define LWIP_IPV6 0

#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK 1
#define LWIP_NETIF_HOSTNAME 1
#define LWIP_NETIF_TX_SINGLE_PBUF 1
#define LWIP_CHKSUM_ALGORITHM 3
#define DHCP_DOES_ARP_CHECK 0
#define LWIP_DHCP_DOES_ACD_CHECK 0

#define LWIP_STATS 0
#define LWIP_DEBUG 0

// The web page (jell_web.cpp): files from flash (web/, compiled in by CMake), three
// generated files, one POST endpoint, keep-alive so the page's polling reuses a connection.
#define HTTPD_FSDATA_FILE "pico_fsdata.inc"
#define LWIP_HTTPD_CUSTOM_FILES 1
#define LWIP_HTTPD_DYNAMIC_HEADERS 1
#define LWIP_HTTPD_SUPPORT_POST 1
#define LWIP_HTTPD_SUPPORT_11_KEEPALIVE 1
#define LWIP_HTTPD_SSI 0
#define LWIP_HTTPD_CGI 0
#define LWIP_HTTPD_MAX_REQUEST_URI_LEN 63
#define HTTPD_MAX_RETRIES 8
// httpd hands file data to TCP without copying it, so the bytes must stay put until they are
// acknowledged. True for the files in flash; not for the generated answers (state, frame,
// update status), whose buffers go back to their pool when httpd closes the file, which can
// be before a retransmission. Copy those.
#define HTTP_IS_DATA_VOLATILE(hs) \
    (((hs)->handle != NULL && ((hs)->handle->flags & FS_FILE_FLAGS_CUSTOM) != 0) ? TCP_WRITE_FLAG_COPY : 0)

#endif
