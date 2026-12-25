#include "runtime/creature_capture.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "creature_start.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
namespace
{
    // Where a crash happened, as offsets into the executable, so a report can be matched to the linker map.
    LONG WINAPI reportCrash(EXCEPTION_POINTERS *info)
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const EXCEPTION_RECORD &r = *info->ExceptionRecord;
        std::fprintf(stderr, "[crash] code=%08lx at=%llx access=%llx:%llx thread=%lu stack:", r.ExceptionCode,
                     static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(r.ExceptionAddress) - base),
                     static_cast<unsigned long long>(r.NumberParameters > 1 ? r.ExceptionInformation[0] : 0),
                     static_cast<unsigned long long>(r.NumberParameters > 1 ? r.ExceptionInformation[1] : 0), GetCurrentThreadId());
        void *frames[32];
        const USHORT count = CaptureStackBackTrace(0, 32, frames, nullptr);
        for (USHORT i = 0; i < count; ++i)
            std::fprintf(stderr, " %llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) - base));
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
        creature_start::tell("The game has crashed. Creature.log beside Creature.exe says where.");
        return EXCEPTION_EXECUTE_HANDLER;
    }
    [[maybe_unused]] const auto g_crashFilter = SetUnhandledExceptionFilter(reportCrash);
}
#endif

namespace creature_capture
{
    bool g_enabled = false;

    namespace
    {
        PS2Memory *s_memory = nullptr;
        GS *s_gs = nullptr;
        VU1Interpreter *s_vu1 = nullptr;
        std::FILE *s_file = nullptr;
        std::string s_path;
        uint64_t s_tick = 0;
        uint32_t s_frames = 0;
        uint32_t s_maxFrames = 60;

        void put(uint32_t type, const void *data, uint32_t size)
        {
            const Header header{type, size};
            std::fwrite(&header, sizeof(header), 1, s_file);
            if (size)
                std::fwrite(data, size, 1, s_file);
        }
    }

    struct Access
    {
        static void save(std::vector<uint8_t> &out, PS2Memory &m, GS &gs, VU1Interpreter &vu1)
        {
            auto add = [&](const void *p, size_t n)
            {
                const auto *b = static_cast<const uint8_t *>(p);
                out.insert(out.end(), b, b + n);
            };
            std::vector<uint8_t> gsState;
            gs.saveCaptureState(gsState);
            const uint32_t gsSize = static_cast<uint32_t>(gsState.size());
            add(&gsSize, 4);
            add(gsState.data(), gsState.size());
            add(m.m_vu1Code, PS2_VU1_CODE_SIZE);
            add(m.m_vu1Data, PS2_VU1_DATA_SIZE);
            add(&vu1.state(), sizeof(VU1State));
            add(&m.vif1_regs, sizeof(m.vif1_regs));
            const uint32_t flags[4] = {m.m_path3Masked, m.m_vif1PendingPath2ImageQwc, m.m_vif1PendingPath2DirectHl,
                                       static_cast<uint32_t>(m.m_path3MaskedFifo.size())};
            add(flags, sizeof(flags));
            for (const auto &p : m.m_path3MaskedFifo)
            {
                const uint32_t n = static_cast<uint32_t>(p.size());
                add(&n, 4);
                add(p.data(), n);
            }
        }
        static bool load(const std::vector<uint8_t> &in, PS2Memory &m, GS &gs, VU1Interpreter &vu1)
        {
            size_t pos = 0;
            auto get = [&](void *p, size_t n)
            {
                if (pos + n > in.size())
                    return false;
                std::memcpy(p, in.data() + pos, n);
                pos += n;
                return true;
            };
            uint32_t gsSize = 0;
            if (!get(&gsSize, 4) || pos + gsSize > in.size() || !gs.loadCaptureState(in.data() + pos, gsSize))
                return false;
            pos += gsSize;
            uint32_t flags[4]{};
            if (!get(m.m_vu1Code, PS2_VU1_CODE_SIZE) || !get(m.m_vu1Data, PS2_VU1_DATA_SIZE) ||
                !get(&vu1.state(), sizeof(VU1State)) || !get(&m.vif1_regs, sizeof(m.vif1_regs)) || !get(flags, sizeof(flags)))
                return false;
            m.markVU1CodeModified();
            m.m_path3Masked = flags[0] != 0;
            m.m_vif1PendingPath2ImageQwc = flags[1];
            m.m_vif1PendingPath2DirectHl = flags[2] != 0;
            for (uint32_t i = 0; i < flags[3]; ++i)
            {
                uint32_t n = 0;
                if (!get(&n, 4) || pos + n > in.size())
                    return false;
                m.m_path3MaskedFifo.emplace_back(in.data() + pos, in.data() + pos + n);
                pos += n;
            }
            return true;
        }
    };

    void bind(PS2Memory *memory, GS *gs, VU1Interpreter *vu1)
    {
        s_memory = memory;
        s_gs = gs;
        s_vu1 = vu1;
        if (const char *path = std::getenv("CREATURE_CAPTURE"))
        {
            s_path = path;
            if (const char *n = std::getenv("CREATURE_CAPTURE_FRAMES"))
                s_maxFrames = static_cast<uint32_t>(std::atoi(n));
            g_enabled = true;
        }
    }

    // Called on the game thread only.
    void recordSlow(Record type, const void *data, uint32_t size)
    {
        if (!s_file)
        {
            // Begin between DMA kicks so the snapshot does not split one.
            static auto next = std::chrono::steady_clock::now();
            if (type != kDrain || std::chrono::steady_clock::now() < next)
                return;
            next = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            const std::string trigger = s_path + ".go";
            std::FILE *go = std::fopen(trigger.c_str(), "rb");
            if (!go)
                return;
            std::fclose(go);
            std::remove(trigger.c_str());
            s_file = std::fopen(s_path.c_str(), "wb");
            if (!s_file)
                return;
            std::vector<uint8_t> state;
            Access::save(state, *s_memory, *s_gs, *s_vu1);
            put(kState, state.data(), static_cast<uint32_t>(state.size()));
            s_tick = s_memory->gs().vsyncTick.load();
            s_frames = 0;
            std::fprintf(stderr, "[capture] started\n");
            return;
        }
        const auto &r = s_memory->gs();
        const uint64_t tick = r.vsyncTick.load();
        if (tick != s_tick)
        {
            s_tick = tick;
            const DisplayRegs regs{r.pmode, r.smode2, r.dispfb1, r.display1, r.dispfb2, r.display2, r.bgcolor, tick};
            put(kVsync, &regs, sizeof(regs));
            if (++s_frames >= s_maxFrames)
            {
                std::fclose(s_file);
                s_file = nullptr;
                std::fprintf(stderr, "[capture] finished\n");
                return;
            }
        }
        put(type, data, size);
    }

    bool loadState(std::FILE *file, uint32_t size, PS2Memory &memory, GS &gs, VU1Interpreter &vu1)
    {
        std::vector<uint8_t> state(size);
        return std::fread(state.data(), 1, size, file) == size && Access::load(state, memory, gs, vu1);
    }
}
