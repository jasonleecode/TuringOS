/*
 * netd — the TuringOS network server.
 * Copyright (c) 2026 Jason Lee <jasonlee@turingos.org>
 * License: MIT
 *
 * Phase 1 of decomposing native_shell's in-process network stack into an
 * isolated server.  netd owns:
 *   - the virtio-net NIC, mapped via the io-managed **vbus** (NOT sigma0 — so
 *     netd never gets raw physical memory access), plus its DMA rings;
 *   - the whole lwIP TCP/IP stack (tcpip thread started by lwip's l4libinit
 *     constructor before main) + DHCP/static IP config.
 * It exposes a minimal TCP-client socket interface over IPC (Net_svr,
 * net_ipc.h): tcp_connect / send / recv / close.  Clients use the network
 * purely through this gate, so they no longer need lwIP or sigma0.
 *
 * The device driver and DMA queue management live in virtio_net.cc.
 */

#include "virtio_net.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <cerrno>
#include <set>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

#include <lwip/tcpip.h>
#include <lwip/netifapi.h>
#include <lwip/sockets.h>
#include <lwip/sys.h>
#include <lwip/ip4_addr.h>
#include <lwip/netif.h>
#include <lwip/dns.h>
#include <lwip/netdb.h>
#include <lwip/prot/icmp.h>
#include <lwip/prot/ip4.h>

#include <sys/time.h>
#include <ctime>

#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/re/namespace>
#include <l4/util/util.h>
#include <l4/re/util/br_manager>
#include <l4/re/util/object_registry>
#include <l4/sys/cxx/ipc_epiface>
#include <l4/sys/consts.h>

#include <pthread.h>
#include <pthread-l4.h>

#include <l4/turingos/net_ipc.h>

static struct netif n_netif;
static bool g_net_stack_ready = false;

/* ------------------------------------------------------------------ */
/* DHCP client                                                          */
/* ------------------------------------------------------------------ */
static bool do_dhcp(int timeout_ms)
{
  printf("[netd] dhcp: requesting lease on vn0 ...\n");
  if (netifapi_dhcp_start(&n_netif) != ERR_OK) {
    printf("[netd] dhcp: dhcp_start failed\n");
    return false;
  }

  int waited = 0;
  while (waited < timeout_ms && !dhcp_supplied_address(&n_netif)) {
    sys_msleep(100);
    waited += 100;
  }
  if (!dhcp_supplied_address(&n_netif)) {
    printf("[netd] dhcp: no offer after %d ms\n", timeout_ms);
    return false;
  }

  printf("[netd] dhcp: bound IP %s", ip4addr_ntoa(netif_ip4_addr(&n_netif)));
  printf(" netmask %s", ip4addr_ntoa(netif_ip4_netmask(&n_netif)));
  printf(" gw %s\n", ip4addr_ntoa(netif_ip4_gw(&n_netif)));

  if (ip_addr_isany(dns_getserver(0))) {
    ip_addr_t dns;
    IP_ADDR4(&dns, 10, 0, 2, 3);
    dns_setserver(0, &dns);
  }
  printf("[netd] dhcp: DNS %s\n", ipaddr_ntoa(dns_getserver(0)));
  return true;
}

