#pragma once

// One measured thread per process. Invoke only between completed IPCs.
namespace Recovery {
void origin(void *frame);
void stack(char const *name, char const *phase);
void observe(char const *name, unsigned first, unsigned last);
void memory(unsigned generation);
}
