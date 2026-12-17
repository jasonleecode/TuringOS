#pragma once

#include <stdint.h>

// A single periodic publisher and any number of read-only clients. All shared
// accesses are lock-free 32-bit operations, including on ARMv7. No reader can
// delay the publisher. A preempted or dead publisher never traps a reader in a
// spin loop, and the timestamp lets readers detect an old but coherent sample.
namespace Rt_status {
constexpr unsigned Period_us = 50000;
constexpr unsigned Deadline_us = 40000;

enum class Phase : uint32_t { Initializing, Wait_device, Ready, Running, Degraded, Recovering, Safe_stop };
inline char const *name(Phase p)
{
  switch (p) {
    case Phase::Initializing: return "INITIALIZING";
    case Phase::Wait_device: return "WAIT_DEVICE";
    case Phase::Ready: return "READY";
    case Phase::Running: return "RUNNING";
    case Phase::Degraded: return "DEGRADED";
    case Phase::Recovering: return "RECOVERING";
    default: return "SAFE_STOP";
  }
}

struct Sample {
  uint32_t cpu, completed, last_ns, max_ns, failed;
  uint64_t sum_ns, updated_ns;
  uint32_t device_reads = 0, unavailable = 0, stale_handles = 0;
  uint32_t instance = 0, device_priority = 0, device_max_us = 0;
  uint32_t sample_valid = 0, output = 0, recovery_us = 0;
  Phase phase = Phase::Initializing;
  uint32_t startup = 0, consecutive = 0, peak_missing = 0, recovery_checks = 0;
  uint32_t suppressed = 0, temperature_c100 = 0;

  void stop(uint64_t now)
  {
    failed = 1;
    phase = Phase::Safe_stop;
    updated_ns = now;
    temperature_c100 = sample_valid = output = 0;
  }
};

// Demo policy. No actuation while waiting for the first good sample or
// requalifying a device. A stop is latched until the domain is restarted.
struct Control {
  static constexpr unsigned Max_missing = 20, Startup_us = 5000000;
  unsigned streak = 0, last_device = 0;
  bool enable(Sample &s, bool valid, uint64_t now)
  {
    if (s.failed) return false;
    if (!valid) {
      streak = 0;
      ++s.consecutive;
      if (s.peak_missing < s.consecutive) s.peak_missing = s.consecutive;
      if (s.consecutive >= Max_missing) s.stop(now);
      else s.phase = Phase::Degraded;
      return false;
    }
    if (s.instance != last_device) {
      streak = 0;
      last_device = s.instance;
    }
    s.consecutive = 0;
    if (streak < 2) ++streak;
    if (streak < 2) {
      ++s.recovery_checks;
      s.phase = Phase::Recovering;
      return false;
    }
    s.phase = Phase::Running;
    return true;
  }
};

class Page {
  static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr),
                "status requires lock-free 32-bit words");
  uint32_t version;
  uint32_t fields[26];

public:
  // The loader creates a new zero-filled page for each producer.
  void publish(Sample const &s)
  {
    uint32_t v = __atomic_load_n(&version, __ATOMIC_RELAXED);
    uint32_t data[] = {s.cpu, s.completed, s.last_ns, s.max_ns, s.failed,
                       uint32_t(s.sum_ns), uint32_t(s.sum_ns >> 32),
                       uint32_t(s.updated_ns), uint32_t(s.updated_ns >> 32),
                       s.device_reads, s.unavailable, s.stale_handles, s.instance,
                       s.device_priority, s.device_max_us, s.sample_valid, s.output, s.recovery_us,
                       uint32_t(s.phase), s.startup, s.consecutive, s.peak_missing,
                       s.recovery_checks, s.suppressed, s.temperature_c100, 0x54520102};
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
      if (data[25] != 0x54520102) return false;
      s = {data[0], data[1], data[2], data[3], data[4],
           data[5] | (uint64_t(data[6]) << 32), data[7] | (uint64_t(data[8]) << 32),
           data[9], data[10], data[11], data[12], data[13], data[14], data[15], data[16], data[17],
           Phase(data[18]), data[19], data[20], data[21], data[22], data[23], data[24]};
      return s.updated_ns != 0;
    }
    return false;
  }
};
static_assert(sizeof(Page) <= 4096, "status exceeds the shared page");
}
