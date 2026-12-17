/*
 * ds18b20-server — DS18B20 temperature sensor as an independent L4Re driver.
 * Copyright (c) 2026 Jason Lee <jasonlee@turingos.org>
 * License: MIT
 *
 * Driver-framework Phase 0: instead of native_shell linking the ds18b20 lib and
 * bit-banging GPIO with the shell's full cap set, the driver runs here as its
 * own task holding only { svr (its service gate), vbus (GPIO) }.  Clients call
 * the Temp_svr protocol (temp_proto.h) over IPC.
 *
 * On hardware without a DS18B20/GPIO (e.g. QEMU virt) it falls back to a
 * SIMULATED reading so the IPC path is still demonstrable — clearly flagged,
 * never passed off as a real measurement.
 */

#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <pthread-l4.h>
#include <l4/util/util.h>

#include <l4/re/env>
#include <l4/re/namespace>
#include <l4/re/util/br_manager>
#include <l4/re/util/object_registry>
#include <l4/sys/cxx/ipc_epiface>
#include <l4/sys/kip.h>
#include <l4/vbus/vbus>
#include <l4/vbus/vbus_gpio>

#include <l4/ds18b20/ds18b20.h>
#include <l4/turingos/temp_proto.h>
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_resource.h>
#include <l4/turingos/rt_sensor.h>
#ifdef TURINGOS_TEST_RECOVERY
#include "fault.h"
#endif

namespace {

enum { DS18B20_GPIO_PIN = 4 };

int simulated_temperature()
{
  // Both the ordinary RPC and the real-time worker observe the same
  // synthetic device. There is no shared mutable conversion state.
  return 2500 + int((l4_kip_clock(l4re_kip()) / 50000) % 101) - 50;
}

// This endpoint exists only in the virt control composition. Do not run
// a physical 1-wire conversion on the time-limited request path.
void *sample_worker(void *)
{
  using namespace Rt;
#ifdef TURINGOS_TEST_RECOVERY
  Recovery::origin(__builtin_frame_address(0));
#endif
  Client c(L4Re::Env::env()->get_cap<void>("rt_temp").cap());
  Resource<1> sessions;
  sessions.prepare();
  if (c.join(pthread_l4_cap(pthread_self()), now_us() + 1000000)
      || !sessions.set_instance(c.instance())) exit(1);
  constexpr Time Lease_us = 500000;
#ifdef TURINGOS_TEST_RECOVERY
  if (c.instance() == 1) Recovery::stack("temp0", "startup");
  Recovery::Fault fault;
#endif
  for (;;) {
    Message m{};
    int rc = c.receive(m, sessions.next_expiry(now_us() + Lease_us));
    Time now = now_us();
    sessions.expire(now);
    if (rc == ESTALE) {
      if (c.rejoin(pthread_l4_cap(pthread_self()), now_us() + 100000)) {
        l4_sleep(10);
        continue;
      }
      printf("RT_MANAGER device instance=%u\n", c.instance());
      sessions = {};
      if (!sessions.set_instance(c.instance())) exit(1);
      continue;
    }
    if (rc == EIO) { l4_sleep(10); continue; }
    if (rc == ETIMEDOUT) continue;
    if (rc) exit(1);
    unsigned peer = m.sender;
    if (m.data == command(Io::Open)) sessions.disconnect(peer);
    rc = sessions.serve(peer, m.data, [&] {
      // Return the priority actually applied by the broker alongside the
      // simulated centidegree measurement. Bit 16 identifies simulation.
      return int(Sensor::pack(simulated_temperature(), m.priority));
    }, [&](int value) {
#ifdef TURINGOS_TEST_RECOVERY
      fault.before_reply(c, m, value);
#endif
      // Consume even an expired server slot. rtmgr checks the original
      // sender's deadline before it can deliver any payload.
      return c.reply(unsigned(value), now_us() + 20000);
    }, now + Lease_us);
#ifdef TURINGOS_TEST_RECOVERY
    fault.replied(c, m, rc);
#endif
    if (rc && rc != ETIMEDOUT && rc != EIO && rc != ESTALE) exit(1);
  }
}

class Temp_impl : public L4::Epiface_t<Temp_impl, Temp_svr>
{
public:
  explicit Temp_impl(Ds18b20 *sensor) : _sensor(sensor) {}  // nullptr => sim

  long op_read_temp_c100(Temp_svr::Rights, int &c100, l4_uint32_t &flags)
  {
    if (_sensor)
      {
        int v = 0;
        if (_sensor->read_temp_c100(&v) != L4_EOK)
          return -L4_EIO;
        c100  = v;
        flags = 0;                       // real measurement
        return L4_EOK;
      }

    /* Simulated: no real sensor.  Drift a synthetic value a little so repeated
     * reads change — purely to exercise the IPC round-trip. */
    c100  = simulated_temperature();
    flags = 1;                           // simulated
    return L4_EOK;
  }

private:
  Ds18b20 *_sensor;
};

} // namespace

static L4Re::Util::Registry_server<L4Re::Util::Br_manager_hooks> server;

int main()
{
  if (l4_boot_verbose())
    printf("[ds18b20-server] starting\n");

  /* Only cap we hold for hardware: the vbus carrying the GPIO controller. */
  Ds18b20 *sensor = nullptr;
  auto vbus = L4Re::Env::env()->get_cap<L4vbus::Vbus>("vbus");
  if (vbus.is_valid())
    {
      L4vbus::Device gpio_dev;
      if (vbus->root().device_by_hid(&gpio_dev, "gpio") >= 0)
        {
          static Ds18b20 s(L4vbus::Gpio_pin(gpio_dev, DS18B20_GPIO_PIN));
          if (s.present())
            {
              sensor = &s;
              printf("[ds18b20-server] DS18B20 found on GPIO pin %d\n",
                     DS18B20_GPIO_PIN);
            }
          else
            printf("[ds18b20-server] no DS18B20 on GPIO pin %d — simulated mode\n",
                   DS18B20_GPIO_PIN);
        }
      else if (l4_boot_verbose())
        printf("[ds18b20-server] no GPIO device on vbus — simulated mode\n");
    }
  else
    printf("[ds18b20-server] no 'vbus' cap — simulated mode\n");

  /* Self-allocate a service gate (no ned-provided "svr" cap needed) and
   * publish it in the shared "dev" registry under our device name, so clients
   * discover us by name instead of ned hard-wiring a per-driver cap. */
  static Temp_impl impl(sensor);
  auto gate = server.registry()->register_obj(&impl);
  if (!gate.is_valid())
    {
      printf("[ds18b20-server] ERROR: cannot allocate service gate — exiting\n");
      return 1;
    }

  auto dev = L4Re::Env::env()->get_cap<L4Re::Namespace>("dev");
  if (dev.is_valid() && dev->register_obj("temp0", gate, L4Re::Namespace::Rw | L4Re::Namespace::Overwrite) >= 0)
    printf("ds18b20 registered as dev/temp0 (%s)\n",
           sensor ? "real sensor" : "simulated");
  else
    printf("[ds18b20-server] WARN: 'dev' registry unavailable — not discoverable\n");

  if (L4Re::Env::env()->get_cap<void>("rt_temp").is_valid()) {
    pthread_t worker;
    if (sensor || pthread_create(&worker, nullptr, sample_worker, nullptr)) return 1;
  }
  server.loop();
  return 0;
}
