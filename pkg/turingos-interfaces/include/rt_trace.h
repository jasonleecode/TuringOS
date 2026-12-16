#pragma once
#include <stdint.h>
#include <l4/sys/thread.h>
#include <l4/sys/ipc.h>

namespace Rt {
// Last eight kernel events for the requesting thread. Timestamps are the
// low 32 bits of the monotonic microsecond clock. Read in sequence order.
struct Trace {
  enum Kind { Out = 1, In, Call, Send, Receive };
  struct Event { uint32_t us, kind, cpu, priority; };
  Event events[8];
  unsigned sequence, count, pager_faults;

  bool capture(l4_cap_idx_t thread)
  {
    constexpr unsigned Cookie = 0x52545432;
    auto u = l4_utcb();
    auto mr = l4_utcb_mr_u(u)->mr;
    mr[0] = L4_THREAD_STATS_OP;
    mr[1] = Cookie;
    auto tag = l4_ipc_call(thread, u, l4_msgtag(L4_PROTO_THREAD, 2, 0, 0), L4_IPC_NEVER);
    if (l4_error(tag) || tag.words() != 19 || mr[0] != Cookie) return false;
    pager_faults = mr[18];
    sequence = mr[1];
    count = sequence < 8 ? sequence : 8;
    for (unsigned i = 0; i < count; ++i) {
      unsigned slot = (sequence - count + i) % 8;
      unsigned bits = mr[3 + 2*slot];
      events[i] = {uint32_t(mr[2 + 2*slot]), bits >> 24, (bits >> 8) & 65535, bits & 255};
    }
    return true;
  }

  unsigned overwritten_since(unsigned previous) const
  {
    unsigned delta = sequence - previous;
    return delta > 8 ? delta - 8 : 0;
  }
};
}
