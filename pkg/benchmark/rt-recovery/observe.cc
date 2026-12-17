#include "observe.h"
#include "../bench_runtime.h"
#include <l4/turingos/rt_trace.h>
#include <l4/re/mem_alloc>

namespace {
l4_utcb_t *watched, *tracked;
uintptr_t phase_low = UINTPTR_MAX;
unsigned calls;
uintptr_t lowest = UINTPTR_MAX, frame_base;
unsigned entries;

bool measuring()
{
  auto thread = __atomic_load_n(&watched, __ATOMIC_RELAXED);
  return thread && thread == l4_utcb();
}

void account()
{
  if (measuring()) ++calls;
}

unsigned faults()
{
  Rt::Trace t{};
  if (!t.capture(pthread_l4_cap(pthread_self()))) Bench::fail("recovery fault counter");
  return t.pager_faults;
}
}

extern "C" {
// Only main.cc is instrumented. Do not touch memory below the active SP.
// This measurement excludes uninstrumented libraries and unsampled frames.
void __cyg_profile_func_enter(void *, void *);
void __cyg_profile_func_exit(void *, void *);
void __cyg_profile_func_enter(void *, void *)
{
  if (__atomic_load_n(&tracked, __ATOMIC_ACQUIRE) != l4_utcb()) return;
  uintptr_t sp;
  asm volatile("mov %0, sp" : "=r"(sp));
  if (sp < phase_low) phase_low = sp;
  if (!measuring()) return;
  if (sp < lowest) lowest = sp;
  ++entries;
}
void __cyg_profile_func_exit(void *, void *) {}
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t n, size_t m);
void *__wrap_realloc(void *p, size_t n);
void __wrap_free(void *p);
void *__wrap_malloc(size_t n) { account(); return __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t m) { account(); return __real_calloc(n, m); }
void *__wrap_realloc(void *p, size_t n) { account(); return __real_realloc(p, n); }
void __wrap_free(void *p) { account(); __real_free(p); }
}

void Recovery::origin(void *frame)
{
  frame_base = reinterpret_cast<uintptr_t>(frame);
  __atomic_store_n(&tracked, l4_utcb(), __ATOMIC_RELEASE);
}

void Recovery::stack(char const *name, char const *phase)
{
  if (frame_base <= phase_low) Bench::fail("stack interval");
  printf("RT_STACK thread=%s phase=%s depth=%lu\n", name, phase,
         (unsigned long)(frame_base - phase_low));
  phase_low = UINTPTR_MAX;
}

void Recovery::observe(char const *name, unsigned first, unsigned last)
{
  static unsigned n, baseline;
  ++n;
  if (n == first) {
    __atomic_store_n(&watched, l4_utcb(), __ATOMIC_RELAXED);
    // Exercise the real link-time interposition before measuring. An
    // uninstrumented image must not produce a misleading zero.
    auto *volatile allocate = &malloc;
    auto *volatile release = &free;
    void *p = allocate(16);
    if (!p) Bench::fail("heap probe");
    release(p);
    if (calls < 2) Bench::fail("heap interposition");
    baseline = faults();
    calls = 0;
    entries = 0;
    lowest = UINTPTR_MAX;
  } else if (n == last) {
    __atomic_store_n(&watched, nullptr, __ATOMIC_RELAXED);
    auto delta = faults() - baseline;
    if (!entries || frame_base <= lowest) Bench::fail("stack measurement");
    printf("RT_STEADY thread=%s samples=%u faults=%u heap_calls=%u stack_depth=%lu entries=%u\n",
           name, last - first, delta, calls, (unsigned long)(frame_base - lowest), entries);
    if (delta || calls) Bench::fail("steady state");
  }
}

void Recovery::memory(unsigned generation)
{
  L4Re::Mem_alloc::Stats s{};
  if (L4Re::Env::env()->mem_alloc()->info(s)) Bench::fail("driver allocator");
  printf("RT_DRIVER_MEMORY instance=%u used=%lu quota_used=%lu\n",
         generation, (unsigned long)s.mem_used, (unsigned long)s.quota_used);
}
