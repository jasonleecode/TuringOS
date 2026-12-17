#include <l4/turingos/rt_sched.h>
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

void test_handoff();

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

void capture(Trace &t, Client const &client, unsigned cpu, unsigned priority)
{
  // Cross-CPU accounting can overwrite all eight records before a
  // reply. Check the call counter across the real round trip, and keep
  // the short trace for the resume CPU and inherited priority.
  if (!t.capture(self())) Bench::fail("initial trace");
  auto calls = t.calls;
  if (status(client).priority != priority) Bench::fail("trace priority", cpu);
  Bench::sleep_until_us(now_us() + 500);
  if (!t.capture(self()) || calls == t.calls) Bench::fail("IPC trace", cpu);
  bool resumed = false, switched = false;
  for (unsigned i = 0; i < t.count; ++i) {
    auto const &e = t.events[i];
    if (e.kind == Trace::In && e.cpu == cpu && e.priority == priority) resumed = true;
    if (e.kind == Trace::Out) switched = true;
  }
  if (!resumed || !switched) Bench::fail("trace events", cpu);
}

void report(Trace const &t, unsigned cpu)
{
  printf("RT_TRACE PASS cpu=%u priority=80 records=%u overwritten=%u\n",
         cpu, t.count, t.overwritten_since(0));
}

void check_resume(Trace &t, unsigned cpu)
{
  if (!t.capture(self())) Bench::fail("resume trace");
  for (unsigned i = t.count; i; --i) {
    auto const &e = t.events[i-1];
    if (e.kind != Trace::In) continue;
    if (e.cpu != cpu || e.priority != 65)
      Bench::fail("wrong migration target", e.cpu * 1000 + e.priority);
    return;
  }
  Bench::fail("missing resume");
}

void prefault()
{
  volatile unsigned char stack[8192];
  for (unsigned i = 0; i < sizeof(stack); i += 1024) stack[i] = 0;
  (void)stack[0];
}

timespec deadline_ms(unsigned ms)
{
  timespec t;
  check(clock_gettime(CLOCK_REALTIME, &t), "clock");
  t.tv_nsec += ms * 1000000L;
  t.tv_sec += t.tv_nsec / 1000000000L;
  t.tv_nsec %= 1000000000L;
  return t;
}

// A separate private endpoint reproduces a stopped manager without adding
// a fault injection operation to the real scheduling authority.
std::atomic<unsigned> stall_phase{0};

void *stalled_receiver(void *)
{
  check(l4_error(l4_rcv_ep_bind_thread(gate("receiver"), self(), 4)), "stall bind");
  stall_phase = 1;
  l4_umword_t label;
  auto t = l4_timeout_from_us(1000000);
  auto tag = l4_ipc_wait(l4_utcb(), &label, l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || label != 4) Bench::fail("stall request");
  stall_phase = 2;
  Bench::sleep_until_us(now_us() + 100000);
  tag = l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(Protocol, 0, 0, 0),
                     L4_IPC_BOTH_TIMEOUT_0);
  if (!l4_msgtag_has_error(tag)) Bench::fail("late reply accepted");
  return nullptr;
}

void test_stalled_manager()
{
  auto worker = Bench::start(stalled_receiver, nullptr);
  auto until = end();
  while (!stall_phase) {
    if (now_us() > until) Bench::fail("stall startup");
    Bench::sleep_until_us(now_us() + 500);
  }
  check(init_robust(&lock), "stall mutex");
  check(bind_pthread(gate("stall")), "stall binding");
  auto limit = deadline_ms(10);
  auto start = now_us();
  int rc = pthread_mutex_timedlock(&lock, &limit);
  if (rc != ETIMEDOUT || stall_phase != 2) Bench::fail("stalled reply", rc);
  limit = deadline_ms(10);
  if (pthread_mutex_timedlock(&lock, &limit) != ETIMEDOUT)
    Bench::fail("stalled send");
  if (pthread_mutex_trylock(&lock) != EBUSY) Bench::fail("stalled trylock");
  auto duration = now_us() - start;
  if (duration >= 80000) Bench::fail("stall deadline", duration);
  check(unbind_pthread(), "stall unbind");
  check(pthread_mutex_destroy(&lock), "stall cleanup");
  Bench::join(worker);
  printf("RT_STALL PASS send=1 reply=1 try=1 elapsed_us=%llu\n", (unsigned long long)duration);
}

