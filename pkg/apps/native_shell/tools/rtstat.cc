// Read the producer's last completed sample without sending it an RPC.
#include <l4/re/env>
#include <l4/re/rm>
#include <l4/sys/kip.h>
#include <l4/turingos/rt_status.h>
#include <cstdio>

int main()
{
  auto env = L4Re::Env::env();
  auto page = env->get_cap<L4Re::Dataspace>("rt_status");
  L4Re::Dataspace::Stats info{};
  using F = L4Re::Rm::F;
  l4_addr_t addr = 0;
  if (!page.is_valid() || env->get_cap<void>("control").is_valid()
      || page->info(&info) || info.flags.w() || info.size != L4_PAGESIZE
      || env->rm()->attach(&addr, L4_PAGESIZE, F::Search_addr | F::R | F::Eager_map, page)) {
    puts("rtstat: expected a read-only status page and no control gate");
    return 1;
  }

  Rt_status::Sample s{};
  if (!reinterpret_cast<Rt_status::Page const *>(addr)->read(s)) {
    puts("rtstat: no stable sample");
    return 1;
  }
  auto now = l4_kip_clock_ns(l4re_kip());
  bool stale = now < s.updated_ns || now - s.updated_ns > 3ULL * Rt_status::Period_us * 1000;
  printf("RT_STATUS %s cpu=%u samples=%u last_ns=%u max_ns=%u sum_ns=%llu age_us=%llu ro=1 "
         "reads=%u unavailable=%u stale_handles=%u instance=%u priority=%u device_max_us=%u "
         "valid=%u output=%u recovery_us=%u\n",
         s.failed ? "FAILED" : stale ? "STALE" : "RUNNING",
         s.cpu, s.completed, s.last_ns, s.max_ns, (unsigned long long)s.sum_ns,
         (unsigned long long)((now - s.updated_ns) / 1000), s.device_reads,
         s.unavailable, s.stale_handles, s.instance, s.device_priority, s.device_max_us,
         s.sample_valid, s.output, s.recovery_us);
  return s.failed || stale;
}