/* ------------------------------------------------------------------ */
/* IP configuration                                                     */
/* ------------------------------------------------------------------ */
static void net_configure_ip()
{
  const char *cfg = getenv("IFCONFIG_IP4_vn0");
  if (!cfg)
    cfg = "10.0.2.15/24 via 10.0.2.2";

  if (strcmp(cfg, "dhcp") == 0) {
    if (do_dhcp(8000))
      return;
    printf("[netd] DHCP failed, falling back to static 10.0.2.15/24\n");
    cfg = "10.0.2.15/24 via 10.0.2.2";
  }

  ip4_addr_t ip, nm, gw;
  unsigned prefix = 24;
  char ip_str[20] = {}, gw_str[20] = {};
  unsigned ip0, ip1, ip2, ip3, gw0, gw1, gw2, gw3;

  int n = sscanf(cfg, "%u.%u.%u.%u/%u via %u.%u.%u.%u",
                 &ip0, &ip1, &ip2, &ip3, &prefix,
                 &gw0, &gw1, &gw2, &gw3);

  snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u", ip0, ip1, ip2, ip3);
  ip4addr_aton(ip_str, &ip);

  {
    unsigned p = (prefix > 32) ? 32 : prefix;
    unsigned m = p ? (~0u << (32 - p)) : 0u;
    char nm_str[20];
    snprintf(nm_str, sizeof(nm_str), "%u.%u.%u.%u",
             (m >> 24) & 0xff, (m >> 16) & 0xff,
             (m >> 8)  & 0xff,  m        & 0xff);
    ip4addr_aton(nm_str, &nm);
  }

  if (n >= 9) {
    snprintf(gw_str, sizeof(gw_str), "%u.%u.%u.%u", gw0, gw1, gw2, gw3);
    ip4addr_aton(gw_str, &gw);
  } else {
    ip4addr_aton("10.0.2.2", &gw);
  }

  LOCK_TCPIP_CORE();
  netif_set_addr(&n_netif, &ip, &nm, &gw);
  UNLOCK_TCPIP_CORE();

  {
    char ip_s[16], nm_s[16], gw_s[16];
    snprintf(ip_s, sizeof(ip_s), "%s", ip4addr_ntoa(&ip));
    snprintf(nm_s, sizeof(nm_s), "%s", ip4addr_ntoa(&nm));
    snprintf(gw_s, sizeof(gw_s), "%s", ip4addr_ntoa(&gw));
    printf("[netd] IP %s netmask %s gw %s\n", ip_s, nm_s, gw_s);
  }

  ip_addr_t dns_addr;
  IP_ADDR4(&dns_addr, 10, 0, 2, 3);
  dns_setserver(0, &dns_addr);
  printf("[netd] DNS server set to 10.0.2.3\n");
}

/* ------------------------------------------------------------------ */
/* Network stack bring-up                                               */
/* ------------------------------------------------------------------ */
static bool net_stack_init()
{
  if (!virtio_net_start(n_netif)) return false;
  net_configure_ip();

  g_net_stack_ready = true;
  printf("[netd] stack ready, IP %s\n",
         ip4addr_ntoa(netif_ip4_addr(&n_netif)));
  return true;
}

