/*
 * TuringOS virtio-net device and lwIP netif adapter.
 * Copyright (c) 2026 Jason Lee <jasonlee@turingos.org>
 * License: MIT
 */
#include "virtio_net.h"
#include "tx_ring.h"
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <lwip/tcpip.h>
#include <lwip/netifapi.h>
#include <lwip/etharp.h>
#include <netif/ethernet.h>
#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/re/dma_space>
#include <l4/re/mem_alloc>
#include <l4/re/rm>
#include <l4/re/util/unique_cap>
#include <l4/util/util.h>
#include <l4/vbus/vbus>

/* ------------------------------------------------------------------ */
/* Virtio-MMIO register offsets                                        */
/* ------------------------------------------------------------------ */
#define VTMMIO_MAGIC          0x000
#define VTMMIO_VERSION        0x004
#define VTMMIO_DEVICE_ID      0x008
#define VTMMIO_VENDOR_ID      0x00c
#define VTMMIO_DEV_FEAT       0x010
#define VTMMIO_DEV_FEAT_SEL   0x014
#define VTMMIO_DRV_FEAT       0x020
#define VTMMIO_DRV_FEAT_SEL   0x024
#define VTMMIO_QUEUE_SEL      0x030
#define VTMMIO_QUEUE_NUM_MAX  0x034
#define VTMMIO_QUEUE_NUM      0x038
#define VTMMIO_QUEUE_READY    0x044
#define VTMMIO_QUEUE_NOTIFY   0x050
#define VTMMIO_IRQ_STATUS     0x060
#define VTMMIO_IRQ_ACK        0x064
#define VTMMIO_STATUS         0x070
#define VTMMIO_QUEUE_DESC_LO  0x080
#define VTMMIO_QUEUE_DESC_HI  0x084
#define VTMMIO_QUEUE_DRV_LO   0x090
#define VTMMIO_QUEUE_DRV_HI   0x094
#define VTMMIO_QUEUE_DEV_LO   0x0a0
#define VTMMIO_QUEUE_DEV_HI   0x0a4
#define VTMMIO_CONFIG         0x100

/* Legacy (v1) extra */
#define VTMMIO_GUEST_PAGE_SIZE 0x028
#define VTMMIO_QUEUE_ALIGN     0x03c
#define VTMMIO_QUEUE_PFN       0x040

#define QUEUE_ALIGN_V1  64U
#define Q_USED_OFF      320U

/* On-wire virtio-net header size in legacy mode (v1) without
 * VIRTIO_NET_F_MRG_RXBUF: 10 bytes, no num_buffers field. */
static unsigned header_size = 10;

/* Device status bits */
#define VTSTS_ACKNOWLEDGE     0x01
#define VTSTS_DRIVER          0x02
#define VTSTS_DRIVER_OK       0x04
#define VTSTS_FEATURES_OK     0x08
#define VTSTS_FAILED          0x80

/* Device IDs / features */
#define VTDEV_NET             1
#define VTNET_F_MAC           (1u << 5)
#define VT_F_VERSION_1        (1u << 0)

/* Descriptor flags */
#define VTDESC_F_NEXT         0x0001
#define VTDESC_F_WRITE        0x0002

#define VQ_SIZE               16

/* ------------------------------------------------------------------ */
/* Data structures                                                      */
/* ------------------------------------------------------------------ */
struct __attribute__((packed)) vnet_hdr {
  l4_uint8_t  flags;
  l4_uint8_t  gso_type;
  l4_uint16_t hdr_len;
  l4_uint16_t gso_size;
  l4_uint16_t csum_start;
  l4_uint16_t csum_offset;
  l4_uint16_t num_buffers;
};

struct __attribute__((packed)) vq_desc {
  l4_uint64_t addr;
  l4_uint32_t len;
  l4_uint16_t flags;
  l4_uint16_t next;
};

struct __attribute__((packed)) vq_avail {
  l4_uint16_t flags;
  l4_uint16_t idx;
  l4_uint16_t ring[VQ_SIZE];
  l4_uint16_t used_event;
};

