#include "../../turingos-interfaces/include/rt_status.h"
#include <atomic>
#include <cassert>
#include <thread>

int main()
{
  Rt_status::Page page{};
  Rt_status::Sample s{};
  assert(!page.read(s));
  constexpr unsigned count = 100000;
  constexpr uint64_t tick = 50000000;
  std::atomic<bool> done{false};
  std::thread writer([&] {
    for (unsigned n = 1; n <= count; ++n)
      page.publish({1, n, n, n, 0, uint64_t(n) * (n + 1) / 2, n * tick,
                    n - 1, 1, 1, n, 80, n, 1, n & 1, n * 2});
    done.store(true);
  });
  do {
    if (!page.read(s)) continue;
    uint64_t n = s.completed;
    assert(s.cpu == 1 && !s.failed && n && s.last_ns == n && s.max_ns == n);
    assert(s.updated_ns == n * tick && s.sum_ns == n * (n + 1) / 2);
    assert(s.device_reads + s.unavailable == n && s.stale_handles == 1 &&
           s.instance == n && s.device_priority == 80 && s.device_max_us == n);
    assert(s.sample_valid == 1 && s.output == (n & 1) && s.recovery_us == n * 2);
  } while (!done.load());
  writer.join();
  assert(page.read(s) && s.completed == count && s.updated_ns == count * tick);
  assert(s.sum_ns == uint64_t(count) * (count + 1) / 2);
  s.failed = 1;
  page.publish(s);
  assert(page.read(s) && s.failed);
}
