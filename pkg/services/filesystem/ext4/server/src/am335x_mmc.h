// AM335x TRM SPRUH73, MMC/SD/SDIO controller. Single-block PIO in the
// default one-bit mode. No DMA, interrupts, speed switching or boot-area I/O.
#pragma once
#include <stdint.h>
#include <string.h>

namespace Bbb_mmc {
enum class Medium { Emmc, Sd };

inline uint32_t le32(const uint8_t *p)
{
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// Offsets relative to the AM335x module base (including the 0x100 wrapper).
enum Register : unsigned {
  Sysconfig = 0x110, Sysstatus = 0x114, Con = 0x12c,
  Blk = 0x204, Arg = 0x208, Cmd = 0x20c, Rsp10 = 0x210, Rsp32 = 0x214,
  Rsp54 = 0x218, Data = 0x220, Pstate = 0x224, Hctl = 0x228, Sysctl = 0x22c,
  Stat = 0x230, Ie = 0x234, Ise = 0x238, Capa = 0x240
};

template<class Io>
class Card
{
  Io io;
  uint32_t rca = 0;
  bool sector_mode = false;
  uint64_t sectors = 0;
  enum : uint32_t {
    Complete = 1, Transfer = 2, Writable = 16, Readable = 32,
    Errors = 0x317f8000, Crc = 1 << 19, Index = 1 << 20,
    R1 = (2 << 16) | Crc | Index, R1b = (3 << 16) | Crc | Index,
    R2 = (1 << 16) | Crc, R3 = 2 << 16, Present = 1 << 21,
    // R1 address, write protection, illegal command, CRC and card errors.
    Card_errors = 0xfff9a088
  };

  bool wait(Register reg, uint32_t mask, uint32_t want, unsigned limit = 100000)
  {
    auto until = io.now() + limit;
    do {
      auto value = io.read(reg);
      if (reg == Stat && (value & Errors)) return false;
      if ((value & mask) == want) return true;
    } while (io.now() < until);
    return false;
  }

  bool clock(unsigned divisor)
  {
    io.write(Sysctl, io.read(Sysctl) & ~4u);
    io.write(Sysctl, (14u << 16) | (divisor << 6) | 1);
    if (!wait(Sysctl, 2, 2)) return false;
    io.write(Sysctl, io.read(Sysctl) | 4);
    return true;
  }

  bool command(unsigned index, uint32_t arg, uint32_t flags)
  {
    last_cmd = index;
    if (!wait(Pstate, 3, 0, 1000000)) return false;
    io.write(Stat, ~0u);
    if (flags & Present) io.write(Blk, 512);
    io.write(Arg, arg);
    io.write(Cmd, index << 24 | flags);
    if (!wait(Stat, Complete, Complete, 250000)) return false;
    io.write(Stat, Complete);
    return true;
  }

  bool data(unsigned index, uint32_t address, uint8_t *out, const uint8_t *in)
  {
    const unsigned ready = out ? Readable : Writable;
    if (!command(index, address, R1 | Present | (out ? 16u : 0u))
        || (io.read(Rsp10) & Card_errors)
        || !wait(Stat, ready, ready, 1000000)) return false;
    io.write(Stat, ready);
    for (unsigned pos = 0; pos < 512; pos += 4) {
      if (out) {
        uint32_t word = io.read(Data);
        memcpy(out + pos, &word, sizeof(word));
      } else
        io.write(Data, le32(in + pos));
    }
    if (!wait(Stat, Transfer, Transfer, 1000000)) return false;
    io.write(Stat, Transfer);
    return true;
  }

  bool ready()
  {
    auto until = io.now() + 1000000;
    do {
      if (!command(13, rca, R1)) return false;
      auto status = io.read(Rsp10);
      if (status & Card_errors) return false;
      // READY_FOR_DATA plus TRAN, not merely an empty controller FIFO.
      if ((status & 0x1f00) == 0x900) return true;
      io.pause();
    } while (io.now() < until);
    return false;
  }

  bool identify(bool sd)
  {
    if (sd && (!command(8, 0x1aa, R1) || (io.read(Rsp10) & 0xfff) != 0x1aa))
      return false;
    if (!sd) io.write(Con, io.read(Con) | 1); // open drain through CMD3
    auto until = io.now() + 1500000;
    for (;;) {
      if (sd && (!command(55, 0, R1) || !(io.read(Rsp10) & 0x20))) return false;
      if (!command(sd ? 41 : 1, 0x40ff8000, R3)) return false;
      uint32_t ocr = io.read(Rsp10);
      if (ocr & 0x80000000) {
        if (!(ocr & 0xff8000)) return false;
        sector_mode = (ocr & 0x40000000) != 0;
        break;
      }
      if (io.now() >= until) return false;
      io.pause();
    }
    if (!command(2, 0, R2) || !command(3, sd ? 0 : 1u << 16, R1)) return false;
    uint32_t r = io.read(Rsp10);
    if (r & (sd ? 0xe000u : uint32_t(Card_errors))) return false;
    rca = sd ? r & 0xffff0000 : 1u << 16;
    io.write(Con, io.read(Con) & ~1u);
    if (!rca || !command(9, rca, R2)) return false;
    uint32_t lo = io.read(Rsp32), hi = io.read(Rsp54);
    if (sd && sector_mode) {
      // CSD v2 C_SIZE [69:48], units of 512 KiB.
      sectors = (uint64_t((hi & 63) << 16 | lo >> 16) + 1) << 10;
    } else if (!sector_mode) {
      // Legacy byte-addressed cards, including 2 GiB BBB revisions.
      unsigned bits = (hi >> 16) & 15;
      if (bits < 9 || bits > 11) return false;
      unsigned size = ((hi & 0x3ff) << 2) | (lo >> 30);
      sectors = uint64_t(size + 1) << (bits + ((lo >> 15) & 7) + 2 - 9);
      if (sectors > (1u << 23)) return false;
    }

    if (!command(7, rca, R1b) || (io.read(Rsp10) & Card_errors) || !ready()) return false;
    if (!sector_mode && (!command(16, 512, R1) || (io.read(Rsp10) & Card_errors)))
      return false;
    if (!sd) {
      uint8_t ext[512];
      // EXT_CSD: use the user area only, 512-byte sectors and no volatile
      // write cache. Never switch hardware partitions or change card settings.
      if (!data(8, 0, ext, nullptr) || (ext[179] & 7) || ext[61] || (ext[33] & 1))
        return false;
      if (sector_mode) sectors = le32(ext + 212);
    }
    return sectors != 0;
  }

  uint32_t address(uint32_t lba) const { return sector_mode ? lba : lba * 512; }

public:
  unsigned last_cmd = 0;
  explicit Card(Io const &bus) : io(bus) {}
  uint64_t capacity() const { return sectors; }

  bool init(Medium medium)
  {
    sectors = 0;
    io.write(Sysconfig, 2);
    if (!wait(Sysstatus, 1, 1)) return false;
    io.write(Sysctl, 1u << 24);
    if (!wait(Sysctl, 1u << 24, 0)) return false;
    io.write(Capa, io.read(Capa) | (1u << 24));
    io.write(Hctl, 7u << 9);
    io.write(Con, io.read(Con) & (3u << 9));
    io.write(Ise, 0);
    io.write(Ie, (Errors & ~0x8000u) | Complete | Transfer | Writable | Readable);
    if (!clock(240)) return false; // 96 MHz / 240 = 400 kHz identification
    io.write(Hctl, (7u << 9) | 0x100);
    if (!wait(Hctl, 0x100, 0x100)) return false;
    io.pause();
    io.write(Con, io.read(Con) | 2);
    if (!command(0, 0, 0) || !command(0, 0, 0)) return false;
    io.write(Con, io.read(Con) & ~2u);
    if (!command(0, 0, 0)) return false;
    io.pause();
    return identify(medium == Medium::Sd) && clock(8); // legacy 12 MHz
  }

  bool read(uint32_t lba, uint8_t *dst)
  { return lba < sectors && data(17, address(lba), dst, nullptr); }

  bool write(uint32_t lba, const uint8_t *src)
  { return lba < sectors && data(24, address(lba), nullptr, src) && ready(); }
};
} // namespace Bbb_mmc
