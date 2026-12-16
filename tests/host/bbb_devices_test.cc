// Register models only. They do not establish interrupt latency or bus timing.
#include "../../pkg/drivers/bbb-lab/src/devices.h"
#include "am33xx_rt.h"
#include <cassert>
#include <cstdio>
#include <cstring>

struct Registers {
  unsigned words[0x5000/4] = {};
  unsigned writes[16] = {}, n = 0;
  enum Mode { Normal, Stuck, Mailbox, Dma, Corrupt } mode = Normal;
};
struct Bus {
  Registers *r;
  unsigned read(unsigned off)
  {
    if (r->mode == Registers::Stuck && off == 0x34 && r->n) return 16;
    if (r->mode == Registers::Corrupt) return 0;
    return r->words[off/4];
  }
  void write(unsigned off, unsigned value)
  {
    if (r->n < 16) r->writes[r->n++] = value;
    r->words[off/4] = value;
    if (r->mode == Registers::Mailbox && !off && value) {
      r->words[2] = r->words[1] + 1;
      r->words[3] = value;
    }
    if (r->mode == Registers::Dma) {
      if (off == 0x1010) r->words[0x1068/4] |= value;
      if (off == 0x1070) r->words[0x1068/4] &= ~value;
    }
  }
  void barrier() {}
};

int main()
{
  using namespace Am33;
  static_assert(active(0) == 0 && active(127) == 127 && active(~0u) == 128);
  static_assert(priority(68) < priority(98) && priority(98) < priority(20)
                && priority(20) < priority(12) && priority(12) < priority(72));
  static_assert(extend(0xfffffff0ULL, 0x10) == 0x100000010ULL);
  static_assert(extend(0x1fffffff0ULL, 0x10) == 0x200000010ULL);
  static_assert(compare(0xfffffff0, 11, 10, 0) == 32);
  static_assert(compare(0, 0, ~0ULL, 0) == 1440000000);
  static_assert(compare(90, 100, 600, 0) == 12090);
  static_assert(compare(0, 1, 1, 5) == 1536);
  static_assert(pending(16, 0xfffffff0, 0) && !pending(10, 11, 0) && pending(10, 11, 1));

  Registers wd{}, ctrl{}, code{}, data{}, cc{};
  Lab::Watchdog<Bus> dog{{&wd}};
  assert(dog.arm() && wd.writes[0] == 0xaaaa && wd.writes[1] == 0x5555
         && wd.writes[5] == 0xbbbb && wd.writes[6] == 0x4444);
  assert(dog.feed() && wd.words[0x30/4] == ~0u);
  assert(dog.feed() && !wd.words[0x30/4] && dog.stop());
  wd.mode = Registers::Stuck;
  assert(!dog.stop());

  Lab::Pru<Bus> pru{{&ctrl}, {&code}, {&data}};
  ctrl.words[0] = 0x8000;
  assert(!pru.start() && !code.n);
  ctrl.words[0] = 1;
  code.mode = Registers::Corrupt;
  assert(!pru.start() && ctrl.words[0] == 1);
  code.mode = Registers::Normal;
  assert(pru.start() && !pru.exchange(1, 42));
  data.mode = Registers::Mailbox;
  assert(pru.exchange(1, 42) && !pru.exchange(1, 42));
  data.words[3] = 0;
  assert(!pru.exchange(2, 0) && pru.stop());

  Lab::Edma<Bus> dma{{&cc}};
  unsigned size = 2*dma.Bytes;
  assert(!dma.setup(0x80000001, size) && !dma.setup(0x7ffff000, size));
  assert(!dma.setup(0x9ffff000, size) && !dma.setup(0x80000000, size-1));
  cc.words[0x1020/4] = dma.Bit;
  assert(!dma.setup(0x81000000, size) && !cc.n);
  cc.words[0x1020/4] = 0;
  cc.words[dma.Param/4] = 7;
  assert(dma.setup(0x81000000, size));
  assert(cc.words[dma.Param/4+1] == 0x81000000 && cc.words[dma.Param/4+3] == 0x81004000);
  assert(!dma.copy());
  cc.mode = Registers::Dma;
  assert(dma.copy());
  cc.words[0x300/4] = dma.Bit;
  assert(!dma.copy());
  dma.release();
  assert(cc.words[dma.Param/4] == 7 && cc.words[0x17c/4] == 0);

  Lab::Progress progress;
  assert(!progress.accept(1) && progress.accept(0) && !progress.accept(0));
  assert(progress.accept(1) && !progress.accept(64));
  for (unsigned seq = 32; seq <= 992; seq += 32) assert(progress.accept(seq));
  assert(progress.accept(1000) && !progress.accept(1000));
  puts("PASS AM335x IRQ, clock wrap, compare race, watchdog, PRU, EDMA and heartbeat models");
}
