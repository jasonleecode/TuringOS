#include "irq.h"
#include "../../bench_runtime.h"
#include <l4/re/rm>
#include <l4/re/util/unique_cap>
#include <l4/sys/icu>
#include <l4/sys/irq>
#include <l4/vbus/vbus>
#include <l4/vbus/vbus.h>

void test_irq()
{
  auto env = L4Re::Env::env();
  auto outside = l4_sched_param(85);
  outside.affinity = l4_sched_cpu_set(0, 0, 1);
  if (Bench::online_cpus() != 2
      || l4_error(env->scheduler()->run_thread(env->main_thread(), outside)) != -L4_EINVAL)
    Bench::fail("IRQ affinity");
  Bench::schedule(pthread_self(), 85, 1);

  auto bus = env->get_cap<L4vbus::Vbus>("vbus");
  L4vbus::Device dev;
  l4vbus_device_t info;
  unsigned line = ~0u;
  l4_addr_t base = 0;
  while (!bus->root().next_device(&dev, L4VBUS_MAX_DEPTH, &info)) {
    if (dev.is_compatible("arm,pl031") != 1) continue;
    for (unsigned i = 0; i < info.num_resources; ++i) {
      l4vbus_resource_t res;
      if (dev.get_resource(i, &res)) Bench::fail("RTC resource");
      if (res.type == L4VBUS_RESOURCE_IRQ) line = res.start;
      if (res.type == L4VBUS_RESOURCE_MEM && res.start == 0x9010000
          && res.end == 0x9010fff) base = res.start;
    }
    break;
  }
  if (!base || line == ~0u) Bench::fail("RTC bus");
  auto ds = L4::Ipc::make_cap_rw(L4::cap_reinterpret_cast<L4Re::Dataspace>(bus));
  l4_addr_t addr = 0;
  using F = L4Re::Rm::F;
  if (env->rm()->attach(&addr, 4096, F::Search_addr | F::RW | F::Eager_map
                        | F::Cache_uncached, ds, base, L4_PAGESHIFT))
    Bench::fail("RTC MMIO");

  auto icu = L4Re::Util::make_unique_cap<L4::Icu>();
  auto irq = L4Re::Util::make_unique_del_cap<L4::Irq>();
  l4vbus_device_handle_t handle = L4VBUS_NULL;
  if (!icu.is_valid() || !irq.is_valid()
      || l4vbus_get_device_by_hid(bus.cap(), L4VBUS_ROOT_BUS, &handle,
                                 "L40009", L4VBUS_MAX_DEPTH, nullptr)
      || l4vbus_vicu_get_cap(bus.cap(), handle, icu.cap())
      || l4_error(env->factory()->create(irq.get()))
      || l4_error(icu->bind(line, irq.get())) != 0
      || l4_error(l4_rcv_ep_bind_thread(irq.cap(), env->main_thread().cap(), 4)))
    Bench::fail("RTC direct IRQ binding");

  enum { Data = 0, Match = 1, Mask = 4, Pending = 6, Clear = 7 };
  auto rtc = reinterpret_cast<volatile unsigned *>(addr);
  auto sample = env->get_cap<void>("sample");
  if (sample.is_valid()
      && l4_error(l4_rcv_ep_bind_thread(sample.cap(), env->main_thread().cap(), 8)))
    Bench::fail("RTC sample gate");
  unsigned seconds = 0;
  rtc[Clear] = 1;
  rtc[Mask] = 1;
  for (unsigned i = 0; i < 3; ++i) {
    rtc[Match] = rtc[Data] + 1;
    auto t = l4_timeout_from_us(2500000);
    auto tag = l4_irq_receive(irq.cap(), l4_timeout(t, t));
    if (l4_msgtag_has_error(tag)) Bench::fail("RTC alarm wait", l4_ipc_error(tag, l4_utcb()));
    if (!(rtc[Pending] & 1)) Bench::fail("RTC missing pending flag");
    if (!i) seconds = rtc[Data] % 86400;
    rtc[Clear] = 1;
    if (rtc[Pending] & 1) Bench::fail("RTC ack");
    // The line stays masked until the next irq_receive. Only the service
    // experiment has the capability to request the first alarm sample.
    if (!i && sample.is_valid()) {
      l4_umword_t label;
      auto request = l4_ipc_wait(l4_utcb(), &label, l4_timeout(t, t));
      if (l4_msgtag_has_error(request) || label != 8 || request.label() != 1
          || request.words() || request.items()) Bench::fail("RTC sample request");
      l4_utcb_mr_u(l4_utcb())->mr[0] = seconds;
      auto result = l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(2, 1, 0, 0),
                                 L4_IPC_BOTH_TIMEOUT_0);
      if (l4_msgtag_has_error(result)) Bench::fail("RTC sample reply");
    }
  }
  rtc[Mask] = 0;
  if (sample.is_valid()) printf("RT_ALARM PASS seconds=%u\n", seconds);
  puts("RT_IRQ PASS cpu=1 alarms=3 outside_denied=1");
}
