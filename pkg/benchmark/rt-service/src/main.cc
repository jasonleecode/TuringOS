#include "../../bench_runtime.h"
#include "schedule.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_pthread.h>
#include <l4/turingos/rt_resource.h>
#include <l4/turingos/rt_trace.h>
#include <l4/sys/rcv_endpoint.h>
#include <l4/re/mem_alloc>
#include <l4/devfs/devfs.h>
#include <atomic>
#include <cstring>

namespace {
using namespace Rt;
pthread_mutex_t lock, repair, discard;
std::atomic<bool> locked{false}, waiting{false}, recovering{false};

Time end() { return now_us() + 2000000; }
l4_cap_idx_t self() { return pthread_l4_cap(pthread_self()); }
l4_cap_idx_t gate(char const *name)
{ return L4Re::Env::env()->get_cap<void>(name).cap(); }

void check(int rc, char const *where)
{
  if (rc) Bench::fail(where, rc);
}

Status_info status(Client const &c)
{
  Status_info info{};
  check(c.status(info, end()), "status");
  return info;
}

void capture(Trace &t, unsigned cpu, unsigned priority)
{
  if (!t.capture(self())) Bench::fail("kernel trace");
  unsigned inputs = 0, outputs = 0, calls = 0;
  for (unsigned i = 0; i < t.count; ++i) {
    auto const &e = t.events[i];
    if (e.kind == Trace::In && e.cpu == cpu && e.priority == priority) ++inputs;
    if (e.kind == Trace::Out) ++outputs;
    if (e.kind == Trace::Call) ++calls;
  }
  if (!inputs || !outputs || !calls) Bench::fail("trace events", t.sequence);
}

void report(Trace const &t, unsigned cpu)
{
  printf("RT_TRACE PASS cpu=%u priority=80 records=%u overwritten=%u\n",
         cpu, t.count, t.overwritten_since(0));
}

void prefault()
{
  volatile unsigned char stack[8192];
  for (unsigned i = 0; i < sizeof(stack); i += 1024) stack[i] = 0;
  (void)stack[0];
}

unsigned sample(Time until)
{
  auto u = l4_utcb();
  auto t = l4_timeout_abs_u(until, 2, u);
  auto tag = l4_ipc_call(gate("sample"), u, l4_msgtag(1, 0, 0, 0), l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || tag.label() != 2 || tag.words() != 1)
    Bench::fail("sample IPC");
  return l4_utcb_mr_u(u)->mr[0];
}

void *owner(void *)
{
  prefault();
  Client c(gate("owner"));
  check(c.join(self(), end()), "owner admission");
  check(bind_pthread(gate("owner")), "owner binding");
  check(pthread_mutex_lock(&lock), "owner lock");
  check(pthread_mutex_lock(&repair), "repair owner");
  check(pthread_mutex_lock(&discard), "discard owner");
  if (unbind_pthread() != EBUSY) Bench::fail("unbind while locked");
  locked = true;
  Time limit = now_us() + 4000000;
  while (!waiting || status(c).priority != 15) {
    if (now_us() > limit) Bench::fail("low donation");
    Bench::sleep_until_us(now_us() + 500);
  }
  // Let the high client issue its request only once the low client's real
  // pthread lock request has reached the manager and propagated to this CPU.
  check(l4_error(l4_rcv_ep_bind_thread(gate("start"), self(), 4)), "start gate");
  l4_umword_t label;
  auto t = l4_timeout_from_us(3000000);
  auto tag = l4_ipc_wait(l4_utcb(), &label, l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || label != 4) Bench::fail("start request");
  if (l4_msgtag_has_error(l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(0, 0, 0, 0),
                                       L4_IPC_BOTH_TIMEOUT_0))) Bench::fail("start reply");
  while (status(c).priority != 80) {
    if (now_us() > limit) Bench::fail("busy boost");
    Bench::sleep_until_us(now_us() + 500);
  }
  Trace t0{};
  capture(t0, 0, 80);
  check(pthread_mutex_unlock(&lock), "release");
  if (status(c).priority != 10) Bench::fail("owner priority");
  report(t0, 0);
  recovering = true;
  while (status(c).priority != 80) {
    if (now_us() > limit) Bench::fail("robust waiter");
    Bench::sleep_until_us(now_us() + 500);
  }
  // Exercise pthread teardown with two owned locks, one with a blocked waiter.
  return nullptr;
}

