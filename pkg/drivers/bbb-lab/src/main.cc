#include "devices.h"
#include <l4/turingos/bbb_time.h>
#include <l4/re/dma_space>
#include <l4/re/env>
#include <l4/re/mem_alloc>
#include <l4/re/rm>
#include <l4/re/util/unique_cap>
#include <l4/sys/rcv_endpoint.h>
#include <l4/vbus/vbus>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace Lab;
using F = L4Re::Rm::F;

[[noreturn]] void fail(char const *message)
{
  printf("BBB_LAB FAIL %s\n", message);
  fflush(stdout);
  // Do not destroy potentially live DMA mappings. If armed, WDT1 recovers
  // the board. Earlier setup errors require bench intervention.
  for (;;) l4_ipc_receive(L4_INVALID_CAP, l4_utcb(), L4_IPC_NEVER);
}

Mmio map(unsigned base, unsigned size)
{
  auto env = L4Re::Env::env();
  auto bus = env->get_cap<L4vbus::Vbus>("vbus");
  if (!bus.is_valid()) fail("missing lab bus");
  L4vbus::Device dev;
  l4vbus_device_t info;
  while (!bus->root().next_device(&dev, L4VBUS_MAX_DEPTH, &info)) {
    if (dev.is_compatible("turingos,bbb-lab") != 1) continue;
    for (unsigned i = 0; i < info.num_resources; ++i) {
      l4vbus_resource_t r;
      if (dev.get_resource(i, &r)) fail("resource");
      if (r.type != L4VBUS_RESOURCE_MEM || r.start != base || r.end != base + size - 1)
        continue;
      l4_addr_t address = 0;
      auto ds = L4::cap_reinterpret_cast<L4Re::Dataspace>(bus);
      if (env->rm()->attach(&address, size,
            F::Search_addr | F::RW | F::Eager_map | F::Cache_uncached,
            L4::Ipc::make_cap_rw(ds), base, L4_PAGESHIFT))
        fail("lab mapping");
      return {reinterpret_cast<volatile unsigned *>(address)};
    }
  }
  fail("missing dedicated range");
}
}

int main()
{
  auto env = L4Re::Env::env();
  auto gate = env->get_cap<void>("health");
  if (!gate.is_valid() || l4_error(l4_rcv_ep_bind_thread(
        gate.cap(), env->main_thread().cap(), 4))) fail("health endpoint");
  if (Bbb::read(Bbb::Lab_ready) != 0x42424231) fail("clock or PRU reset");
  auto sram = map(0x40308000, 4096);
  Watchdog<Mmio> watchdog{map(0x44e35000, 4096)};
  Pru<Mmio> pru{map(0x4a322000, 4096), map(0x4a334000, 8192), map(0x4a300000, 4096)};
  Edma<Mmio> dma{map(0x49000000, 0x5000)};
  using Space = L4Re::Dma_space;
  auto space = L4Re::Util::make_unique_cap<Space>();
  auto ds = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
  constexpr unsigned bytes = 2 * dma.Bytes;
  Space::Dma_addr phys = 0;
  l4_addr_t addr = 0;
  l4_size_t size = bytes;
  if (!space.is_valid() || !ds.is_valid()
      || l4_error(env->user_factory()->create(space.get()))
      || space->associate(L4::Ipc::Cap<L4::Task>(), Space::Phys_space)
      || env->mem_alloc()->alloc(bytes, ds.get(),
           L4Re::Mem_alloc::Continuous | L4Re::Mem_alloc::Pinned)
      || env->rm()->attach(&addr, bytes, F::Search_addr | F::RW | F::Eager_map
                           | F::Cache_uncached, L4::Ipc::make_cap_rw(ds.get()))
      || space->map(L4::Ipc::make_cap_rw(ds.get()), 0, &size, Space::Attributes::None,
                    Space::Direction::Bidirectional, &phys)
      || !dma.setup(phys, size)) fail("EDMA region");
  auto src = reinterpret_cast<volatile unsigned *>(addr);
  auto dst = src + dma.Bytes / 4;
  for (unsigned i = 0; i < dma.Bytes / 4; ++i) {
    src[i] = i ^ 0xa5a5a5a5;
    dst[i] = 0;
  }
  if (!pru.start() || !pru.exchange(1, 0x5a5a)) fail("PRU firmware");
  Progress progress{};
  unsigned copies = 0, last = 0, reports = 0;
  auto u = l4_utcb();
  for (;;) {
    l4_umword_t label;
    auto tag = l4_ipc_wait(u, &label, copies ? L4_IPC_BOTH_TIMEOUT_0 : L4_IPC_NEVER);
    if (!l4_msgtag_has_error(tag)) {
      unsigned seq = l4_utcb_mr_u(u)->mr[0];
      if (label != 4 || tag.label() != 7 || tag.words() != 1 || tag.items()
          || !progress.accept(seq) || (seq && last == copies)) fail("stale progress");
      for (unsigned i = 0; seq && i < dma.Bytes / 4; ++i)
        if (src[i] != dst[i]) fail("DDR mismatch");
      unsigned off = reports++ * 8; // fixed 34-record trace in reserved OCMC
      sram.write(off, seq);
      sram.write(off+4, copies);
      sram.barrier();
      if (sram.read(off) != seq || sram.read(off+4) != copies
          || !pru.exchange(seq+2, copies)) fail("SRAM or PRU");
      last = copies;
      if (seq == 1000) {
        dma.release();
        if (!pru.stop() || !watchdog.stop()) fail("shutdown");
      } else if (!(seq ? watchdog.feed() : watchdog.arm())) fail("watchdog");
      l4_utcb_mr_u(u)->mr[0] = seq;
      if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, u,
              l4_msgtag(8, 1, 0, 0), L4_IPC_BOTH_TIMEOUT_0))) fail("health reply");
      if (seq == 1000) {
        printf("BBB_LAB PASS copies=%u bytes=%u reports=%u pru=%u watchdog=stopped\n",
               copies, dma.Bytes, reports, pru.last);
        return 0;
      }
    } else if (l4_ipc_error(tag, u) != L4_IPC_RETIMEOUT) fail("progress receive");
    src[0] = ++copies;
    if (!dma.copy() || dst[0] != copies) fail("EDMA completion");
  }
}