unsigned sample(Message const &m, Time &ack)
{
  auto u = l4_utcb();
  auto t = l4_timeout_abs_u(m.deadline, 2, u);
  auto mr = l4_utcb_mr_u(u)->mr;
  mr[0] = uint32_t(m.request);
  mr[1] = uint32_t(m.request >> 32);
  auto tag = l4_ipc_call(gate("sample"), u, l4_msgtag(1, 2, 0, 0), l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || tag.label() != 2 || tag.words() != 5 || tag.items()
      || (uint32_t(mr[1]) | (Time(mr[2]) << 32)) != m.request)
    Bench::fail("sample IPC");
  ack = uint32_t(mr[3]) | (Time(mr[4]) << 32);
  return mr[0];
}

std::atomic<unsigned> owner_refill_us{0};

void *owner(void *)
{
  prefault();
  Client c(gate("owner"));
  check(c.join(self(), end()), "owner admission");
  check(bind_pthread(gate("owner"), c.instance()), "owner binding");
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
  capture(t0, c, 0, 80);
  // Deplete the actual holder while the RTC request is blocked on it.
  Kernel_budget k{};
  do {
    if (now_us() > limit || !k.capture(self())) Bench::fail("owner depletion");
  } while (k.priority == 80);
  if (k.priority != 1 || k.used < k.grant || !k.stops) Bench::fail("owner ceiling");
  auto depleted = now_us();
  auto grants = k.grants;
  do {
    Bench::sleep_until_us(now_us() + 500);
    if (now_us() > limit || !k.capture(self())) Bench::fail("owner refill");
  } while (k.priority == 1);
  if (k.priority != 80 || k.grants <= grants) Bench::fail("owner donation after refill");
  owner_refill_us = now_us() - depleted;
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
  // Probe immediately after the confirmed release, before waiting on the
  // RTC. No other thread can own this mutex at this point.
  timespec expired{};
  check(pthread_mutex_timedlock(&repair, &expired), "expired available");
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
  check(bind_pthread(gate("policy"), c.instance()), "service binding");
  timespec expired{};
  if (pthread_mutex_timedlock(&lock, &expired) != ETIMEDOUT) Bench::fail("expired busy");
  unsigned reads = 0, seconds = 0;
  Time request = 0, queued = 0, received = 0, lock_start = 0, acquired = 0;
  Time submitted = 0, ack = 0, replied = 0;
  for (unsigned n = 0; n < 6; ++n) {
    Message m{};
    check(c.receive(m, end()), "receive");
    auto delivered = now_us();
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
        lock_start = now_us();
      }
      check(pthread_mutex_lock(&lock), "read mutex");
      if (!reads++) {
        acquired = now_us();
        request = m.request;
        queued = m.queued_us;
        received = delivered;
        if (status(c).priority != 80) Bench::fail("busy service donation");
        capture(t1, c, 1, 80);
      }
      check(pthread_mutex_unlock(&lock), "unlock");
      // Do not hold the mutex across a device wait. Share one hardware sample
      // across the two sessions so CI can compare both reads against the IRQ.
      if (reads == 1) {
        recover();
        submitted = now_us();
        seconds = sample(m, ack);
        if (!warm.capture(self())) Bench::fail("service fault baseline");
      }
      return int(seconds);
    }, [&](int value) { return c.reply(unsigned(value), end()); });
    check(rc, "reply");
    if (request && !replied) replied = now_us();
  }
  if (!done.capture(self())) Bench::fail("service fault counter");
  auto faults = done.pager_faults - warm.pager_faults;
  if (faults) Bench::fail("steady service faults", faults);
  Bench::join(thread);
  if (!request || received > lock_start || lock_start > acquired ||
      acquired > submitted || submitted > ack || ack > replied)
    Bench::fail("RTC request timeline");
  printf("RT_IO_CHAIN PASS id=%llu queue_us=%llu lock_us=%llu irq_us=%llu "
         "reply_us=%llu service_us=%llu\n", (unsigned long long)request,
         (unsigned long long)queued, (unsigned long long)(acquired - lock_start),
         (unsigned long long)(ack - submitted), (unsigned long long)(replied - ack),
         (unsigned long long)(replied - received));
  printf("RT_SERVICE_MEMORY PASS initial=%u steady=%u\n", warm.pager_faults, faults);
  report(t1, 1);
  check(pthread_mutex_destroy(&lock), "destroy");
  check(pthread_mutex_destroy(&repair), "destroy recovered");
  check(pthread_mutex_destroy(&discard), "destroy discarded");
  check(unbind_pthread(), "unbind");
  if (sessions.peak() != 2 || sessions.active() || reads != 2) Bench::fail("session pool");
  auto renewals = status(c).renewals;
  if (!renewals || !owner_refill_us) Bench::fail("missing service refill");
  printf("RT_IO_BUDGET PASS id=%llu owner_wait_us=%u renewals=%u\n",
         (unsigned long long)request, owner_refill_us.load(), renewals);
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
  if (!high) {
    auto charged = status(Client(gate("policy"))).served_us;
    if (!charged) Bench::fail("service attribution");
    printf("RT_PAYER PASS priority=15 service_cpu_us=%llu\n", (unsigned long long)charged);
  }
  printf("RT_READER PASS priority=%u seconds=%u\n", high ? 80u : 15u, data);
}