void recover()
{
  auto limit = end();
  while (!recovering) {
    if (now_us() > limit) Bench::fail("recovery startup");
    Bench::sleep_until_us(now_us() + 500);
  }
  if (consistent(&repair) != EPERM) Bench::fail("foreign repair");
  if (pthread_mutex_lock(&repair) != EOWNERDEAD) Bench::fail("missing owner death");
  check(consistent(&repair), "recover");
  if (consistent(&repair) != EINVAL) Bench::fail("double repair");
  check(pthread_mutex_unlock(&repair), "unlock recovered");
  check(pthread_mutex_trylock(&repair), "reuse recovered");
  check(pthread_mutex_unlock(&repair), "release recovered");
  if (pthread_mutex_trylock(&discard) != EOWNERDEAD) Bench::fail("unclaimed lock");
  check(pthread_mutex_unlock(&discard), "discard");
  if (pthread_mutex_lock(&discard) != ENOTRECOVERABLE) Bench::fail("reused invalid data");
  puts("RT_ROBUST PASS owner_dead=2 repaired=1 poisoned=1");
}

void device(Client const &c)
{
  prefault();
  L4Re::Mem_alloc::Stats stats{};
  if (L4Re::Env::env()->mem_alloc()->info(stats) || stats.quota != 2 * 1024 * 1024)
    Bench::fail("device memory quota");
  Trace t1{}, warm{}, done{};
  Resource<2> sessions;
  sessions.prepare();
  pthread_mutexattr_t attr;
  check(pthread_mutexattr_init(&attr), "attr");
  check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT), "inherit");
  int protocol;
  check(pthread_mutexattr_getprotocol(&attr, &protocol), "protocol");
  if (protocol != PTHREAD_PRIO_INHERIT) Bench::fail("protocol readback");
  check(pthread_mutex_init(&lock, &attr), "mutex init");
  check(pthread_mutexattr_destroy(&attr), "attr release");
  check(init_robust(&repair), "init recoverable");
  check(init_robust(&discard), "init discarded");
  auto thread = Bench::start(owner, nullptr);
  Time limit = end();
  while (!locked) {
    if (now_us() >= limit) Bench::fail("owner startup");
    Bench::sleep_until_us(now_us() + 500);
  }
  check(c.join(self(), end()), "service admission");
  check(bind_pthread(gate("policy")), "service binding");
  unsigned reads = 0, seconds = 0;
  for (unsigned n = 0; n < 6; ++n) {
    Message m{};
    check(c.receive(m, end()), "receive");
    auto before = status(c).priority;
    if (n == 0 && before != 15) Bench::fail("lower server priority", before);
    int rc = sessions.serve(m.sender, m.data, [&]() {
      if (!reads) {
        if (pthread_mutex_trylock(&lock) != EBUSY) Bench::fail("trylock");
        timespec timeout;
        check(clock_gettime(CLOCK_REALTIME, &timeout), "clock");
        timeout.tv_nsec += 5000000;
        if (timeout.tv_nsec >= 1000000000) {
          timeout.tv_nsec -= 1000000000;
          ++timeout.tv_sec;
        }
        if (pthread_mutex_timedlock(&lock, &timeout) != ETIMEDOUT)
          Bench::fail("timed mutex");
        waiting = true;
      }
      check(pthread_mutex_lock(&lock), "read mutex");
      if (!reads++) {
        if (status(c).priority != 80) Bench::fail("busy service donation");
        capture(t1, 1, 80);
      }
      check(pthread_mutex_unlock(&lock), "unlock");
      // Do not hold the mutex across a device wait. Share one hardware sample
      // across the two sessions so CI can compare both reads against the IRQ.
      if (reads == 1) {
        recover();
        seconds = sample(m.deadline);
        if (!warm.capture(self())) Bench::fail("service fault baseline");
      }
      return int(seconds);
    }, [&](int value) { return c.reply(unsigned(value), end()); });
    check(rc, "reply");
  }
  if (!done.capture(self())) Bench::fail("service fault counter");
  auto faults = done.pager_faults - warm.pager_faults;
  if (faults) Bench::fail("steady service faults", faults);
  Bench::join(thread);
  printf("RT_SERVICE_MEMORY PASS initial=%u steady=%u\n", warm.pager_faults, faults);
  report(t1, 1);
  check(pthread_mutex_destroy(&lock), "destroy");
  check(pthread_mutex_destroy(&repair), "destroy recovered");
  check(pthread_mutex_destroy(&discard), "destroy discarded");
  check(unbind_pthread(), "unbind");
  if (sessions.peak() != 2 || sessions.active() || reads != 2) Bench::fail("session pool");
  puts("RT_DEVICE PASS requests=6 peak=2 active=0 pi=15-80-10 timedout=1");
}

