#pragma once
#include <stdint.h>

// One producer under lwIP's core lock. The device can return IDs out of order.
// This driver targets coherent DMA (virt). Order normal memory against MMIO.
inline void dma_barrier()
{
#if defined(__arm__) || defined(__aarch64__)
  asm volatile("dmb sy" ::: "memory");
#else
  __sync_synchronize();
#endif
}

template<unsigned N> class Tx_ring
{
  static_assert(N && N <= 32768 && !(N & (N - 1)), "split ring size");
  uint16_t posted = 0, reaped = 0;
  bool owned[N] = {};
  bool failed = false;

public:
  enum Result { Ok, Full, Fault, Bad_packet };

  template<typename Queue, typename Buffers, typename Fill>
  Result enqueue(Queue &q, Buffers &buffers, uint64_t base, unsigned len, Fill fill)
  {
    if (failed) return Fault;
    if (len > sizeof buffers[0]) return Bad_packet;
    auto const &used = q.used;
    uint16_t end = used.idx; // device-written volatile field, sampled once
    dma_barrier();
    unsigned pending = uint16_t(posted - reaped);
    if (uint16_t(end - reaped) > pending) {
      failed = true;
      return Fault;
    }
    while (reaped != end) {
      unsigned id = used.ring[reaped % N].id;
      if (id >= N || !owned[id]) {
        failed = true;
        return Fault;
      }
      owned[id] = false;
      ++reaped;
    }

    unsigned id = 0;
    while (id < N && owned[id]) ++id;
    if (id == N) return Full;
    if (!fill(buffers[id])) return Bad_packet;
    owned[id] = true;
    q.desc[id].addr = base + id * sizeof buffers[0];
    q.desc[id].len = len;
    q.desc[id].flags = q.desc[id].next = 0;
    q.avail.ring[posted % N] = id;
    dma_barrier();
    q.avail.idx = ++posted;
    dma_barrier();
    return Ok;
  }
};
