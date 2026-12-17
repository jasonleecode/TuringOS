// Read the producer's last completed sample without sending it an RPC.
#include <l4/re/env>
#include <l4/re/rm>
#include <l4/sys/kip.h>
#include <l4/turingos/rt_status.h>
#include <cstdio>
#include <l4/devfs/temperature.h>
#include <poll.h>
#include <unistd.h>

static int device(Rt_status::Page const *page, char const *mode)
{
  using Reading = Devfs::Temperature::Reading;
  if (Devfs::init() || Devfs::Temperature::install(page)) return 2;
  if (open("/dev/temp0", O_WRONLY) != -1 || errno != EROFS) return 3;
  int fd = open("/dev/temp0", O_RDONLY | O_NONBLOCK);
  int peer = open("/dev/temp0", O_RDONLY);
  if (fd < 0 || peer < 0) return 4;
  int alias = dup(fd);
  if (alias < 0 || close(fd)) return 5;
  Reading first{}, second{}, other{};
  pollfd p{alias, POLLIN, 0};
  int bytes = 0;
  if (poll(&p, 1, 400) != 1 || p.revents != POLLIN
      || ioctl(alias, FIONREAD, &bytes) || bytes != sizeof first
      || read(alias, &first, sizeof first) != sizeof first
      || read(peer, &other, sizeof other) != sizeof other
      || other.instance != first.instance || other.sequence < first.sequence)
    return 6;
  if (!strcmp(mode, "--watch")) {
    puts("RT_DEVFS waiting for replacement");
    fflush(stdout);
    auto deadline = l4_kip_clock(l4re_kip()) + 3000000;
    while (l4_kip_clock(l4re_kip()) < deadline) {
      if (poll(&p, 1, 200) < 0) return 10;
      if (read(alias, &second, sizeof second) < 0) {
        if (errno == EAGAIN) continue;
        if (errno != ESTALE) return 11;
        if (close(alias) || close(peer)) return 12;
        puts("RT_DEVFS PASS stale=1");
        return 0;
      }
    }
    return 13;
  }
  if (!strcmp(mode, "--orphan")) {
    puts("RT_DEVFS exit without close");
    fflush(stdout);
    _exit(0);
  }
  // Align to a publication and try a short, deliberately empty wait.
  if (poll(&p, 1, 400) != 1 || read(alias, &first, sizeof first) != sizeof first
      || poll(&p, 1, 2) != 0 || read(alias, &second, sizeof second) != -1
      || errno != EAGAIN) return 7;
  l4_sleep(170);
  if (poll(&p, 1, 400) != 1 || read(alias, &second, sizeof second) != sizeof second
      || second.sequence <= first.sequence + 1 || second.instance != first.instance
      || second.skipped != second.sequence - first.sequence - 1
      || second.celsius_x100 < 2450 || second.celsius_x100 > 2550) return 8;
  if (close(alias) || close(peer)) return 9;
  printf("RT_DEVFS PASS c100=%u instance=%u skipped=%u timeout=1 readers=2\n",
         second.celsius_x100, second.instance, second.skipped);
  return 0;
}

int main(int argc, char **argv)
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

  if (argc == 2 && (!strcmp(argv[1], "--device") || !strcmp(argv[1], "--orphan")
                    || !strcmp(argv[1], "--watch")))
    return device(reinterpret_cast<Rt_status::Page const *>(addr), argv[1]);
  Rt_status::Sample s{};
  if (!reinterpret_cast<Rt_status::Page const *>(addr)->read(s)) {
    puts("rtstat: no stable sample");
    return 1;
  }
  auto now = l4_kip_clock_ns(l4re_kip());
  bool stale = now < s.updated_ns || now - s.updated_ns > 3ULL * Rt_status::Period_us * 1000;
  printf("RT_STATUS %s cpu=%u samples=%u last_ns=%u max_ns=%u sum_ns=%llu age_us=%llu ro=1 "
         "reads=%u unavailable=%u stale_handles=%u instance=%u priority=%u device_max_us=%u "
         "valid=%u output=%u recovery_us=%u phase=%s startup=%u consecutive=%u peak_missing=%u checks=%u suppressed=%u\n",
         s.failed ? "FAILED" : stale ? "STALE" : Rt_status::name(s.phase),
         s.cpu, s.completed, s.last_ns, s.max_ns, (unsigned long long)s.sum_ns,
         (unsigned long long)((now - s.updated_ns) / 1000), s.device_reads,
         s.unavailable, s.stale_handles, s.instance, s.device_priority, s.device_max_us,
         s.sample_valid, s.output, s.recovery_us, Rt_status::name(s.phase), s.startup,
         s.consecutive, s.peak_missing, s.recovery_checks, s.suppressed);
  return s.failed || stale;
}