// Each reader process has a private policy gate. dup() shares the session
// until the last descriptor is closed, just like other VFS file descriptions.
class Clock_file final : public Devfs::Device_file
{
  Client client{gate("policy")};
  unsigned token = 0;

public:
  static int create(int flags, cxx::Ref_ptr<L4Re::Vfs::File> *out)
  {
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC)) return -EROFS;
    auto file = cxx::make_ref_obj<Clock_file>();
    if (!file) return -ENOMEM;
    unsigned id = 0;
    int rc = file->client.send(command(Io::Open), id, end());
    if (rc) return -rc;
    if (int(id) < 0) return int(id);
    if (!id || id > 0xffffff) return -EPROTO;
    file->token = id;
    *out = file;
    return 0;
  }

  int get_status_flags() const noexcept override { return O_RDONLY; }

  ssize_t readv(iovec const *iov, int count) noexcept override
  {
    unsigned data = 0;
    size_t need = sizeof(data);
    for (int i = 0; i < count && need; ++i)
      need = iov[i].iov_len < need ? need - iov[i].iov_len : 0;
    if (need == sizeof(data)) return 0;
    if (need) return -EINVAL;
    int rc = client.send(command(Io::Read, token), data, end());
    if (rc) return -rc;
    if (int(data) < 0) return int(data);
    size_t copied = 0;
    for (int i = 0; i < count && copied < sizeof(data); ++i) {
      auto n = iov[i].iov_len;
      if (n > sizeof(data) - copied) n = sizeof(data) - copied;
      if (n) memcpy(iov[i].iov_base, reinterpret_cast<char *>(&data) + copied, n);
      copied += n;
    }
    return copied;
  }

  ssize_t writev(iovec const *, int) noexcept override { return -EROFS; }

  ~Clock_file() noexcept override
  {
    if (!token) return;
    unsigned result = 0;
    check(client.send(command(Io::Close, token), result, end()), "session close");
    check(int(result), "session release");
  }
};

void reader(bool high)
{
  check(Devfs::init(), "mount devfs");
  check(Devfs::register_factory("rtclock", Clock_file::create), "clock factory");
  if (open("/dev/rtclock", O_WRONLY) != -1 || errno != EROFS) Bench::fail("read only");
  if (high) {
    auto t = l4_timeout_from_us(4000000);
    auto tag = l4_ipc_call(gate("start"), l4_utcb(), l4_msgtag(0, 0, 0, 0), l4_timeout(t, t));
    if (l4_msgtag_has_error(tag)) Bench::fail("start synchronization");
  }
  unsigned data = 0;
  auto until = end();
  int fd;
  while ((fd = open("/dev/rtclock", O_RDONLY)) < 0 && errno == EAGAIN && now_us() < until)
    Bench::sleep_until_us(now_us() + 1000);
  if (fd < 0) Bench::fail("open", errno);
  int alias = dup(fd);
  if (alias < 0 || close(fd)) Bench::fail("dup", errno);
  if (read(alias, &data, sizeof(data)) != sizeof(data)) Bench::fail("read", errno);
  if (data >= 86400) Bench::fail("value", data);
  check(close(alias), "close");
  printf("RT_READER PASS priority=%u seconds=%u\n", high ? 80u : 15u, data);
}

void receive_at_65(Client const &server, unsigned expected)
{
  Message m{};
  check(server.receive(m, end()), "pool receive");
  Kernel_budget k{};
  if (m.data != expected || !k.capture(self()) || k.priority != 65)
    Bench::fail("pool priority or payload", m.data);
}

std::atomic<bool> registered{false};

void *first_worker(void *)
{
  Client first(gate("first"));
  check(first.join(self(), end()), "first admission");
  registered = true;
  receive_at_65(first, 41);
  check(first.lock(3, end()), "lost owner");
  // An outstanding request still donates priority while this worker owns
  // the lock. Neither the donation nor the lock may renew the CPU grant.
  Kernel_budget k{};
  auto limit = now_us() + 150000;
  do {
    auto next = now_us() + 500;
    while (now_us() < next) {}
    if (!k.capture(self()) || k.grant != 9600 || k.grants != 1)
      Bench::fail("donation changed grant");
    if (now_us() > limit) Bench::fail("budget bypass");
  } while (k.priority != 1);
  if (k.stops != 1 || k.used < k.grant || status(first).priority != 1)
    Bench::fail("inherited priority bypass");
  // The participant scheduler caps the requested priority at one. Even a
  // correctly encoded grant from this path must leave the balance intact.
  auto p = l4_sched_param(65, 0xb7142580u);
  p.affinity = l4_sched_cpu_set(1, 0, 1);
  auto thread = L4::Cap<L4::Thread>(self());
  check(l4_error(L4Re::Env::env()->scheduler()->run_thread(thread, p)), "scheduler ceiling");
  if (!k.capture(self()) || k.grants != 1 || k.used < k.grant || k.priority != 1)
    Bench::fail("unauthorized grant");
  // No reply, retire, TLS destructor or other signal to rtmgr. Joining
  // this pthread destroys the L4 thread and revokes the manager's mapping.
  return nullptr;
}

