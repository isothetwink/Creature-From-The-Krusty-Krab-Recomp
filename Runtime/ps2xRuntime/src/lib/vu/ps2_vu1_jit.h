#pragma once
#include <cstdint>

class GS;
class PS2Memory;
class VU1Interpreter;

// Runs compiled microcode from vu.state().pc. False means the interpreter has
// to carry on from there (unsupported microcode, or no AVX2).
bool vu1JitRun(VU1Interpreter &vu, const uint8_t *code, uint8_t *data, GS &gs, PS2Memory *memory, uint32_t maxCycles);
extern uint64_t vu1JitRuns; // programs completed by compiled code
extern bool vu1JitEnabled; // off with CREATURE_INTERPRET_VU=1