struct __attribute__((packed)) vq_used_elem {
  l4_uint32_t id;
  l4_uint32_t len;
};

struct __attribute__((packed)) vq_used {
  l4_uint16_t   flags;
  l4_uint16_t   idx;
  vq_used_elem  ring[VQ_SIZE];
  l4_uint16_t   avail_event;
};

struct __attribute__((packed, aligned(4096))) virtnet_q {
  vq_desc  desc[VQ_SIZE];
  vq_avail avail;
  l4_uint8_t _pad[Q_USED_OFF
    - sizeof(vq_desc) * VQ_SIZE
    - sizeof(vq_avail)];
  volatile vq_used used;
  l4_uint8_t _tail[L4_PAGESIZE - Q_USED_OFF - sizeof(vq_used)];
};

struct __attribute__((packed, aligned(4096))) virtnet_dma {
  virtnet_q  rx_q;
  virtnet_q  tx_q;
  l4_uint8_t rx_buf[VQ_SIZE][2048];
  l4_uint8_t tx_buf[VQ_SIZE][2048];
};

/* ------------------------------------------------------------------ */
/* Driver state (file-scoped)                                           */
/* ------------------------------------------------------------------ */
static volatile l4_uint8_t *n_mmio_base = nullptr;
static struct virtnet_dma   *n_dma      = nullptr;
static l4_uint64_t           n_dma_phys = 0;

static l4_uint16_t n_rx_last_used = 0;
static Tx_ring<VQ_SIZE> tx;

/* ------------------------------------------------------------------ */
/* MMIO helpers                                                         */
/* ------------------------------------------------------------------ */
static inline l4_uint32_t nreg_r(unsigned off)
{ return *reinterpret_cast<volatile l4_uint32_t const *>(n_mmio_base + off); }

static inline void nreg_w(unsigned off, l4_uint32_t v)
{ *reinterpret_cast<volatile l4_uint32_t *>(n_mmio_base + off) = v; }

/* ------------------------------------------------------------------ */
/* lwIP netif TX callback                                               */
/* ------------------------------------------------------------------ */
static err_t net_output(struct netif * /*netif*/, struct pbuf *p)
{
  auto status = tx.enqueue(n_dma->tx_q, n_dma->tx_buf,
                           n_dma_phys + __builtin_offsetof(virtnet_dma, tx_buf),
                           header_size + p->tot_len, [p](l4_uint8_t *buffer) {
    memset(buffer, 0, header_size);
    return pbuf_copy_partial(p, buffer + header_size, p->tot_len, 0) == p->tot_len;
  });
  if (status == decltype(tx)::Full) return ERR_MEM;
  if (status != decltype(tx)::Ok) return ERR_IF;
  nreg_w(VTMMIO_QUEUE_NOTIFY, 1);
  return ERR_OK;
}