void *caller(void *)
{
  Client c(gate("caller"));
  check(c.join(self(), end()), "caller admission");
  unsigned answer = 0;
  auto start = now_us();
  int rc = c.send(41, answer, end());
  if (rc != ECONNRESET) Bench::fail("lost request", rc);
  auto delay = now_us() - start;
  check(c.send(42, answer, end()), "replacement call");
  if (answer != 43) Bench::fail("stale reply", answer);
  check(c.retire(end()), "caller exit");
  printf("RT_POOL PASS priority=65 depleted=1 reset=1 replay=0 poisoned=1 request_us=%llu\n",
         (unsigned long long)delay);
  return nullptr;
}

void pool(Client const &backup)
{
  auto worker = Bench::start(first_worker, nullptr);
  auto until = end();
  while (!registered) {
    if (now_us() >= until) Bench::fail("first worker startup");
    Bench::sleep_until_us(now_us() + 500);
  }
  check(backup.join(self(), end()), "backup admission");
  auto client = Bench::start(caller, nullptr);
  Bench::join(worker);
  receive_at_65(backup, 42);
  if (backup.try_lock(3, end()) != ENOTRECOVERABLE) Bench::fail("unsafe handoff");
  check(backup.reply(43, end()), "replacement reply");
  Bench::join(client);
}

void burn(Client const &c)
{
  prefault();
  Trace before{}, after{};
  Kernel_budget raw{};
  if (!raw.capture(self()) || raw.grant != 4600) Bench::fail("initial kernel grant");
  if (!before.capture(self())) Bench::fail("fault counter start");
  // No rtmgr calls or voluntary checkpoints. Exercise switch-out/in first,
  // then spin through multiple periods, reading only the kernel counters.
  unsigned low = 0;
  auto start = now_us();
  for (unsigned i = 0; i < 4; ++i) {
    auto next = now_us() + 500;
    while (now_us() < next) {}
    Bench::sleep_until_us(now_us() + 500);
  }
  while (now_us() - start < 500000) {
    auto next = now_us() + 10000;
    while (now_us() < next) {}
    if (!raw.capture(self()) || raw.grant != 4600) Bench::fail("kernel accounting");
    if (raw.priority == 1) {
      if (raw.used < raw.grant) Bench::fail("premature demotion");
      ++low;
    } else if (raw.priority != 50) Bench::fail("unexpected burn priority");
  }
  if (!after.capture(self())) Bench::fail("fault counter end");
  unsigned faults = after.pager_faults - before.pager_faults;
  if (faults) Bench::fail("steady pager faults", faults);
  printf("RT_MEMORY PASS initial=%u steady=%u\n", before.pager_faults, faults);
  auto info = status(c);
  if (!info.background_us || info.throttles < raw.stops || !info.renewals ||
      info.foreground_peak_us < raw.peak || !low || !raw.interrupts)
    Bench::fail("kernel budget enforcement");
  printf("RT_KERNEL_BUDGET PASS limit_us=5000 reserve_us=400 grant_us=%u peak_us=%u "
         "stops=%u irq=%u grants=%u low=%u background_us=%llu\n",
         raw.grant, raw.peak, raw.stops, raw.interrupts, raw.grants, low,
         (unsigned long long)info.background_us);
}
}

int main(int argc, char **argv)
{
  if (argc != 2) Bench::fail("role");
  auto role = argv[1];
  if (!strcmp(role, "sched")) { test_scheduling(); return 0; }
  Client c(gate("policy"));
  if (!strcmp(role, "device")) device(c);
  else if (!strcmp(role, "pool")) pool(c);
  else {
    check(c.join(self(), end()), "client admission");
    if (!strcmp(role, "burn")) burn(c);
    else reader(!strcmp(role, "high"));
  }
  check(c.retire(end()), "exit");
  return 0;
}
