// Register-level simulation with real Card, Volume, block callbacks and lwext4.
#include <cassert>
#include <cstdio>
#include <vector>
#include "bbb_blockdev.h"
extern "C" {
#include <ext4.h>
}

using namespace Bbb_mmc;
namespace {
constexpr unsigned Start = 2048, Length = 32768, Total = 73728;
void put32(uint8_t *p, uint32_t n)
{
  for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(n >> (8 * i));
}

struct Model {
  std::vector<uint8_t> disk = std::vector<uint8_t>(Total * 512);
  uint8_t ext[512]{}, *fifo = nullptr;
  uint32_t regs[0x244 / 4]{};
  uint64_t time = 0;
  unsigned left = 0, writes = 0, previous = 0;
  bool sd = false, legacy = false, clock_stuck = false, fault = false;

  uint8_t *sector(unsigned pos) { assert(pos < Total); return &disk[pos * 512]; }
  uint32_t &reg(Register r) { return regs[r / 4]; }

  void command(uint32_t flags)
  {
    unsigned index = flags >> 24, arg = reg(Arg);
    assert(!left);
    reg(Stat) = 1;
    auto &response = reg(Rsp10);
    response = 0;
    switch (index) {
    case 0: break;
    case 55: assert(sd); response = 0x20; break;
    case 1:
    case 41:
      assert(sd ? (index == 41 && previous == 55) : index == 1);
      response = legacy ? 0x80ff8000 : 0xc0ff8000;
      break;
    case 2: break;
    case 3:
      assert(sd ? !arg : arg == 65536);
      if (sd) response = 0x12340000;
      break;
    case 9:
      if (legacy) {
        // READ_BL_LEN = 9, C_SIZE_MULT = 3, C_SIZE = 2303.
        reg(Rsp54) = (9 << 16) | ((Total / 32 - 1) >> 2);
        reg(Rsp32) = (3u << 30) | (3u << 15);
      } else {
        reg(Rsp54) = 0;
        reg(Rsp32) = (Total / 1024 - 1) << 16;
      }
      break;
    case 7: break;
    case 13: assert(arg == (sd ? 0x12340000 : 65536)); response = 0x900; break;
    case 16: assert(legacy && arg == 512); break;
    case 8:
      if (sd) { assert(arg == 0x1aa); response = arg; break; }
      put32(ext + 212, Total);
      fifo = ext;
      left = 512;
      break;
    case 17:
    case 24: {
      if (fault) { reg(Stat) = 0x108000; break; }
      if (legacy) { assert(!(arg % 512)); arg /= 512; }
      if (index == 24) {
        assert(arg >= Start && arg < Start + Length);
        ++writes;
      }
      fifo = sector(arg);
      left = 512;
      break;
    }
    default: assert(false);
    }
    if (left) {
      assert(reg(Blk) == 512 && (flags & (1u << 21)));
      assert(bool(flags & 16) == (index != 24));
      reg(Stat) |= index == 24 ? 16 : 32;
    }
    previous = index;
  }

