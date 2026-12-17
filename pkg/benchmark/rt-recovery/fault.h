#pragma once

#include "observe.h"
#include "../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_resource.h>
#include <l4/turingos/rt_trace.h>

namespace Recovery {
// Only ds18b20-fault links this script. No RPC can arm it on a normal
// system. Actor 2 is the disposable client, actor 1 the real input thread.
class Fault {
  unsigned reads = 0, blocked = 0;
  bool delayed = false;

public:
  void before_reply(Rt::Client const &client, Rt::Message const &m, int value)
  {
    delayed = false;
    if (value == -EMFILE) { ++blocked; return; }
    if ((m.data >> 24) != unsigned(Rt::Io::Read) || value <= 0) return;
    auto gen = client.instance();
    if (m.sender == 2) {
      if (gen != 1 || m.priority != 70) Bench::fail("disposable reader");
      Bench::sleep_until_us(Rt::now_us() + 180000);
      if (Rt::now_us() >= m.deadline) Bench::fail("probe already timed out");
      delayed = true;
    } else {
      if (m.sender != 1 || m.priority != 80) Bench::fail("control reader");
      ++reads;
      if (gen == 1 && reads == 1) {
        if (!blocked) Bench::fail("no live session contention");
        printf("RT_LEASE PASS blocked=%u reclaimed=1\n", blocked);
      }
      if (reads == 10) memory(gen);
      if ((gen == 1 && reads == 14) || (gen == 2 && reads == 20)) {
        stack("temp0", gen == 1 ? "exit" : "late");
        printf("RT_DRIVER_EXIT instance=%u request=%llu read=%u phase=before_reply at_us=%llu\n",
               gen, (unsigned long long)m.request, reads, (unsigned long long)Rt::now_us());
        fflush(stdout);
        _exit(80 + gen);
      }
      if (gen == 2 && reads == 14) {
        Bench::sleep_until_us(m.deadline + 15000);
        delayed = true;
      }
    }
    if (delayed) {
      Rt::Kernel_budget k{};
      auto until = Rt::now_us() + 100000;
      // A concurrent Open can briefly donate priority while we are busy.
      do {
        if (!k.capture(pthread_l4_cap(pthread_self())) || Rt::now_us() >= until)
          Bench::fail("driver revocation");
        if (k.priority == 25) break;
        Bench::sleep_until_us(Rt::now_us() + 1000);
      } while (true);
    }
  }

  void replied(Rt::Client const &client, Rt::Message const &m, int rc)
  {
    if (delayed) {
      if (rc != ETIMEDOUT || (m.sender == 2 && Rt::now_us() >= m.deadline))
        Bench::fail("obsolete driver reply", rc);
      printf("RT_CANCEL PASS peer=%u revoked=25 late=1 request=%llu\n",
             m.sender, (unsigned long long)m.request);
    }
    if (client.instance() == 3) observe("temp0", 15, 45);
  }
};
}
