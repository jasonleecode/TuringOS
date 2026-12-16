// Drop the entire client process while its main thread is waiting for Read.
#include "../../bench_runtime.h"
#include <l4/turingos/rt_policy.h>
#include <l4/turingos/rt_resource.h>

namespace {
void *leave(void *)
{
  Bench::sleep_until_us(Rt::now_us() + 80000);
  puts("RT_PROBE exiting without Close");
  fflush(stdout);
  _exit(0);
}
}

int main()
{
  Rt::Client client(L4Re::Env::env()->get_cap<void>("probe").cap());
  auto deadline = Rt::now_us() + 2000000;
  if (client.join(pthread_l4_cap(pthread_self()), deadline)) Bench::fail("probe register");
  unsigned token = 0;
  do {
    int rc = client.send(Rt::command(Rt::Io::Open), token, deadline);
    if (!rc) break;
    if (rc != EAGAIN || Rt::now_us() >= deadline) Bench::fail("probe open", rc);
    Bench::sleep_until_us(Rt::now_us() + 10000);
  } while (true);
  if (!token || token > 0xffffff) Bench::fail("probe token");
  Bench::start(leave, nullptr);
  unsigned answer = 0;
  int rc = client.send(Rt::command(Rt::Io::Read, token), answer, Rt::now_us() + 1000000);
  Bench::fail("probe returned before process exit", rc);
}