/* ------------------------------------------------------------------ */
/* Net_svr socket server                                                */
/* ------------------------------------------------------------------ */
namespace {

/* Open TCP connection handles.  Phase 1 uses the lwIP fd directly as the
 * opaque handle; the set guards against clients passing fds we never opened. */
static std::set<int> g_open_handles;

/* ---- ICMP ping helpers (ported from native_shell's cmd_ping.cc) ---- */
#define PING_DATA_SIZE  56u
#define PING_PKT_SIZE   (sizeof(struct icmp_echo_hdr) + PING_DATA_SIZE)
#define PING_ID         0xABCDu

static uint16_t icmp_chksum(const void *data, size_t len)
{
  const uint16_t *p = (const uint16_t *)data;
  uint32_t sum = 0;
  while (len > 1) { sum += *p++; len -= 2; }
  if (len) sum += *(const uint8_t *)p;
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

/* ---- Phase 2: echo-server worker threads ----
 * These run a whole server (bind/accept/echo) on their own detached pthread, so
 * the main server.loop stays responsive to other clients.  lwIP is thread-safe
 * (its tcpip thread + per-socket locking), so blocking socket calls here are
 * fine.  Started by the udp_echo / tcp_echo RPCs; run until netd exits. */
static volatile bool g_udp_echo_running = false;
static volatile bool g_tcp_echo_running = false;

static void *udp_echo_thread(void *arg)
{
  int port = (int)(long)arg;
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) { g_udp_echo_running = false; return nullptr; }
  int on = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  struct sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons((uint16_t)port);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    { printf("[netd] udp echo: bind port %d failed\n", port);
      close(s); g_udp_echo_running = false; return nullptr; }

  printf("[netd] udp echo server listening on port %d\n", port);
  char buf[1024];
  for (;;)
    {
      struct sockaddr_in cli{};
      socklen_t clen = sizeof(cli);
      ssize_t n = recvfrom(s, buf, sizeof(buf), 0,
                           (struct sockaddr *)&cli, &clen);
      if (n < 0) break;
      sendto(s, buf, (size_t)n, 0, (struct sockaddr *)&cli, clen);
    }
  close(s);
  g_udp_echo_running = false;
  return nullptr;
}

static void *tcp_echo_thread(void *arg)
{
  int port = (int)(long)arg;
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) { g_tcp_echo_running = false; return nullptr; }
  int on = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  struct sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons((uint16_t)port);
  addr.sin_addr.s_addr = INADDR_ANY;
  if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0
      || listen(srv, 4) < 0)
    { printf("[netd] tcp echo: bind/listen port %d failed\n", port);
      close(srv); g_tcp_echo_running = false; return nullptr; }

  printf("[netd] tcp echo server listening on port %d\n", port);
  for (;;)
    {
      struct sockaddr_in cli{};
      socklen_t clen = sizeof(cli);
      int cfd = accept(srv, (struct sockaddr *)&cli, &clen);
      if (cfd < 0) continue;
      const char *banner = "Hello from TuringOS netd TCP echo server!\r\n";
      send(cfd, banner, strlen(banner), 0);
      char buf[512];
      ssize_t n;
      while ((n = recv(cfd, buf, sizeof(buf), 0)) > 0)
        send(cfd, buf, (size_t)n, 0);
      close(cfd);
    }
  close(srv);
  g_tcp_echo_running = false;
  return nullptr;
}

/* Spawn a detached worker thread. */
static bool spawn_worker(void *(*fn)(void *), void *arg)
{
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  int r = pthread_create(&t, &a, fn, arg);
  pthread_attr_destroy(&a);
  return r == 0;
}