/* ------------------------------------------------------------------ */
/* RX polling thread                                                    */
/* ------------------------------------------------------------------ */
static void *net_rx_thread(void *arg)
{
  struct netif *nif = reinterpret_cast<struct netif *>(arg);

  for (;;) {
    l4_uint16_t end = n_dma->rx_q.used.idx;
    if (end == n_rx_last_used) {
      l4_sleep(10);
      continue;
    }
    dma_barrier();
    if (l4_uint16_t(end - n_rx_last_used) > VQ_SIZE) return nullptr;
    nreg_w(VTMMIO_IRQ_ACK, nreg_r(VTMMIO_IRQ_STATUS));
    unsigned seen = 0;
    while (n_rx_last_used != end) {
      auto const &ue = n_dma->rx_q.used.ring[n_rx_last_used % VQ_SIZE];
      unsigned id = ue.id, len = ue.len;
      if (id >= VQ_SIZE || (seen & (1u << id)) || len > sizeof n_dma->rx_buf[0])
        return nullptr;
      seen |= 1u << id;

      if (len > header_size) {
        l4_uint8_t *frame = n_dma->rx_buf[id] + header_size;
        l4_uint16_t flen  = (l4_uint16_t)(len - header_size);

        struct pbuf *pb = pbuf_alloc(PBUF_RAW, flen, PBUF_POOL);
        if (pb) {
          pbuf_take(pb, frame, flen);
          LOCK_TCPIP_CORE();
          ethernet_input(pb, nif);
          UNLOCK_TCPIP_CORE();
        }
      }

      /* Re-arm descriptor */
      n_dma->rx_q.desc[id].addr  = n_dma_phys
        + __builtin_offsetof(struct virtnet_dma, rx_buf)
        + (l4_uint64_t)id * 2048;
      n_dma->rx_q.desc[id].len   = 2048;
      n_dma->rx_q.desc[id].flags = VTDESC_F_WRITE;
      n_dma->rx_q.desc[id].next  = 0;

      n_dma->rx_q.avail.ring[n_dma->rx_q.avail.idx & (VQ_SIZE - 1)] = id;
      dma_barrier();
      n_dma->rx_q.avail.idx = (l4_uint16_t)(n_dma->rx_q.avail.idx + 1);
      dma_barrier();
      nreg_w(VTMMIO_QUEUE_NOTIFY, 0);

      ++n_rx_last_used;
    }
  }
  return nullptr;
}

/* ------------------------------------------------------------------ */
/* lwIP netif init callback                                             */
/* ------------------------------------------------------------------ */
static err_t net_netif_init(struct netif *nif)
{
  nif->name[0]    = 'v';
  nif->name[1]    = 'n';
  nif->output     = etharp_output;
  nif->linkoutput = net_output;
  nif->mtu        = 1500;
  nif->flags      = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP
                  | NETIF_FLAG_LINK_UP   | NETIF_FLAG_UP;

  for (int i = 0; i < 6; ++i)
    nif->hwaddr[i] = *reinterpret_cast<volatile l4_uint8_t const *>(
                       n_mmio_base + VTMMIO_CONFIG + i);
  nif->hwaddr_len = 6;

  printf("vn0: MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
         nif->hwaddr[0], nif->hwaddr[1], nif->hwaddr[2],
         nif->hwaddr[3], nif->hwaddr[4], nif->hwaddr[5]);

  netif_set_default(nif);

  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int r = pthread_create(&t, &attr, net_rx_thread, nif);
  pthread_attr_destroy(&attr);
  if (r != 0) {
    printf("[netd] failed to create RX thread\n");
    return ERR_IF;
  }
  return ERR_OK;
}

/* ------------------------------------------------------------------ */
/* Virtio init helpers                                                  */
/* ------------------------------------------------------------------ */
static void net_prefill_rx(l4_uint32_t qsz)
{
  l4_uint64_t buf_base = n_dma_phys
    + __builtin_offsetof(struct virtnet_dma, rx_buf);
  for (l4_uint32_t i = 0; i < qsz; ++i) {
    n_dma->rx_q.desc[i].addr  = buf_base + (l4_uint64_t)i * 2048;
    n_dma->rx_q.desc[i].len   = 2048;
    n_dma->rx_q.desc[i].flags = VTDESC_F_WRITE;
    n_dma->rx_q.desc[i].next  = 0;
    n_dma->rx_q.avail.ring[i] = (l4_uint16_t)i;
  }
  n_dma->rx_q.avail.flags = 0;
  dma_barrier();
  n_dma->rx_q.avail.idx   = (l4_uint16_t)qsz;
  dma_barrier();
  nreg_w(VTMMIO_QUEUE_NOTIFY, 0);
}

