// BeagleBone Black lwext4 backend. The vbus holds one AM335x MMCHS page.
#include "bbb_blockdev.h"
#include <l4/re/env>
#include <l4/re/rm>
#include <l4/sys/kip.h>
#include <l4/util/util.h>
#include <l4/vbus/vbus>

namespace {
using namespace Bbb_mmc;
struct Mmio {
  volatile uint32_t *base;
  uint32_t read(Register reg) const { return base[reg / 4]; }
  void write(Register reg, uint32_t value) const { base[reg / 4] = value; }
  uint64_t now() const { return l4_kip_clock(l4re_kip()); }
  void pause() const { l4_sleep(1); }
};

volatile uint32_t *map_controller(unsigned base)
{
  auto env = L4Re::Env::env();
  auto bus = env->get_cap<L4vbus::Vbus>("vbus");
  if (!bus.is_valid()) return nullptr;
  L4vbus::Device dev;
  l4vbus_device_t info;
  while (!bus->root().next_device(&dev, L4VBUS_MAX_DEPTH, &info)) {
    if (dev.is_compatible("turingos,am335x-hsmmc") != 1) continue;
    for (unsigned i = 0; i < info.num_resources; ++i) {
      l4vbus_resource_t r;
      if (dev.get_resource(i, &r) || r.type != L4VBUS_RESOURCE_MEM ||
          r.start != base || r.end != base + 4095) continue;
      l4_addr_t address = 0;
      auto ds = L4::cap_reinterpret_cast<L4Re::Dataspace>(bus);
      using F = L4Re::Rm::F;
      if (env->rm()->attach(&address, 4096, F::Search_addr | F::RW | F::Eager_map |
                            F::Cache_uncached, L4::Ipc::make_cap_rw(ds), base, L4_PAGESHIFT))
        return nullptr;
      return reinterpret_cast<volatile uint32_t *>(address);
    }
  }
  return nullptr;
}
}

ext4_blockdev *bbb_blockdev(bool sd)
{
  const char *name = sd ? "MMC0 microSD" : "MMC1 eMMC";
  auto base = map_controller(sd ? 0x48060000 : 0x481d8000);
  if (!base) {
    printf("%s: missing MMIO resource\n", name);
    return nullptr;
  }
  static Card<Mmio> card(Mmio{base});
  if (!card.init(sd ? Medium::Sd : Medium::Emmc)) {
    printf("%s: init failed at CMD%u, STAT=%08x\n", name, card.last_cmd, base[Stat / 4]);
    return nullptr;
  }
  static Volume<Card<Mmio>> data(card);
  auto status = data.probe();
  if (status != Result::Ok) {
    const char *reason = status == Result::Io_error ? "read error" :
      status == Result::Invalid_table ? "invalid or unsupported partition table" :
      status == Result::Not_found ? "no TURINGDATA partition" :
      status == Result::Ambiguous ? "multiple TURINGDATA partitions" :
                                    "incompatible TURINGDATA filesystem";
    printf("%s: %s\n", name, reason);
    return nullptr;
  }

  auto range = data.range();
  printf("%s: TURINGDATA start=%u sectors=%u\n", name, range.first, range.count);
  static Blockdev<Card<Mmio>> dev(data);
  return dev.get();
}