class Net_impl : public L4::Epiface_t<Net_impl, Net_svr>
{
public:
  long op_tcp_connect(Net_svr::Rights, l4_uint32_t ip_be, l4_uint16_t port,
                      l4_uint32_t &handle)
  {
    if (!g_net_stack_ready)
      return -L4_ENODEV;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      return -L4_ENOMEM;

    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = ip_be;          /* already network byte order */

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr),
                sizeof(addr)) < 0) {
      close(fd);
      return -L4_EIO;
    }

    /* Bound recv() so a client that waits for data (e.g. mqtt sub) lets netd's
     * server.loop poll instead of blocking it indefinitely.  op_recv maps the
     * timeout to EAGAIN; the client can retry. */
    struct timeval rtv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    g_open_handles.insert(fd);
    handle = (l4_uint32_t)fd;
    printf("[netd] tcp_connect -> handle %u (%s:%u)\n",
           handle, inet_ntoa(addr.sin_addr), port);
    return L4_EOK;
  }

  long op_send(Net_svr::Rights, l4_uint32_t handle,
               L4::Ipc::Array_ref<char const> data, l4_uint32_t &sent)
  {
    int fd = (int)handle;
    if (g_open_handles.find(fd) == g_open_handles.end())
      return -L4_EINVAL;

    ssize_t n = ::send(fd, data.data, data.length, 0);
    if (n < 0)
      return -L4_EIO;
    sent = (l4_uint32_t)n;
    return L4_EOK;
  }

  long op_recv(Net_svr::Rights, l4_uint32_t handle, l4_uint32_t max,
               L4::Ipc::Array_ref<char> &data)
  {
    int fd = (int)handle;
    if (g_open_handles.find(fd) == g_open_handles.end())
      return -L4_EINVAL;

    if (max > sizeof(_rxbuf))
      max = sizeof(_rxbuf);

    ssize_t n = ::recv(fd, _rxbuf, max, 0);   /* bounded by SO_RCVTIMEO */
    if (n < 0)
      {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          return -L4_EAGAIN;
        else
          return -L4_EIO;
      }

    /* A zero-byte result for a nonempty request is an orderly shutdown. */
    data = L4::Ipc::Array_ref<char>((unsigned short)n, _rxbuf);
    return L4_EOK;
  }

  long op_close(Net_svr::Rights, l4_uint32_t handle)
  {
    int fd = (int)handle;
    auto it = g_open_handles.find(fd);
    if (it == g_open_handles.end())
      return -L4_EINVAL;
    close(fd);
    g_open_handles.erase(it);
    return L4_EOK;
  }

  long op_ifconfig(Net_svr::Rights, L4::Ipc::Array_ref<char> &text)
  {
    int o = 0;
    auto app = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
      if (o >= (int)sizeof(_txtbuf)) return;
      va_list ap; va_start(ap, fmt);
      int w = vsnprintf(_txtbuf + o, sizeof(_txtbuf) - o, fmt, ap);
      va_end(ap);
      if (w > 0) o += w;
    };

    LOCK_TCPIP_CORE();
    if (!g_net_stack_ready || netif_list == nullptr)
      {
        UNLOCK_TCPIP_CORE();
        text = L4::Ipc::Array_ref<char>(0, _txtbuf);
        return L4_EOK;
      }

    for (struct netif *nif = netif_list; nif; nif = nif->next)
      {
        char flags[64] = {}; char *fp = flags; unsigned fval = 0;
        if (nif->flags & NETIF_FLAG_UP)        { fval |= 0x0001; fp += snprintf(fp, 16, "UP,"); }
        if (nif->flags & NETIF_FLAG_BROADCAST) { fval |= 0x0002; fp += snprintf(fp, 16, "BROADCAST,"); }
        if (nif->flags & NETIF_FLAG_LINK_UP)   { fval |= 0x0040; fp += snprintf(fp, 16, "RUNNING,"); }
        if (nif->flags & NETIF_FLAG_ETHARP)    { fval |= 0x1000; fp += snprintf(fp, 16, "MULTICAST,"); }
        if (fp > flags) *(fp - 1) = '\0';

        app("%c%c%u: flags=%04x<%s>  mtu %u\n",
            nif->name[0], nif->name[1], (unsigned)nif->num, fval, flags,
            (unsigned)nif->mtu);

        const ip4_addr_t *ip = netif_ip4_addr(nif);
        const ip4_addr_t *nm = netif_ip4_netmask(nif);
        const ip4_addr_t *gw = netif_ip4_gw(nif);
        if (!ip4_addr_isany(ip))
          {
            ip4_addr_t bc; bc.addr = ip->addr | ~nm->addr;
            char ips[16], nms[16], bcs[16], gws[16];
            snprintf(ips, sizeof(ips), "%s", ip4addr_ntoa(ip));
            snprintf(nms, sizeof(nms), "%s", ip4addr_ntoa(nm));
            snprintf(bcs, sizeof(bcs), "%s", ip4addr_ntoa(&bc));
            snprintf(gws, sizeof(gws), "%s", ip4addr_ntoa(gw));
            app("        inet %s  netmask %s  broadcast %s\n", ips, nms, bcs);
            app("        gateway %s\n", gws);
          }
        if (nif->hwaddr_len == 6)
          app("        ether %02x:%02x:%02x:%02x:%02x:%02x\n",
              nif->hwaddr[0], nif->hwaddr[1], nif->hwaddr[2],
              nif->hwaddr[3], nif->hwaddr[4], nif->hwaddr[5]);
      }
    UNLOCK_TCPIP_CORE();

    if (o > (int)sizeof(_txtbuf)) o = sizeof(_txtbuf);
    text = L4::Ipc::Array_ref<char>((unsigned short)o, _txtbuf);
    return L4_EOK;
  }

  long op_resolve(Net_svr::Rights, L4::Ipc::Array_ref<char const> host,
                  l4_uint32_t &ip_be)
  {
    if (!g_net_stack_ready)
      return -L4_ENODEV;

    char name[128];
    unsigned n = host.length < sizeof(name) - 1 ? host.length : sizeof(name) - 1;
    memcpy(name, host.data, n);
    name[n] = '\0';

    /* dotted-decimal short-circuit */
    ip4_addr_t a;
    if (ip4addr_aton(name, &a)) { ip_be = a.addr; return L4_EOK; }

    struct addrinfo hints{};
    struct addrinfo *res = nullptr;
    hints.ai_family = AF_INET;
    if (lwip_getaddrinfo(name, nullptr, &hints, &res) != 0 || !res)
      {
        if (res) lwip_freeaddrinfo(res);
        return -L4_ENOENT;
      }
    ip_be = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    lwip_freeaddrinfo(res);
    return L4_EOK;
  }

  long op_ping_one(Net_svr::Rights, l4_uint32_t ip_be, l4_uint32_t seq,
                   l4_int32_t &rtt_us, L4::Ipc::Array_ref<char> &line)
  {
    rtt_us = -1;
    auto ret = [&](int n) -> long
    {
      line = L4::Ipc::Array_ref<char>((unsigned short)n, _txtbuf);
      return L4_EOK;
    };

    if (!g_net_stack_ready)
      return ret(snprintf(_txtbuf, sizeof(_txtbuf), "ping: network not ready"));

    int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s < 0)
      return ret(snprintf(_txtbuf, sizeof(_txtbuf),
                          "ping: cannot open raw socket"));
    struct timeval tv = { 1, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t pkt[PING_PKT_SIZE];
    memset(pkt, 0, sizeof(pkt));
    auto *hdr = (struct icmp_echo_hdr *)pkt;
    ICMPH_TYPE_SET(hdr, ICMP_ECHO);
    ICMPH_CODE_SET(hdr, 0);
    hdr->id    = htons(PING_ID);
    hdr->seqno = htons((uint16_t)seq);
    for (size_t i = sizeof(*hdr); i < PING_PKT_SIZE; i++)
      pkt[i] = (uint8_t)(i - sizeof(*hdr));
    hdr->chksum = icmp_chksum(pkt, PING_PKT_SIZE);

    struct sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = ip_be;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (sendto(s, pkt, PING_PKT_SIZE, 0,
               (struct sockaddr *)&dst, sizeof(dst)) < 0)
      { close(s); return ret(snprintf(_txtbuf, sizeof(_txtbuf),
                                      "ping: send error")); }

    uint8_t buf[256];
    struct sockaddr_in from{};
    socklen_t fromlen = sizeof(from);
    ssize_t rn = recvfrom(s, buf, sizeof(buf), 0,
                          (struct sockaddr *)&from, &fromlen);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    close(s);

    if (rn < 0)
      return ret(snprintf(_txtbuf, sizeof(_txtbuf),
                          "Request timeout for icmp_seq %u", seq));
    if (rn < (ssize_t)sizeof(struct ip_hdr))
      return ret(snprintf(_txtbuf, sizeof(_txtbuf), "ping: short reply"));

    auto *ip = (struct ip_hdr *)buf;
    int iphlen = IPH_HL(ip) * 4;
    auto *reply = (struct icmp_echo_hdr *)(buf + iphlen);
    if (rn < iphlen + (int)sizeof(struct icmp_echo_hdr)
        || ICMPH_TYPE(reply) != ICMP_ER || ntohs(reply->id) != PING_ID)
      return ret(snprintf(_txtbuf, sizeof(_txtbuf),
                          "Request timeout for icmp_seq %u", seq));

    long us = (t1.tv_sec - t0.tv_sec) * 1000000L
            + (t1.tv_nsec - t0.tv_nsec) / 1000L;
    rtt_us = (l4_int32_t)us;
    return ret(snprintf(_txtbuf, sizeof(_txtbuf),
                        "%zd bytes from %s: icmp_seq=%u ttl=%d time=%ld.%ld ms",
                        rn - iphlen, inet_ntoa(from.sin_addr),
                        ntohs(reply->seqno), (int)IPH_TTL(ip),
                        us / 1000, (us % 1000) / 100));
  }

  long op_dhcp(Net_svr::Rights, l4_uint32_t action,
               L4::Ipc::Array_ref<char> &text)
  {
    int o = 0;
    auto app = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
      if (o >= (int)sizeof(_txtbuf)) return;
      va_list ap; va_start(ap, fmt);
      int w = vsnprintf(_txtbuf + o, sizeof(_txtbuf) - o, fmt, ap);
      va_end(ap);
      if (w > 0) o += w;
    };

    if (!g_net_stack_ready)
      {
        app("dhcp: network not ready\n");
        text = L4::Ipc::Array_ref<char>((unsigned short)o, _txtbuf);
        return L4_EOK;
      }

    if (action == 1)            /* release */
      {
        netifapi_dhcp_release_and_stop(&n_netif);
        app("dhcp: lease released, DHCP stopped\n");
      }
    else                        /* 0 = renew, 2 = status */
      {
        if (action == 0)
          {
            if (!do_dhcp(8000))
              {
                app("dhcp: no lease (no offer)\n");
                text = L4::Ipc::Array_ref<char>((unsigned short)o, _txtbuf);
                return L4_EOK;
              }
          }
        char ip[16], nm[16], gw[16];
        LOCK_TCPIP_CORE();
        snprintf(ip, sizeof(ip), "%s", ip4addr_ntoa(netif_ip4_addr(&n_netif)));
        snprintf(nm, sizeof(nm), "%s", ip4addr_ntoa(netif_ip4_netmask(&n_netif)));
        snprintf(gw, sizeof(gw), "%s", ip4addr_ntoa(netif_ip4_gw(&n_netif)));
        UNLOCK_TCPIP_CORE();
        app("dhcp: IP %s  netmask %s  gw %s\n", ip, nm, gw);
        app("dhcp: DNS %s\n", ipaddr_ntoa(dns_getserver(0)));
      }

    text = L4::Ipc::Array_ref<char>((unsigned short)o, _txtbuf);
    return L4_EOK;
  }

  long op_udp_echo(Net_svr::Rights, l4_uint32_t port,
                   L4::Ipc::Array_ref<char> &text)
  {
    int n;
    if (!g_net_stack_ready)
      n = snprintf(_txtbuf, sizeof(_txtbuf), "udp: network not ready");
    else if (port == 0 || port > 65535)
      n = snprintf(_txtbuf, sizeof(_txtbuf), "udp: bad port");
    else if (g_udp_echo_running)
      n = snprintf(_txtbuf, sizeof(_txtbuf),
                   "udp: echo server already running");
    else
      {
        g_udp_echo_running = true;
        if (!spawn_worker(udp_echo_thread, (void *)(long)port))
          { g_udp_echo_running = false;
            n = snprintf(_txtbuf, sizeof(_txtbuf), "udp: cannot start server"); }
        else
          n = snprintf(_txtbuf, sizeof(_txtbuf),
                       "udp: echo server started on port %u", port);
      }
    text = L4::Ipc::Array_ref<char>((unsigned short)n, _txtbuf);
    return L4_EOK;
  }

  long op_tcp_echo(Net_svr::Rights, l4_uint32_t port,
                   L4::Ipc::Array_ref<char> &text)
  {
    int n;
    if (!g_net_stack_ready)
      n = snprintf(_txtbuf, sizeof(_txtbuf), "net: network not ready");
    else if (port == 0 || port > 65535)
      n = snprintf(_txtbuf, sizeof(_txtbuf), "net: bad port");
    else if (g_tcp_echo_running)
      n = snprintf(_txtbuf, sizeof(_txtbuf),
                   "net: echo server already running");
    else
      {
        g_tcp_echo_running = true;
        if (!spawn_worker(tcp_echo_thread, (void *)(long)port))
          { g_tcp_echo_running = false;
            n = snprintf(_txtbuf, sizeof(_txtbuf), "net: cannot start server"); }
        else
          n = snprintf(_txtbuf, sizeof(_txtbuf),
                       "net: TCP echo server started on port %u", port);
      }
    text = L4::Ipc::Array_ref<char>((unsigned short)n, _txtbuf);
    return L4_EOK;
  }

  long op_tcp_listen(Net_svr::Rights, l4_uint32_t port, l4_uint32_t &lhandle)
  {
    if (!g_net_stack_ready)
      return -L4_ENODEV;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      return -L4_ENOMEM;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0
        || listen(fd, 1) < 0)
      { close(fd); return -L4_EIO; }
    fcntl(fd, F_SETFL, O_NONBLOCK);      /* non-blocking accept (poll) */
    g_open_handles.insert(fd);
    lhandle = (l4_uint32_t)fd;
    printf("[netd] tcp_listen on port %u -> handle %u\n", port, lhandle);
    return L4_EOK;
  }

  long op_tcp_accept(Net_svr::Rights, l4_uint32_t lhandle,
                     l4_uint32_t &chandle)
  {
    int lfd = (int)lhandle;
    if (g_open_handles.find(lfd) == g_open_handles.end())
      return -L4_EINVAL;
    struct sockaddr_in cli{};
    socklen_t cl = sizeof(cli);
    int cfd = accept(lfd, (struct sockaddr *)&cli, &cl);
    if (cfd < 0)
      { chandle = 0; return L4_EOK; }    /* nothing pending yet */
    // Incoming terminal sessions poll on the shared RPC thread.
    struct timeval rtv = { 0, 20000 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    g_open_handles.insert(cfd);
    chandle = (l4_uint32_t)cfd;
    printf("[netd] tcp_accept -> conn handle %u from %s\n",
           chandle, inet_ntoa(cli.sin_addr));
    return L4_EOK;
  }

private:
  /* Recv staging buffer.  Sized for the inline IPC message-register budget
   * (UTCB), which caps a single reply at well under 2 KiB. */
  char _rxbuf[1600];
  /* Text buffer for the formatted-output ops (ifconfig / ping / dhcp).  Single
   * client, so these never overlap. */
  char _txtbuf[2000];
};

} // namespace

static L4Re::Util::Registry_server<L4Re::Util::Br_manager_hooks> server;

int main()
{
  printf("[netd] starting\n");

  /* Bring up the NIC + lwIP before publishing the service, so the first
   * client call already finds a usable stack.  (lwip's l4libinit constructor
   * has already started the tcpip thread / lwip_init.) */
  if (!net_stack_init())
    printf("[netd] WARNING: network stack init failed — RPCs will return "
           "-ENODEV\n");

  static Net_impl impl;

  /* Bind the ned-provided service gate ("svr") so native_shell's pre-wired
   * netd channel reaches us. */
  if (!server.registry()->register_obj(&impl, "svr").is_valid()) {
    printf("[netd] ERROR: cannot bind 'svr' gate — exiting\n");
    return 1;
  }
  printf("[netd] service ready (Net_svr on 'svr')\n");

  server.loop();
  return 0;
}