static bool net_virtio_init_v1()
{
  if (l4_boot_verbose())
    printf("[netd] legacy protocol (v1)\n");
  nreg_w(VTMMIO_GUEST_PAGE_SIZE, L4_PAGESIZE);
  nreg_w(VTMMIO_STATUS, VTSTS_ACKNOWLEDGE | VTSTS_DRIVER);
  dma_barrier();

  l4_uint32_t feat = nreg_r(VTMMIO_DEV_FEAT) & VTNET_F_MAC;
  nreg_w(VTMMIO_DRV_FEAT, feat);

  nreg_w(VTMMIO_QUEUE_SEL, 0);
  l4_uint32_t qmax = nreg_r(VTMMIO_QUEUE_NUM_MAX);
  if (qmax < VQ_SIZE) return false;
  constexpr unsigned qsz = VQ_SIZE;
  nreg_w(VTMMIO_QUEUE_NUM, qsz);
  nreg_w(VTMMIO_QUEUE_ALIGN, QUEUE_ALIGN_V1);
  l4_uint32_t rx_pfn = (l4_uint32_t)(
    (n_dma_phys + __builtin_offsetof(struct virtnet_dma, rx_q)) >> L4_PAGESHIFT);
  nreg_w(VTMMIO_QUEUE_PFN, rx_pfn);

  nreg_w(VTMMIO_QUEUE_SEL, 1);
  qmax = nreg_r(VTMMIO_QUEUE_NUM_MAX);
  if (qmax < VQ_SIZE) return false;
  nreg_w(VTMMIO_QUEUE_NUM, qsz);
  nreg_w(VTMMIO_QUEUE_ALIGN, QUEUE_ALIGN_V1);
  l4_uint32_t tx_pfn = (l4_uint32_t)(
    (n_dma_phys + __builtin_offsetof(struct virtnet_dma, tx_q)) >> L4_PAGESHIFT);
  nreg_w(VTMMIO_QUEUE_PFN, tx_pfn);

  n_dma->tx_q.avail.flags = 0;
  n_dma->tx_q.avail.idx   = 0;

  /* DRIVER_OK must come before prefill so QEMU processes QUEUE_NOTIFY(0)
     while the device is active. */
  nreg_w(VTMMIO_STATUS, VTSTS_ACKNOWLEDGE | VTSTS_DRIVER | VTSTS_DRIVER_OK);
  dma_barrier();

  net_prefill_rx(qsz);   /* fills avail ring and sends QUEUE_NOTIFY(0) */

  if (l4_boot_verbose())
    printf("[netd] device ready (v1 legacy)\n");
  return true;
}