Message receive_at_65(Client const &server, unsigned expected)
{
  Message m{};
  check(server.receive(m, end()), "pool receive");
  Kernel_budget k{};
  if (m.data != expected || !k.capture(self()) || k.priority != 65)
    Bench::fail("pool priority or payload", m.data);
  return m;
}

std::atomic<bool> registered{false};
constexpr unsigned Owner_limit = 10000, Owner_reserve = 1000;
constexpr unsigned Owner_grant = Owner_limit - Owner_reserve;
struct Chain {
  Time id, queued, lock, depleted, refill, held, trace_read_ns;
  unsigned used, overwritten;
} chain{};
std::atomic<bool> recorded{false};

void *first_worker(void *)
{
  Client first(gate("first"));
  check(first.join(self(), end()), "first admission");
  registered = true;
  auto m = receive_at_65(first, 40);
  Trace begin{}, moved{};
  auto trace_start = Bench::now_ns();
  if (!begin.capture(self())) Bench::fail("chain trace");
  auto trace_read_ns = Bench::now_ns() - trace_start;
  auto start = now_us();
  check(first.lock(3, m.deadline), "budget owner");
  auto acquired = now_us();
  Kernel_budget before{}, k{};
  // The real receive and lock RPC already consume CPU. Migrate while
  // boosted and inspect the first return, before any extra sleep or burn
  // can deplete the remaining grant and replace the resume record.
  if (!before.capture(self()) || !before.used || before.priority != 65)
    Bench::fail("migration baseline", before.used);
  check(first.migrate(0, m.deadline), "migrate charged owner");
  check_resume(moved, 0);
  if (!k.capture(self()) || k.used < before.used || k.grants != before.grants)
    Bench::fail("migration credit");
  // An outstanding request still donates priority while this worker owns
  // the lock. Neither the donation nor the lock may renew the CPU grant.
  auto limit = now_us() + 150000;
  do {
    auto next = now_us() + 500;
    while (now_us() < next) {}
    if (!k.capture(self()) || k.grant != Owner_grant || k.grants != 1)
      Bench::fail("donation changed grant");
    if (now_us() > limit) Bench::fail("budget bypass");
  } while (k.priority != 1);
  auto depleted = now_us();
  if (k.stops != 1 || k.used < k.grant || status(first).priority != 1)
    Bench::fail("inherited priority bypass");
  if (k.used > Owner_limit) Bench::fail("lock owner CPU overrun", k.used);
  if (schedule_v1(self(), 0, 65, 2000, Owner_grant) != -L4_EPERM)
    Bench::fail("scheduler ceiling");
  if (!k.capture(self()) || k.grants != 1 || k.used < k.grant || k.priority != 1)
    Bench::fail("unauthorized grant");
  unsigned used = k.used;
  check(first.migrate(1, m.deadline), "migrate depleted owner");
  if (!k.capture(self()) || k.priority != 1 || k.grants != 1 || k.used != used)
    Bench::fail("depleted migration");
  // The owner deliberately waits for replenishment before releasing.
  do {
    if (now_us() > start + 400000) Bench::fail("missing kernel refill");
    Bench::sleep_until_us(now_us() + 1000);
    if (!k.capture(self())) Bench::fail("refill counter");
  } while (k.priority == 1);
  auto restored = now_us();
  if (k.priority != 65 || k.grants != 2) Bench::fail("refill donation");
  Trace finish{};
  Bench::sleep_until_us(now_us() + 400);
  check_resume(finish, 1);
  check(first.unlock(3, m.deadline), "release budget owner");
  chain = {m.request, m.queued_us, acquired - start, depleted - acquired,
           restored - depleted, now_us() - acquired, trace_read_ns, used,
           finish.overwritten_since(begin.sequence)};
  recorded = true;
  check(first.reply(41, m.deadline), "budget reply");
  receive_at_65(first, 41);
  check(first.lock(3, end()), "lost owner");
  // No reply, retire, TLS destructor or other signal to rtmgr. Joining
  // this pthread destroys the L4 thread and revokes the manager's mapping.
  return nullptr;
}

