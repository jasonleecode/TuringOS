#pragma once

// Read reply on the private virt temp0 gate. Negative values are errno
// responses. Only the simulated sensor is admitted to the control loop.
namespace Rt { namespace Sensor {
constexpr unsigned Simulated = 1u << 16;
constexpr unsigned Priority = 80;
constexpr unsigned Deadline_us = 8000;

constexpr unsigned pack(unsigned c100, unsigned priority)
{ return (priority << 17) | Simulated | c100; }

constexpr unsigned priority(unsigned word) { return word >> 17; }
constexpr unsigned value(unsigned word) { return word & 0xffff; }
constexpr bool valid(unsigned word)
{
  return priority(word) == Priority && (word & Simulated)
         && value(word) >= 2450 && value(word) <= 2550;
}
}}