  uint8_t *word()
  {
    assert(left >= 4);
    left -= 4;
    if (!left) reg(Stat) |= 2;
    fifo += 4;
    return fifo - 4;
  }
};

struct Sim {
  Model &m;
  uint64_t now() { return m.time += 100; }
  void pause() { m.time += 1000; }
  uint32_t read(Register r) { return r == Data ? le32(m.word()) : m.reg(r); }
  void write(Register r, uint32_t value)
  {
    switch (r) {
    case Stat: m.reg(r) &= ~value; break;
    case Sysconfig: m.reg(Sysstatus) = 1; break;
    case Sysctl: m.reg(r) = (value & ~(1u << 24)) | (m.clock_stuck ? 0 : 2); break;
    case Cmd: m.command(value); break;
    case Data: put32(m.word(), value); break;
    default: m.reg(r) = value;
    }
  }
};

void entry(uint8_t *e, unsigned type, unsigned start, unsigned size)
{
  e[4] = type;
  put32(e + 8, start);
  put32(e + 12, size);
}

void mbr(Model &m)
{
  auto p = m.sector(0);
  memset(p, 0, 512);
  p[510] = 0x55; p[511] = 0xaa;
  p[446] = 0x80;
  entry(p + 446, 0x0c, 128, Start - 128);
  entry(p + 462, 0x83, Start, Length);
}

void gpt(Model &m)
{
  auto p = m.sector(0);
  memset(p + 446, 0, 64);
  entry(p + 446, 0xee, 1, Total - 1);
  auto h = m.sector(1), a = m.sector(2);
  memset(h, 0, 512 * 33);
  const uint8_t linux_data[] = {
    0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4
  };
  memcpy(a, linux_data, 16);
  a[16] = 1;
  put32(a + 32, Start); put32(a + 40, Start + Length - 1);
  memcpy(h, "EFI PART", 8);
  put32(h + 8, 0x10000); put32(h + 12, 92);
  put32(h + 24, 1); put32(h + 32, Total - 1);
  put32(h + 40, 34); put32(h + 48, Total - 34);
  put32(h + 72, 2); put32(h + 80, 128); put32(h + 84, 128);
  put32(h + 88, ~crc32(~0u, a, 128 * 128));
  put32(h + 16, ~crc32(~0u, h, 92));
}

void rejection_checks(Model &m)
{
  Card<Sim> card({m});
  m.clock_stuck = true;
  assert(!card.init(Medium::Emmc) && m.time < 200000);
  m.clock_stuck = false;
  for (unsigned offset : {179, 61, 33}) {
    m.ext[offset] = 1;
    assert(!card.init(Medium::Emmc));
    m.ext[offset] = 0;
  }
  assert(card.init(Medium::Emmc));
  Volume<Card<Sim>> volume(card);
  uint8_t buf[512]{};
  auto reject = [&](Result problem) {
    assert(volume.probe() == problem);
    assert(!volume.write(0, 1, buf) && !m.writes);
  };
  reject(Result::Invalid_table);
  mbr(m);
  auto p = m.sector(0), sb = m.sector(Start + 2);
  p[462] = 0x80;
  reject(Result::Not_found);
  p[462] = 0;
  sb[120] = 'X';
  reject(Result::Not_found);
  sb[120] = 'T';
  sb[92] |= 4;
  reject(Result::Unsupported_fs);
  sb[92] &= ~4;
  entry(p + 462, 0x83, Start, Length - 1);
  reject(Result::Unsupported_fs);
  mbr(m);
  entry(p + 478, 0x83, Start + Length - 1, 100);
  reject(Result::Invalid_table);
  entry(p + 478, 0x83, Start + Length, UINT32_MAX);
  reject(Result::Invalid_table);
  entry(p + 478, 0x83, Start + Length, Length);
  memcpy(m.sector(Start + Length + 2), sb, 512);
  reject(Result::Ambiguous);

  gpt(m);
  m.sector(1)[16] ^= 1;
  reject(Result::Invalid_table);
  gpt(m);
  m.sector(2)[50] ^= 1;
  reject(Result::Invalid_table);
  gpt(m);
  assert(volume.probe() == Result::Ok);
  assert(!volume.write(Length - 1, 2, buf) && !volume.read(UINT64_MAX, 1, buf));
  assert(!m.writes);
  m.fault = true;
  assert(!volume.read(0, 1, buf));
  m.fault = false;
  assert(!volume.write(0, 1, buf) && !m.writes);
  puts("PASS bounded initialization, protected eMMC, unsafe MBR/GPT, I/O failure");
}

void round_trip(Model &m, bool create, const char *path)
{
  Card<Sim> card({m});
  assert(card.init(m.sd ? Medium::Sd : Medium::Emmc));
  assert(card.capacity() == Total);
  Volume<Card<Sim>> data(card);
  assert(data.probe() == Result::Ok);
  assert(data.range().first == Start && data.range().count == Length);
  Blockdev<Card<Sim>> device(data);
  assert(ext4_device_register(device.get(), "test") == EOK);
  assert(ext4_mount("test", "/", false) == EOK);
  ext4_file file;
  const char value[] = "BBB persisted";
  size_t n = 0;
  if (create) {
    assert(ext4_fopen(&file, path, "wb") == EOK);
    assert(ext4_fwrite(&file, value, sizeof(value), &n) == EOK);
  } else {
    char buf[sizeof(value)]{};
    assert(ext4_fopen(&file, path, "rb") == EOK);
    assert(ext4_fread(&file, buf, sizeof(buf), &n) == EOK);
    assert(!memcmp(value, buf, sizeof(buf)));
  }
  assert(n == sizeof(value));
  assert(ext4_fclose(&file) == EOK);
  assert(ext4_cache_flush("/") == EOK);
  // Boot from the bytes on media after flush, before the clean unmount
  // updates the superblock. Only use umount to release the host library state.
  std::vector<uint8_t> snapshot;
  if (create) snapshot.assign(m.sector(Start), m.sector(Start + Length));
  assert(ext4_umount("/") == EOK);
  assert(ext4_device_unregister("test") == EOK);
  if (create) memcpy(m.sector(Start), snapshot.data(), snapshot.size());
}
}

int main(int argc, char **argv)
{
  assert(argc == 3);
  Model m;
  auto img = m.sector(Start);
  auto f = fopen(argv[1], "rb");
  assert(f && fread(img, 512, Length, f) == Length && !fclose(f));
  rejection_checks(m);
  for (unsigned i = 0; i < 3; ++i) {
    m.sd = i == 1;
    m.legacy = i == 2;
    if (m.sd) gpt(m); else mbr(m);
    const char *path = m.sd ? "/sd" : m.legacy ? "/legacy" : "/emmc";
    round_trip(m, true, path);
    round_trip(m, false, path);
    printf("PASS lwext4 write, remount, read %s\n", path);
  }
  f = fopen(argv[2], "wb");
  assert(f && fwrite(img, 512, Length, f) == Length && !fclose(f));
}