void *caller(void *)
{
  Client c(gate("caller"));
  check(c.join(self(), end()), "caller admission");
  if (c.migrate(1, end()) != EPERM) Bench::fail("unauthorized migration");
  unsigned answer = 0;
  auto start = now_us();
  check(c.send(40, answer, end()), "budget call");
  auto total = now_us() - start;
  if (answer != 41 || !recorded || !chain.id || !chain.refill ||
      total < chain.queued + chain.lock + chain.held) Bench::fail("chain timing");
  printf("RT_CHAIN PASS id=%llu cpus=1-0-1 queue_us=%llu lock_us=%llu to_low_us=%llu "
         "refill_us=%llu held_us=%llu total_us=%llu charged_us=%u overwritten=%u trace_read_ns=%llu\n",
         (unsigned long long)chain.id, (unsigned long long)chain.queued,
         (unsigned long long)chain.lock, (unsigned long long)chain.depleted,
         (unsigned long long)chain.refill, (unsigned long long)chain.held,
         (unsigned long long)total, chain.used, chain.overwritten,
         (unsigned long long)chain.trace_read_ns);
  start = now_us();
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
  if (!raw.capture(self()) || raw.grant != 3000) Bench::fail("initial kernel grant");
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
    if (!raw.capture(self()) || raw.grant != 3000) Bench::fail("kernel accounting");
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
  printf("RT_KERNEL_BUDGET PASS limit_us=5000 reserve_us=2000 grant_us=%u peak_us=%u "
         "stops=%u irq=%u grants=%u low=%u background_us=%llu\n",
         raw.grant, raw.peak, raw.stops, raw.interrupts, raw.grants, low,
         (unsigned long long)info.background_us);
}
}

int main(int argc, char **argv)
{
  if (argc != 2) Bench::fail("role");
  auto role = argv[1];
  if (!strcmp(role, "handoff")) { test_handoff(); return 0; }
  if (!strcmp(role, "sched")) { test_scheduling(); test_stalled_manager(); return 0; }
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
