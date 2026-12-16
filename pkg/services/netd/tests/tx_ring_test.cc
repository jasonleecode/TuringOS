#include "../server/tx_ring.h"
#include <cassert>

int main()
{
  using Ring = Tx_ring<4>;
  Ring tx;
  struct {
    struct { uint64_t addr; unsigned len, flags, next; } desc[4];
    struct { uint16_t idx, ring[4]; } avail;
    volatile struct { uint16_t idx; struct { unsigned id; } ring[4]; } used;
  } q{};
  unsigned char buf[4][32]{};
  auto send = [&](unsigned char byte) {
    return tx.enqueue(q, buf, 64, 32, [=](auto *b) {
      for (unsigned i = 0; i < 32; ++i) b[i] = byte;
      return true;
    });
  };
  auto complete = [&](unsigned id) {
    q.used.ring[q.used.idx % 4].id = id;
    q.used.idx = uint16_t(q.used.idx + 1);
  };
  for (unsigned i = 0; i < 4; ++i) {
    assert(send(i) == Ring::Ok);
    assert(q.desc[i].addr == 64 + i * 32);
  }
  for (int i = 0; i < 100; ++i) assert(send(9) == Ring::Full);
  for (unsigned i = 0; i < 70000; ++i) {
    complete(2);
    assert(send(42) == Ring::Ok);
    assert(q.avail.ring[(q.avail.idx - 1u) % 4] == 2);
    for (unsigned j = 0; j < 4; ++j)
      for (auto b : buf[j]) assert(b == (j == 2 ? 42 : j));
  }
  complete(1);
  complete(1);
  assert(send(0) == Ring::Fault && send(0) == Ring::Fault);
  q.used.idx = 1;
  q.used.ring[0].id = 77;
  tx = {};
  assert(send(0) == Ring::Fault); // unsolicited completion
  q.used.idx = 0;
  tx = {};
  assert(send(0) == Ring::Ok);
  complete(77);
  assert(send(0) == Ring::Fault);
}
