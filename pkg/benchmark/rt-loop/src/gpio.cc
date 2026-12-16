#include "../../bench_runtime.h"
#include "gpio.h"
#include <l4/re/rm>
#include <l4/sys/icu>
#include <l4/vbus/vbus>
#include <l4/vbus/vbus.h>

namespace {
enum Reg {
  Status = 0x2c, Enable = 0x34, Disable = 0x3c, Direction = 0x134,
  Low = 0x140, High = 0x144, Rising = 0x148, Falling = 0x14c,
  Clear = 0x190, Set = 0x194
};
}

void Gpio::open()
{
  auto env = L4Re::Env::env();
  auto bus = env->get_cap<L4vbus::Vbus>("vbus");
  if (!bus.is_valid()) Bench::fail("GPIO vbus");
  L4vbus::Device dev;
  l4vbus_device_t info;
  unsigned line = ~0u;
  l4_addr_t base = 0;
  while (!bus->root().next_device(&dev, L4VBUS_MAX_DEPTH, &info)) {
    if (dev.is_compatible("turingos,rt-gpio") != 1) continue;
    for (unsigned i = 0; i < info.num_resources; ++i) {
      l4vbus_resource_t res;
      if (dev.get_resource(i, &res)) Bench::fail("GPIO resource");
      if (res.type == L4VBUS_RESOURCE_IRQ) line = res.start;
      if (res.type == L4VBUS_RESOURCE_MEM && res.start == 0x4804c000
          && res.end == 0x4804cfff) base = res.start;
    }
    break;
  }
  if (!base || line == ~0u) Bench::fail("GPIO bank 1");
  auto ds = L4::Ipc::make_cap_rw(L4::cap_reinterpret_cast<L4Re::Dataspace>(bus));
  l4_addr_t addr = 0;
  using F = L4Re::Rm::F;
  if (env->rm()->attach(&addr, 4096, F::Search_addr | F::RW | F::Eager_map
                        | F::Cache_uncached, ds, base, L4_PAGESHIFT))
    Bench::fail("GPIO MMIO");

  auto icu = L4Re::Util::make_unique_cap<L4::Icu>();
  irq = L4Re::Util::make_unique_del_cap<L4::Irq>();
  l4vbus_device_handle_t handle = L4VBUS_NULL;
  if (!icu.is_valid() || !irq.is_valid()
      || l4vbus_get_device_by_hid(bus.cap(), L4VBUS_ROOT_BUS, &handle,
                                 "L40009", L4VBUS_MAX_DEPTH, nullptr)
      || l4vbus_vicu_get_cap(bus.cap(), handle, icu.cap())
      || l4_error(env->factory()->create(irq.get()))
      || l4_error(icu->bind(line, irq.get())) != 0
      || l4_error(l4_rcv_ep_bind_thread(irq.cap(), pthread_l4_cap(pthread_self()), 4)))
    Bench::fail("GPIO direct IRQ binding");

  regs = reinterpret_cast<volatile unsigned *>(addr);
  if (read(Enable) || read(Enable + 4) || (read(Direction) & (input | output)) != (input | output)
      || ((read(Low) | read(High) | read(Falling) | read(Rising)) & input))
    Bench::fail("GPIO bank in use");
  set(false);
  write(Direction, read(Direction) & ~output);
  write(Rising, read(Rising) | input);
  write(Status, input);
  write(Enable, input);
}

bool Gpio::receive(unsigned timeout_us)
{
  auto t = l4_timeout_from_us(timeout_us);
  auto tag = l4_irq_receive(irq.cap(), l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || !(read(Status) & input)) return false;
  write(Status, input);
  // Drain posted W1C before unmasking. A second edge this early violates
  // the single-event contract. Do not silently merge it into this sample.
  return !(read(Status) & input);
}

void Gpio::set(bool high)
{
  write(high ? Set : Clear, output);
  (void)read(Direction); // drain posted MMIO writes
}

void Gpio::close()
{
  write(Disable, input);
  write(Rising, read(Rising) & ~input);
  write(Status, input);
  set(false);
  write(Direction, read(Direction) | output);
}
