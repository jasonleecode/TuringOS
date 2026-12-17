#pragma once
#include <stdint.h>

namespace Board {
// Lab allocations, subject to physical validation. IRQ selection is later
// than the pin edge. Reserve the input delay and the final check -> pin WCET.
struct Deadline {
  static constexpr uint64_t End_ns = 2000000, Input_ns = 100000, Output_ns = 100000;
  uint64_t dispatch = 0;
  bool arm(uint64_t irq, uint64_t previous, uint64_t now)
  {
    dispatch = irq;
    return irq > previous && permits(now);
  }
  uint64_t rpc_us() const { return (dispatch + End_ns - Input_ns - Output_ns) / 1000; }
  bool permits(uint64_t now) const
  { return dispatch && now >= dispatch && now - dispatch < End_ns - Input_ns - Output_ns; }
  template<typename Write>
  bool commit(uint64_t now, Write write) const
  {
    if (!permits(now)) return false;
    write();
    return true;
  }
};
}