static bool net_virtio_init_v2()
{
  if (l4_boot_verbose())
    printf("[netd] modern protocol (v2)\n");
  nreg_w(VTMMIO_STATUS, VTSTS_ACKNOWLEDGE | VTSTS_DRIVER);

  nreg_w(VTMMIO_DEV_FEAT_SEL, 0);
  l4_uint32_t feat0 = nreg_r(VTMMIO_DEV_FEAT) & VTNET_F_MAC;
  nreg_w(VTMMIO_DEV_FEAT_SEL, 1);
  l4_uint32_t feat1 = nreg_r(VTMMIO_DEV_FEAT) & VT_F_VERSION_1;
  if (!(feat1 & VT_F_VERSION_1)) {
    printf("[netd] device does not support VERSION_1\n");
    return false;
  }
  nreg_w(VTMMIO_DRV_FEAT_SEL, 0); nreg_w(VTMMIO_DRV_FEAT, feat0);
  nreg_w(VTMMIO_DRV_FEAT_SEL, 1); nreg_w(VTMMIO_DRV_FEAT, feat1);

  nreg_w(VTMMIO_STATUS, VTSTS_ACKNOWLEDGE | VTSTS_DRIVER | VTSTS_FEATURES_OK);
  dma_barrier();
  if (!(nreg_r(VTMMIO_STATUS) & VTSTS_FEATURES_OK)) {
    printf("[netd] FEATURES_OK rejected\n");
    return false;
  }

  nreg_w(VTMMIO_QUEUE_SEL, 0);
  l4_uint32_t qmax = nreg_r(VTMMIO_QUEUE_NUM_MAX);
  if (qmax < VQ_SIZE) return false;
  constexpr unsigned qsz = VQ_SIZE;
  nreg_w(VTMMIO_QUEUE_NUM, qsz);
  l4_uint64_t rx_desc  = n_dma_phys + __builtin_offsetof(virtnet_dma, rx_q)
                         + __builtin_offsetof(virtnet_q, desc);
  l4_uint64_t rx_avail = n_dma_phys + __builtin_offsetof(virtnet_dma, rx_q)
                         + __builtin_offsetof(virtnet_q, avail);
  l4_uint64_t rx_used  = n_dma_phys + __builtin_offsetof(virtnet_dma, rx_q)
                         + Q_USED_OFF;
  nreg_w(VTMMIO_QUEUE_DESC_LO, (l4_uint32_t)(rx_desc  & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DESC_HI, (l4_uint32_t)(rx_desc  >> 32));
  nreg_w(VTMMIO_QUEUE_DRV_LO,  (l4_uint32_t)(rx_avail & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DRV_HI,  (l4_uint32_t)(rx_avail >> 32));
  nreg_w(VTMMIO_QUEUE_DEV_LO,  (l4_uint32_t)(rx_used  & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DEV_HI,  (l4_uint32_t)(rx_used  >> 32));
  nreg_w(VTMMIO_QUEUE_READY, 1);

  nreg_w(VTMMIO_QUEUE_SEL, 1);
  qmax = nreg_r(VTMMIO_QUEUE_NUM_MAX);
  if (qmax < VQ_SIZE) return false;
  nreg_w(VTMMIO_QUEUE_NUM, qsz);
  l4_uint64_t tx_desc  = n_dma_phys + __builtin_offsetof(virtnet_dma, tx_q)
                         + __builtin_offsetof(virtnet_q, desc);
  l4_uint64_t tx_avail = n_dma_phys + __builtin_offsetof(virtnet_dma, tx_q)
                         + __builtin_offsetof(virtnet_q, avail);
  l4_uint64_t tx_used  = n_dma_phys + __builtin_offsetof(virtnet_dma, tx_q)
                         + Q_USED_OFF;
  nreg_w(VTMMIO_QUEUE_DESC_LO, (l4_uint32_t)(tx_desc  & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DESC_HI, (l4_uint32_t)(tx_desc  >> 32));
  nreg_w(VTMMIO_QUEUE_DRV_LO,  (l4_uint32_t)(tx_avail & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DRV_HI,  (l4_uint32_t)(tx_avail >> 32));
  nreg_w(VTMMIO_QUEUE_DEV_LO,  (l4_uint32_t)(tx_used  & 0xffffffff));
  nreg_w(VTMMIO_QUEUE_DEV_HI,  (l4_uint32_t)(tx_used  >> 32));
  nreg_w(VTMMIO_QUEUE_READY, 1);

  n_dma->tx_q.avail.flags = 0;
  n_dma->tx_q.avail.idx   = 0;

  nreg_w(VTMMIO_STATUS,
         VTSTS_ACKNOWLEDGE | VTSTS_DRIVER | VTSTS_FEATURES_OK | VTSTS_DRIVER_OK);
  dma_barrier();
  net_prefill_rx(qsz);
  if (l4_boot_verbose())
    printf("[netd] device ready (v2 modern)\n");
  return true;
}

static bool net_virtio_init(l4_addr_t mmio_virt, l4_uint64_t phys_base,
                            struct virtnet_dma *vdma)
{
  n_mmio_base = reinterpret_cast<volatile l4_uint8_t *>(mmio_virt);
  n_dma       = vdma;
  n_dma_phys  = phys_base;

  l4_uint32_t magic   = nreg_r(VTMMIO_MAGIC);
  l4_uint32_t version = nreg_r(VTMMIO_VERSION);
  l4_uint32_t devid   = nreg_r(VTMMIO_DEVICE_ID);

  if (magic != 0x74726976u) {
    printf("[netd] bad magic 0x%08x\n", magic);
    return false;
  }
  if (devid != VTDEV_NET) {
    printf("[netd] device_id=%u, expected %u\n", devid, VTDEV_NET);
    return false;
  }
  if (version != 1 && version != 2) {
    printf("[netd] unsupported version %u\n", version);
    return false;
  }

  if (l4_boot_verbose())
    printf("[netd] found virtio-net device (v%u)\n", version);
  nreg_w(VTMMIO_STATUS, 0);
  dma_barrier();

  // Never reuse outstanding descriptors across an unacknowledged reset.
  unsigned tries = 100;
  while (nreg_r(VTMMIO_STATUS) != 0) {
    if (!--tries) return false;
    l4_sleep(1);
  }
  header_size = version == 1 ? 10 : sizeof(vnet_hdr);
  tx = {};
  return (version == 1) ? net_virtio_init_v1() : net_virtio_init_v2();
}

/* ------------------------------------------------------------------ */
/* MMIO mapping via vbus (NOT sigma0)                                   */
/* ------------------------------------------------------------------ */
/* Discover the virtio-net device on the io-managed vbus and map its MMIO
 * registers (uncached).  This is the one substantive departure from
 * cmd_net.cc: netd never touches sigma0 / raw physical memory — it only sees
 * the single NIC the io manager hands it on vbus_net. */
static bool net_map_mmio(l4_addr_t *virt_out)
{
  auto vbus = L4Re::Env::env()->get_cap<L4vbus::Vbus>("vbus");
  if (!vbus.is_valid()) {
    printf("[netd] 'vbus' cap not found\n");
    return false;
  }

  L4vbus::Device dev;
  l4vbus_device_t di;
  while (vbus->root().next_device(&dev, L4VBUS_MAX_DEPTH, &di) == L4_EOK) {
    if (dev.is_compatible("virtio,mmio") != 1)
      continue;

    l4_addr_t mmio_start = 0;
    l4_size_t mmio_size  = 0;
    bool found_mmio = false;
    for (unsigned i = 0; i < di.num_resources; ++i) {
      l4vbus_resource_t res;
      if (dev.get_resource(i, &res) != L4_EOK)
        continue;
      if (res.type == L4VBUS_RESOURCE_MEM && !found_mmio) {
        mmio_start = res.start;
        mmio_size  = res.end - res.start + 1;
        found_mmio = true;
      }
    }
    if (!found_mmio || mmio_size < VTMMIO_CONFIG + 6)
      continue;

    /* attach() snaps to the page boundary; keep the sub-page offset so the
     * register pointer lands on the actual device registers. */
    l4_addr_t page_offset = mmio_start & (L4_PAGESIZE - 1);
    auto iods =
      L4::Ipc::make_cap_rw(L4::cap_reinterpret_cast<L4Re::Dataspace>(vbus));
    l4_addr_t mmio_virt = 0;
    int r = L4Re::Env::env()->rm()->attach(
      &mmio_virt, mmio_size + page_offset,
      L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW
      | L4Re::Rm::F::Cache_uncached,
      iods, mmio_start - page_offset, L4_PAGESHIFT);
    if (r < 0) {
      printf("[netd] failed to map MMIO 0x%lx (err %d)\n", mmio_start, r);
      continue;
    }
    l4_addr_t dev_base = mmio_virt + page_offset;

    volatile l4_uint32_t *regs =
      reinterpret_cast<volatile l4_uint32_t *>(dev_base);
    if (regs[VTMMIO_MAGIC / 4] != 0x74726976u
        || regs[VTMMIO_DEVICE_ID / 4] != VTDEV_NET) {
      L4Re::Env::env()->rm()->detach(mmio_virt, nullptr);
      continue;
    }

    if (l4_boot_verbose())
      printf("[netd] virtio-net at vbus MMIO 0x%lx\n", mmio_start);
    *virt_out = dev_base;
    return true;
  }

  if (l4_boot_verbose())
    printf("[netd] no virtio-net device on vbus\n");
  return false;
}

/* ------------------------------------------------------------------ */
/* DMA allocation                                                       */
/* ------------------------------------------------------------------ */
static bool net_alloc_dma(struct virtnet_dma **dma_out, l4_uint64_t *phys_out)
{
  constexpr l4_size_t DMA_SIZE   = sizeof(struct virtnet_dma);
  constexpr l4_size_t ALLOC_SIZE =
    (DMA_SIZE + L4_PAGESIZE - 1) & ~(l4_size_t)(L4_PAGESIZE - 1);

  auto dma_space = L4Re::chkcap(
    L4Re::Util::make_unique_cap<L4Re::Dma_space>(), "alloc DMA space cap");
  L4Re::chksys(
    L4Re::Env::env()->user_factory()->create(dma_space.get()),
    "create DMA space");
  L4Re::chksys(
    dma_space->associate(L4::Ipc::Cap<L4::Task>(), L4Re::Dma_space::Phys_space),
    "associate DMA space (phys bypass)");

  auto ds = L4Re::chkcap(
    L4Re::Util::make_unique_cap<L4Re::Dataspace>(), "alloc DMA DS cap");
  L4Re::chksys(
    L4Re::Env::env()->mem_alloc()->alloc(
      ALLOC_SIZE, ds.get(),
      L4Re::Mem_alloc::Continuous | L4Re::Mem_alloc::Pinned),
    "alloc DMA memory");

  l4_addr_t vaddr = 0;
  L4Re::chksys(
    L4Re::Env::env()->rm()->attach(
      &vaddr, ALLOC_SIZE,
      L4Re::Rm::F::Search_addr | L4Re::Rm::F::Eager_map | L4Re::Rm::F::RW,
      L4::Ipc::make_cap_rw(ds.get())),
    "attach DMA memory");
  memset(reinterpret_cast<void *>(vaddr), 0, ALLOC_SIZE);

  l4_size_t mapped_size = ALLOC_SIZE;
  L4Re::Dma_space::Dma_addr dma_addr = 0;
  L4Re::chksys(
    dma_space->map(
      L4::Ipc::make_cap(ds.get(), L4_CAP_FPAGE_RW),
      0, &mapped_size,
      L4Re::Dma_space::Attributes::None,
      L4Re::Dma_space::Direction::Bidirectional,
      &dma_addr),
    "map DMA memory → phys addr");

  if (mapped_size < ALLOC_SIZE || (dma_addr & (L4_PAGESIZE - 1))) {
    L4Re::Env::env()->rm()->detach(vaddr, nullptr);
    return false;
  }

  if (l4_boot_verbose())
    printf("[netd] DMA @ virt=%p phys=0x%llx\n",
           (void *)vaddr, (unsigned long long)dma_addr);

  // Both capabilities must outlive every DMA request, including a stalled NIC.
  (void)ds.release();
  (void)dma_space.release();

  *dma_out  = reinterpret_cast<struct virtnet_dma *>(vaddr);
  *phys_out = (l4_uint64_t)dma_addr;
  return true;
}

bool virtio_net_start(netif &interface)
{
  l4_addr_t mmio_virt = 0;
  if (!net_map_mmio(&mmio_virt)) {
    printf("[netd] no virtio-net device, network unavailable\n");
    return false;
  }

  struct virtnet_dma *vdma = nullptr;
  l4_uint64_t         phys = 0;
  if (!net_alloc_dma(&vdma, &phys)) {
    printf("[netd] DMA allocation failed\n");
    return false;
  }

  n_rx_last_used = 0;
  if (!net_virtio_init(mmio_virt, phys, vdma)) {
    printf("[netd] virtio init failed\n");
    return false;
  }

  ip4_addr_t zero;
  ip4_addr_set_zero(&zero);
  if (netifapi_netif_add(&interface, &zero, &zero, &zero,
                         nullptr, net_netif_init, ethernet_input) != ERR_OK) {
    printf("[netd] netif_add failed\n");
    return false;
  }
  LOCK_TCPIP_CORE();
  netif_set_up(&interface);
  netif_set_default(&interface);
  UNLOCK_TCPIP_CORE();

  return true;
}
