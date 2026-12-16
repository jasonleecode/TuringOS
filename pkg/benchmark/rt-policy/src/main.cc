// All five clients run on CPU 0. No application-supplied priority in the ABI.
#include "../../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <l4/sys/rcv_endpoint.h>
#include <cstring>
#include "irq.h"

namespace {
using Rt::now_us;
using Rt::Time;

void check(int error, char const *operation)
{
  if (error) Bench::fail(operation, error);
}

Time deadline() { return now_us() + 1500000; }

Rt::Status_info status(Rt::Client const &client)
{
  Rt::Status_info info;
  check(client.status(info, deadline()), "policy status");
  return info;
}

// The ordinary application protocol carries its absolute lock deadline.
int call(char const *name, Time end)
{
  auto gate = L4Re::Env::env()->get_cap<void>(name);
  auto u = l4_utcb();
  auto mr = l4_utcb_mr_u(u)->mr;
  mr[0] = uint32_t(end);
  mr[1] = uint32_t(end >> 32);
  auto t = l4_timeout_abs_u(end, 2, u);
  auto tag = l4_ipc_call(gate.cap(), u, l4_msgtag(1, 2, 0, 0), l4_timeout(t, t));
  if (l4_msgtag_has_error(tag)) return l4_ipc_error(tag, u);
  return tag.label() == 2 && now_us() < end ? 0 : EPROTO;
}

Time receive()
{
  auto u = l4_utcb();
  l4_umword_t label;
  auto t = l4_timeout_from_us(5000000);
  auto tag = l4_ipc_wait(u, &label, l4_timeout(t, t));
  if (l4_msgtag_has_error(tag) || label != 4 || tag.label() != 1 || tag.words() != 2)
    Bench::fail("request", l4_ipc_error(tag, u));
  auto mr = l4_utcb_mr_u(u)->mr;
  return mr[0] | (Time(mr[1]) << 32);
}

void reply()
{
  auto tag = l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(2, 0, 0, 0),
                          L4_IPC_BOTH_TIMEOUT_0);
  if (l4_msgtag_has_error(tag)) Bench::fail("reply");
}

void owner(Rt::Client const &client)
{
  check(client.lock(0, deadline()), "owner lock");
  receive();
  reply();
  receive();
  if (status(client).priority != 10) Bench::fail("timeout revocation");
  reply();
  Time end = deadline();
  while (status(client).priority != 80) {
    if (now_us() > end) Bench::fail("transitive boost");
    Bench::sleep_until_us(now_us() + 1000);
  }
  check(client.unlock(0, deadline()), "handoff");
  if (status(client).priority != 10) Bench::fail("owner restore");
  puts("RT_MUTEX PASS timeout=1 inherited=80 restored=10");
}

void worker(Rt::Client const &client)
{
  receive();
  reply();
  Time end = receive();
  if (status(client).priority != 80) Bench::fail("server boost");
  check(client.lock(0, end), "worker lock");
  check(client.unlock(0, end), "worker unlock");
  reply();
  receive();
  if (status(client).priority != 20) Bench::fail("worker restore");
  reply();
}

void high(Rt::Client const &client)
{
  check(call("worker", deadline()), "worker ready");
  check(call("owner", deadline()), "owner ready");
  if (client.lock(0, now_us() + 20000) != ETIMEDOUT) Bench::fail("lock timeout");
  check(call("owner", deadline()), "owner check");
  check(call("medium", deadline()), "start competing load");
  Bench::sleep_until_us(now_us() + 10000);
  // The medium-priority thread is runnable longer than the entire RPC deadline.
  Time start = now_us();
  check(client.invoke_until(start + 200000, [](Time end) {
    return call("worker", end);
  }), "nested IPC");
  unsigned elapsed = now_us() - start;
  check(call("worker", deadline()), "server check");
  printf("RT_IPC PASS cpu=0 chain=80-20-10 restored=20 rpc_us=%u\n", elapsed);
  check(call("burn", deadline()), "start budget test");
}

void load(Rt::Client const &client, bool budgeted)
{
  if (client.lock(0, deadline()) != EPERM) Bench::fail("lock rights");
  receive();
  reply();
  Time end = now_us() + (budgeted ? 2500000 : 400000);
  unsigned resumed = 0;
  while (now_us() < end) {
    if (!budgeted) continue;
    auto info = status(client);
    if (info.priority == 1 && info.throttles) {
      check(client.checkpoint(deadline()), "budget wait");
      auto after = status(client);
      if (after.priority != 50 || after.renewals <= info.renewals)
        Bench::fail("budget renewal");
      ++resumed;
    }
    Time spin = now_us() + 1000;
    while (now_us() < spin) {}
  }
  if (!budgeted) {
    puts("RT_MEDIUM DONE");
    return;
  }
  auto info = status(client);
  if (!resumed || info.peak_us < 10000) Bench::fail("budget enforcement");
  printf("RT_BUDGET PASS throttles=%u renewals=%u resumed=%u peak_us=%llu\n",
         info.throttles, info.renewals, resumed, (unsigned long long)info.peak_us);
}
}

int main(int argc, char **argv)
{
  if (argc != 2) Bench::fail("role");
  auto role = argv[1];
  if (!strcmp(role, "irq0")) { test_irq(0); return 0; }
  if (!strcmp(role, "isolated")) {
    auto env = L4Re::Env::env();
    auto outside = l4_sched_param(1);
    outside.affinity = l4_sched_cpu_set(0, 0, 1);
    if (Bench::online_cpus() != 2 || env->get_cap<void>("vbus").is_valid()
        || l4_error(env->scheduler()->run_thread(env->main_thread(), outside)) != -L4_EINVAL)
      Bench::fail("load isolation");
    Bench::schedule(pthread_self(), 1, 1);
    auto until = now_us() + 4000000;
    volatile unsigned work = 0;
    do {
      for (unsigned i = 0; i < 1024; ++i) work = work * 33 + i;
    } while (now_us() < until);
    puts("RT_ISOLATED PASS cpu=1 denied=1");
    return 0;
  }
  if (!strcmp(role, "irq")) { test_irq(); return 0; }
  if (Bench::online_cpus() != 1) Bench::fail("shared CPU domain");
  auto env = L4Re::Env::env();
  Rt::Client client(env->get_cap<void>("policy").cap());
  check(client.join(env->main_thread().cap(), deadline()), "registration");
  if (strcmp(role, "high"))
    check(l4_error(l4_rcv_ep_bind_thread(env->get_cap<void>("request").cap(),
                                        env->main_thread().cap(), 4)), "gate");
  if (!strcmp(role, "owner")) owner(client);
  else if (!strcmp(role, "high")) high(client);
  else if (!strcmp(role, "worker")) worker(client);
  else if (!strcmp(role, "medium")) load(client, false);
  else if (!strcmp(role, "burn")) load(client, true);
  else Bench::fail("role");
  check(client.retire(deadline()), "retire");
  return 0;
}
