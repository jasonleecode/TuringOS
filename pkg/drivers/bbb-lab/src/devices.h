#pragma once
#include <initializer_list>
#include <stdint.h>

// Dedicated AM335x test bench. All offsets in bytes (SPRUH73Q ch. 4, 11, 20).
namespace Lab {
struct Mmio {
  volatile uint32_t *base;
  uint32_t read(unsigned offset) const { return base[offset / 4]; }
  void write(unsigned offset, uint32_t value) { base[offset / 4] = value; }
  void barrier() const { __sync_synchronize(); }
};

template<typename Bus> struct Watchdog {
  Bus io;
  bool write(unsigned offset, unsigned value)
  {
    io.write(offset, value);
    for (unsigned i = 0; i < 100000; ++i)
      if (!(io.read(0x34) & 0x3f)) return true;
    return false;
  }
  bool stop() { return write(0x48, 0xaaaa) && write(0x48, 0x5555); }
  bool arm()
  {
    // WDT1, nominal 32 kHz, no prescaler. Allow ten seconds for the first edge.
    return !(io.read(0x34) & 0x3f) && stop() && write(0x24, 0)
      && write(0x28, 0u - 15 * 32768) && write(0x2c, 0u - 3 * 32768)
      && write(0x48, 0xbbbb) && write(0x48, 0x4444);
  }
  bool feed() { return write(0x30, ~io.read(0x30)); }
};

// pasm -V3 -b mailbox.p, little-endian. Fixed, ROM-linked firmware only.
constexpr uint32_t Firmware[] = {
  0x240000e0, 0x240000e1, 0xf1002082, 0x56e1e2ff, 0xf1042083,
  0x0101e3e3, 0xe1082083, 0x10e2e2e1, 0xe10c2081, 0x7f0000f9
};
template<typename Bus> struct Pru {
  Bus ctrl, iram, data;
  unsigned last = 0;
  bool stop()
  {
    ctrl.write(0, 1);
    for (unsigned i = 0; i < 100000; ++i)
      if (!(ctrl.read(0) & 0x8002)) return true;
    return false;
  }
  bool start()
  {
    if (ctrl.read(0) & 0x8002) return false;
    ctrl.write(0, 0); // reset PC to IRAM word zero
    if (!stop()) return false;
    for (unsigned i = 0; i < 16; i += 4) data.write(i, 0);
    for (unsigned i = 0; i < sizeof Firmware; i += 4) iram.write(i, Firmware[i/4]);
    iram.barrier();
    for (unsigned i = 0; i < sizeof Firmware; i += 4)
      if (iram.read(i) != Firmware[i/4]) return false;
    last = 0;
    ctrl.write(0, 3);
    return true;
  }
  bool exchange(unsigned seq, unsigned value)
  {
    if (!seq || seq <= last || data.read(12) != last) return false;
    data.write(4, value);
    data.barrier();
    data.write(0, seq);
    for (unsigned i = 0; i < 100000; ++i)
      if (data.read(12) == seq) {
        data.barrier();
        if (data.read(8) != value + 1) return false;
        last = seq;
        return true;
      }
    return false;
  }
};

// Manual transfer only, global channel/PaRAM/TCC 31 on queue 0. No chaining.
template<typename Bus> struct Edma {
  Bus io;
  static constexpr unsigned Bit = 1u << 31, Bytes = 16384, Param = 0x4000 + 31 * 32;
  unsigned saved_map = 0, saved[8] = {};
  bool setup(uint64_t phys, unsigned size)
  {
    if (size != 2*Bytes || phys < 0x80000000ULL || phys > 0xa0000000ULL - size
        || (phys & 4095) || (io.read(0x24c) & 0x70000000)
        || (io.read(0x300) & Bit) || io.read(0x318)) return false;
    for (unsigned off : {0x1000u, 0x1020u, 0x1038u, 0x1050u, 0x1068u})
      if (io.read(off) & Bit) return false;
    for (unsigned i = 0; i < 8; ++i)
      if (io.read(0x340 + i * 8) & Bit) return false;
    saved_map = io.read(0x17c);
    io.write(0x17c, 31 << 5);
    // Normal completion, TCC=31, TCINTEN, STATIC, A-sync.
    uint32_t param[8] = {(1u<<20) | (31u<<12) | 8, uint32_t(phys),
      (1u<<16) | Bytes, uint32_t(phys + Bytes), 0, 0xffff, 0, 1};
    for (unsigned i = 0; i < 8; ++i) {
      saved[i] = io.read(Param + 4*i);
      io.write(Param + 4*i, param[i]);
    }
    io.barrier();
    if (io.read(0x17c) != (31 << 5)) return false;
    for (unsigned i = 0; i < 8; ++i)
      if (io.read(Param + 4*i) != param[i]) return false;
    return true;
  }
  bool copy()
  {
    io.barrier();
    io.write(0x1010, Bit);
    for (unsigned i = 0; i < 100000; ++i)
      if (io.read(0x1068) & Bit) {
        io.write(0x1070, Bit);
        io.barrier();
        return !(io.read(0x1068) & Bit) && !(io.read(0x300) & Bit) && !io.read(0x318);
      }
    return false; // retain pinned buffer until reset if completion is uncertain
  }
  void release()
  {
    for (unsigned i = 0; i < 8; ++i) io.write(Param + 4*i, saved[i]);
    io.write(0x17c, saved_map);
    io.barrier();
  }
};

struct Progress {
  unsigned next = 0;
  bool accept(unsigned seq)
  {
    if (seq != next || seq > 1000) return false;
    next = !seq ? 1 : seq == 1 ? 32 : seq == 992 ? 1000 : seq + 32;
    return true;
  }
};
}
