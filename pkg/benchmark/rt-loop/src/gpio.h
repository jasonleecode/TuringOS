#pragma once

#include <l4/re/util/unique_cap>
#include <l4/sys/irq>

// The selected lab image owns an entire, otherwise unused AM335x GPIO bank.
// Firmware configures the clock and pinmux. Never reconfigure either here.
class Gpio
{
  L4Re::Util::Unique_del_cap<L4::Irq> irq;
  volatile unsigned *regs = nullptr;
  unsigned input = 1u << 12, output = 1u << 13;
  unsigned read(unsigned offset) const { return regs[offset / 4]; }
  void write(unsigned offset, unsigned value) { regs[offset / 4] = value; }
public:
  void open();
  bool receive(unsigned timeout_us);
  void set(bool high);
  void close();
};
