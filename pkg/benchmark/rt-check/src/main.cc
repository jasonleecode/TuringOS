#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../bench_runtime.h"
#include <sys/mman.h>
#include <l4/turingos/rt_sched.h>
#include <time.h>
#include <stdint.h>
#include <initializer_list>

namespace {
pthread_mutex_t mutex;
unsigned attempts;

void check(int error)
{
  if (error) Bench::fail("mutex operation", error);
}

void *acquire(void *)
{
  timespec deadline;
  check(clock_gettime(CLOCK_REALTIME, &deadline));
  ++deadline.tv_sec;
  check(pthread_mutex_timedlock(&mutex, &deadline));
  check(pthread_mutex_unlock(&mutex));
  return nullptr;
}

void *waiter(void *)
{
  // The owner joins us while holding the mutex. An unbounded fallback
  // deadlocks this test and is caught by the host watchdog.
  for (unsigned i = 0; i < attempts; ++i) {
    timespec deadline;
    check(clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_nsec += 2000000;
    if (deadline.tv_nsec >= 1000000000) {
      ++deadline.tv_sec;
      deadline.tv_nsec -= 1000000000;
    }
    int rc = pthread_mutex_timedlock(&mutex, &deadline);
    if (rc != (i < 128 ? ETIMEDOUT : EAGAIN))
      Bench::fail("timed wait result", rc);
    timespec now;
    check(clock_gettime(CLOCK_REALTIME, &now));
    if (rc == ETIMEDOUT && (now.tv_sec < deadline.tv_sec ||
        (now.tv_sec == deadline.tv_sec && now.tv_nsec < deadline.tv_nsec)))
      Bench::fail("early timeout");
  }
  return nullptr;
}
}

int main()
{
  if (Rt::schedule_v1(pthread_l4_cap(pthread_self()), 0, 20, 2000, 1000) != -L4_ENOSYS)
    Bench::fail("RT ABI on ordinary kernel");
  puts("RT_ABI PASS ordinary=unsupported");
  // Model the nonzero realtime offset that a machine with an RTC supplies.
  timespec wall;
  check(clock_gettime(CLOCK_REALTIME, &wall));
  wall.tv_sec += 30;
  check(clock_settime(CLOCK_REALTIME, &wall));
  for (int kind : {PTHREAD_MUTEX_NORMAL, PTHREAD_MUTEX_ADAPTIVE_NP,
                   PTHREAD_MUTEX_RECURSIVE, PTHREAD_MUTEX_ERRORCHECK}) {
    pthread_mutexattr_t attr;
    check(pthread_mutexattr_init(&attr));
    check(pthread_mutexattr_settype(&attr, kind));
    check(pthread_mutex_init(&mutex, &attr));
    check(pthread_mutexattr_destroy(&attr));
    timespec past{};
    check(pthread_mutex_timedlock(&mutex, &past));
    if (kind == PTHREAD_MUTEX_RECURSIVE) {
      check(pthread_mutex_timedlock(&mutex, &past));
      check(pthread_mutex_unlock(&mutex));
    }
    if (kind == PTHREAD_MUTEX_ERRORCHECK &&
        pthread_mutex_timedlock(&mutex, &past) != EDEADLK)
      Bench::fail("self deadlock");
    attempts = kind == PTHREAD_MUTEX_NORMAL ? 130 : 1;
    Bench::join(Bench::start(waiter, nullptr));
    check(pthread_mutex_unlock(&mutex));
    check(pthread_mutex_lock(&mutex));
    pthread_t successor = Bench::start(acquire, nullptr);
    Bench::sleep_until_us(Bench::now_ns() / 1000 + 10000);
    check(pthread_mutex_unlock(&mutex));
    Bench::join(successor);
    check(pthread_mutex_destroy(&mutex));
  }
  if (mlockall(0) != -1 || errno != EINVAL ||
      mlock(reinterpret_cast<void *>(~uintptr_t(1)), 8) != -1 || errno != EINVAL)
    Bench::fail("invalid memory lock");
  if (mlock(&mutex, sizeof mutex) || munlock(&mutex, sizeof mutex))
    Bench::fail("range memory lock", errno);
  if (mlockall(MCL_CURRENT | MCL_FUTURE)) Bench::fail("eager memory", errno);
  auto p = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) Bench::fail("future mapping", errno);
  static_cast<volatile char *>(p)[4096] = 9;
  if (munlockall() || munmap(p, 8192) || !mlock(p, 8192)) Bench::fail("unmapped lock");
  puts("RT_MLOCK PASS current=1 future=1 unmapped=denied");
  puts("RT_LOCK PASS types=4 exhausted=2");
  return 0;
}
