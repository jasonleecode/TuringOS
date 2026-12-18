// Select one explicitly provisioned Linux data partition. Nothing on the
// device is writable until the complete partition table has been checked.
#pragma once
#include "am335x_mmc.h"

namespace Bbb_mmc {
struct Range {
  uint32_t first = 0, count = 0;

  bool contains(uint64_t start, uint32_t length) const
  { return start < count && length <= count - start; }
};

enum class Result { Ok, Io_error, Invalid_table, Not_found, Ambiguous, Unsupported_fs };

inline uint64_t le64(const uint8_t *p)
{ return le32(p) | (uint64_t(le32(p + 4)) << 32); }

inline uint32_t crc32(uint32_t crc, const uint8_t *p, unsigned n)
{
  while (n--) {
    crc ^= *p++;
    for (int i = 0; i < 8; ++i)
      crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
  }
  return crc;
}

template<class Device>
class Volume
{
  Device &card;
  Range part{};
  bool failed = false;

  struct Table {
    Range used[128]{};
    bool candidate[128]{};
    unsigned size = 0;

    bool add(uint64_t first, uint64_t last, bool linux_data)
    {
      if (first == 0 || first > last || last > UINT32_MAX || size >= 128) return false;
      for (unsigned i = 0; i < size; ++i)
        if (first < uint64_t(used[i].first) + used[i].count && last >= used[i].first)
          return false;
      used[size] = {uint32_t(first), uint32_t(last - first + 1)};
      // Leave the bootloader area alone even when the partition type is Linux.
      candidate[size++] = linux_data && first >= 2048 && last - first >= 3;
      return true;
    }
  };

  Result gpt(Table &table)
  {
    static constexpr uint8_t linux_fs[] = {
      0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4
    };
    uint8_t buf[512];
    if (!card.read(1, buf)) return Result::Io_error;
    auto bytes = le32(buf + 12), check = le32(buf + 16);
    auto first = le64(buf + 40), last = le64(buf + 48), start = le64(buf + 72);
    auto count = le32(buf + 80), array_crc = le32(buf + 88);
    memset(buf + 16, 0, 4);
    if (memcmp(buf, "EFI PART", 8) || bytes < 92 || bytes > 512
        || ~crc32(~0u, buf, bytes) != check || le64(buf + 24) != 1
        || le64(buf + 32) != card.capacity() - 1 || !count || count > 128
        || le32(buf + 84) != 128 || start < 2 || start > UINT32_MAX
        || first < start + (count + 3) / 4 || first > last
        || last >= card.capacity() - 1 - (count + 3) / 4)
      return Result::Invalid_table;

    uint32_t crc = ~0u;
    for (unsigned i = 0; i < count; ++i) {
      if (!(i % 4) && !card.read(uint32_t(start + i / 4), buf)) return Result::Io_error;
      auto e = buf + (i % 4) * 128;
      crc = crc32(crc, e, 128);
      if (!le64(e) && !le64(e + 8)) continue;
      auto a = le64(e + 32), b = le64(e + 40);
      if (a < first || b > last ||
          !table.add(a, b, !memcmp(e, linux_fs, 16) && le64(e + 48) == 0))
        return Result::Invalid_table;
    }
    return ~crc == array_crc ? Result::Ok : Result::Invalid_table;
  }

  Result partitions(Table &table)
  {
    uint8_t buf[512];
    if (!card.read(0, buf)) return Result::Io_error;
    if (buf[510] != 0x55 || buf[511] != 0xaa || card.capacity() < 2048)
      return Result::Invalid_table;
    bool protective = false;
    for (unsigned i = 0; i < 4; ++i) {
      const auto e = buf + 446 + i * 16;
      auto first = le32(e + 8), count = le32(e + 12);
      if (!e[4] && !first && !count) continue;
      if (e[4] == 0xee) {
        if (protective || first != 1 || count != card.capacity() - 1)
          return Result::Invalid_table;
        protective = true;
        continue;
      }
      uint64_t end = uint64_t(first) + count;
      if (!e[4] || !count || (e[0] & 0x7f) || end > card.capacity()
          || !table.add(first, end - 1, e[4] == 0x83 && !e[0]))
        return Result::Invalid_table;
    }
    if (!protective) return Result::Ok;
    return table.size ? Result::Invalid_table : gpt(table); // no hybrid MBR
  }

public:
  explicit Volume(Device &device) : card(device) {}
  Range range() const { return part; }

  Result probe()
  {
    part = {};
    Table table;
    auto result = partitions(table);
    if (result != Result::Ok) return result;
    Range found{};
    for (unsigned i = 0; i < table.size; ++i) {
      if (!table.candidate[i]) continue;
      auto current = table.used[i];
      uint8_t sb[512];
      if (!card.read(current.first + 2, sb)) return Result::Io_error;
      static constexpr char label[16] = "TURINGDATA";
      if (sb[56] != 0x53 || sb[57] != 0xef || memcmp(sb + 120, label, sizeof(label))) continue;
      if (found.count) return Result::Ambiguous;
      // 4 KiB ext4, no journal, no recovery, no unsupported RO features.
      // The real lwext4 mount performs the remaining superblock checks.
      auto incompat = le32(sb + 96);
      if (le32(sb + 24) != 2 || (le32(sb + 92) & 4) || !(incompat & 0x40)
          || (incompat & ~0x2d2u) || (le32(sb + 100) & ~0x47bu)
          || !le32(sb + 4) || le32(sb + 4) > current.count / 8
          || ((incompat & 0x80) && le32(sb + 336)))
        return Result::Unsupported_fs;
      found = current;
    }
    if (!found.count) return Result::Not_found;
    part = found;
    return Result::Ok;
  }

  // Block numbers presented to lwext4 are relative to this one partition.
  // Refuse the entire request before transferring its first sector. Never
  // retry a failed write or redirect subsequent I/O to a different card.
  bool read(uint64_t pos, uint32_t n, uint8_t *dst)
  {
    if (failed || !part.contains(pos, n)) return false;
    for (uint32_t i = 0; i < n; ++i, dst += 512)
      if (!card.read(part.first + uint32_t(pos) + i, dst)) { failed = true; return false; }
    return true;
  }

  bool write(uint64_t pos, uint32_t n, const uint8_t *src)
  {
    if (failed || !part.contains(pos, n)) return false;
    for (uint32_t i = 0; i < n; ++i, src += 512)
      if (!card.write(part.first + uint32_t(pos) + i, src)) { failed = true; return false; }
    return true;
  }
};
} // namespace Bbb_mmc
