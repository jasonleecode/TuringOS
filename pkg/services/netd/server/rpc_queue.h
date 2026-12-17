#pragma once
#include <stdint.h>

// Single owner per socket. A recycled lwIP fd must never resurrect a handle.
namespace Net {
constexpr unsigned Tcp_workers = 2;
template<unsigned Count>
class Handles {
  struct Slot { unsigned id; int fd; };
  Slot slots[Count]{};
  unsigned sequence = 0;
public:
  unsigned add(int fd, unsigned lane)
  {
    if (lane >= Tcp_workers || sequence >= UINT32_MAX / Tcp_workers) return 0;
    for (auto &s : slots)
      if (!s.id) {
        s = {++sequence * Tcp_workers + lane, fd};
        return s.id;
      }
    return 0;
  }

  int get(unsigned id, bool remove = false)
  {
    for (auto &s : slots)
      if (id && s.id == id) {
        if (remove) s.id = 0;
        return s.fd;
      }
    return -1;
  }
};

// The caller serializes access. The consumer retains its slot until reply.
template<class Request, unsigned Capacity, unsigned Reserved = 0>
struct Queue {
  static_assert(Capacity > Reserved);
  Request slots[Capacity]{};
  unsigned head = 0, count = 0;
  Request *reserve(bool cleanup = false)
  {
    if (count >= (cleanup ? Capacity : Capacity - Reserved)) return nullptr;
    return &slots[(head + count++) % Capacity];
  }
  Request *front() { return count ? &slots[head] : nullptr; }
  void finish() { head = (head + 1) % Capacity; --count; }
};
}
