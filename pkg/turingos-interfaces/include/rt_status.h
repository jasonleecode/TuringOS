#pragma once

#include <stdint.h>

// A single periodic publisher and any number of read-only clients. All shared
// accesses are lock-free 32-bit operations, including on ARMv7. No reader can
// delay the publisher. A preempted or dead publisher never traps a reader in a
// spin loop, and the timestamp lets readers detect an old but coherent sample.
namespace Rt_status {
constexpr unsigned Period_us = 50000;
constexpr unsigned Deadline_us = 40000;

struct Sample {
  uint32_t cpu, completed, last_ns, max_ns, failed;
  uint64_t sum_ns, updated_ns;
  uint32_t device_reads = 0, unavailable = 0, stale_handles = 0;
  uint32_t instance = 0, device_priority = 0, device_max_us = 0;
  uint32_t sample_valid = 0, output = 0, recovery_us = 0;
};

class Page {
  static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr),
                "status requires lock-free 32-bit words");
  uint32_t version;
  uint32_t fields[18];

public:
  // The loader creates a new zero-filled page for each producer.
  void publish(Sample const &s)
  {
    uint32_t v = __atomic_load_n(&version, __ATOMIC_RELAXED);
    uint32_t data[] = {s.cpu, s.completed, s.last_ns, s.max_ns, s.failed,
                       uint32_t(s.sum_ns), uint32_t(s.sum_ns >> 32),
                       uint32_t(s.updated_ns), uint32_t(s.updated_ns >> 32),
                       s.device_reads, s.unavailable, s.stale_handles, s.instance,
                       s.device_priority, s.device_max_us, s.sample_valid, s.output, s.recovery_us};
    static_assert(sizeof fields == sizeof data, "status layout");
    __atomic_store_n(&version, v + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i)
      __atomic_store_n(&fields[i], data[i], __ATOMIC_RELAXED);
    __atomic_store_n(&version, v + 2, __ATOMIC_RELEASE);
  }

  bool read(Sample &s) const
  {
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
      uint32_t v = __atomic_load_n(&version, __ATOMIC_ACQUIRE);
      if (v & 1) continue;
      uint32_t data[sizeof fields / sizeof fields[0]];
      for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i)
        data[i] = __atomic_load_n(&fields[i], __ATOMIC_RELAXED);
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      if (v != __atomic_load_n(&version, __ATOMIC_RELAXED)) continue;
      s = {data[0], data[1], data[2], data[3], data[4],
           data[5] | (uint64_t(data[6]) << 32), data[7] | (uint64_t(data[8]) << 32),
           data[9], data[10], data[11], data[12], data[13], data[14], data[15], data[16], data[17]};
      return s.updated_ns != 0;
    }
    return false;
  }
};
static_assert(sizeof(Page) <= 4096, "status exceeds the shared page");
}
