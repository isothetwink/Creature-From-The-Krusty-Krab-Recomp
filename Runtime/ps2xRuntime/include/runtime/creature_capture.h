#pragma once
// Records the graphics input of a running game (VIF1 DMA, PATH3 DMA, vblanks)
// so it can be replayed offline by tools/creature_replay.cpp. Inactive unless
// CREATURE_CAPTURE names an output file; recording starts when "<file>.go" exists.
#include <cstdint>
#include <cstdio>

class GS;
class PS2Memory;
class VU1Interpreter;

namespace creature_capture
{
    enum Record : uint32_t
    {
        kState = 1,  // full snapshot, always first
        kVif1 = 2,   // bytes handed to the VIF1 interpreter
        kPath3 = 3,  // bytes handed to PATH3
        kDrain = 4,  // end of a DMA kick
        kVsync = 5,  // privileged display registers at a new vblank
    };
    struct Header
    {
        uint32_t type;
        uint32_t size;
    };

    extern bool g_enabled;
    void bind(PS2Memory *memory, GS *gs, VU1Interpreter *vu1);
    void recordSlow(Record type, const void *data, uint32_t size);
    inline void record(Record type, const void *data, uint32_t size)
    {
        if (g_enabled)
            recordSlow(type, data, size);
    }

    // Used by the replayer.
    bool loadState(std::FILE *file, uint32_t size, PS2Memory &memory, GS &gs, VU1Interpreter &vu1);
    struct DisplayRegs
    {
        uint64_t pmode, smode2, dispfb1, display1, dispfb2, display2, bgcolor, tick;
    };
}
