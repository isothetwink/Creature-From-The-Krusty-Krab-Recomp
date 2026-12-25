// Recompiles VU1 microcode to x64.
//
// The interpreter in ps2_vu1_core.cpp is the reference: it steps the pipelines
// cycle by cycle, which costs far more than the arithmetic. Everything it finds
// out at run time (stalls, which flag, Q or P value an instruction sees) is
// known once the pipeline state at the start of a block is known, so blocks are
// compiled per entry address *and* entry pipeline state, and link straight to
// each other. A program that uses something this file does not implement is
// finished by the interpreter.
//
// Deliberate differences from the interpreter:
//  - XGKICK sends its packet at once instead of two cycles per quadword.
//  - The MAC underflow flag is not produced (underflow still sets zero).
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_jit.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <vector>

#if defined(_WIN32) && defined(_M_X64)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <intrin.h>
#include <windows.h>

namespace
{
    constexpr uint32_t kPairs = 2048u;
    constexpr uint32_t kMaxBlockPairs = 96u;
    constexpr size_t kArenaSize = 64u << 20;

    // Everything the generated code addresses besides VU1State and VU memory.
    struct alignas(16) Context
    {
        uint32_t absMask[4] = {0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu};
        uint32_t signMask[4] = {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u};
        uint32_t maxFloat[4] = {0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu};
        uint32_t minFloat[4] = {0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu};
        uint32_t maxDenormal[4] = {0x007FFFFFu, 0x007FFFFFu, 0x007FFFFFu, 0x007FFFFFu};
        float zero[4] = {0, 0, 0, 0};
        float one[4] = {1, 1, 1, 1};
        float intLimit[4] = {2147483648.0f, 2147483648.0f, 2147483648.0f, 2147483648.0f};
        float toFixed[3][4] = {{16, 16, 16, 16}, {4096, 4096, 4096, 4096}, {32768, 32768, 32768, 32768}};
        float fromFixed[3][4] = {{1 / 16.f, 1 / 16.f, 1 / 16.f, 1 / 16.f}, {1 / 4096.f, 1 / 4096.f, 1 / 4096.f, 1 / 4096.f}, {1 / 32768.f, 1 / 32768.f, 1 / 32768.f, 1 / 32768.f}};
        // Results still in flight when a block ends, oldest first.
        uint32_t macPending[4]{};
        uint32_t clipPending[4]{};
        float qPending = 0;
        float pPending[2]{};
        int32_t viBackup = 0;
        // Results produced inside a block.
        float qLocal[2]{};
        float pLocal[4]{};
        uint32_t macLocal[kMaxBlockPairs + 2]{};
        uint32_t clipLocal[kMaxBlockPairs + 2]{};
        int32_t cyclesLeft = 0;
        uint32_t exitId = 0;
        uint32_t exitPc = 0;
        // Used by the helpers.
        uint8_t *data = nullptr;
        PS2Memory *memory = nullptr;
        GS *gs = nullptr;
        uint32_t hostCsr = 0;
        uint32_t vuCsr = 0;
    };

    enum ExitReason : uint32_t
    {
        ExitDone,
        ExitLink,
        ExitRegister,
        ExitBudget
    };

    // Pipeline contents at a block boundary, in cycles still to go.
    struct Pipe
    {
        uint8_t vf[32][4]{};
        uint8_t vi[16]{};
        uint8_t q = 0;
        uint8_t p[2]{};
        uint8_t efu = 0;
        uint8_t macCount = 0;
        uint8_t mac[4]{};
        uint8_t clipCount = 0;
        uint8_t clip[4]{};
        uint8_t backup = 0; // VI register whose previous value the next pair's branch reads
        uint8_t pad = 0;
        bool operator==(const Pipe &o) const { return std::memcmp(this, &o, sizeof(Pipe)) == 0; }
    };
    static_assert(sizeof(Pipe) == 160u);

    uint64_t hashBytes(const void *data, size_t size)
    {
        const auto *p = static_cast<const uint8_t *>(data);
        uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full;
        for (size_t i = 0; i + 16u <= size; i += 16u)
        {
            uint64_t x, y;
            std::memcpy(&x, p + i, 8u);
            std::memcpy(&y, p + i + 8u, 8u);
            a = _mm_crc32_u64(a, x) * 0x9E3779B97F4A7C15ull + (b ^ y);
            b = (b ^ x) * 0xFF51AFD7ED558CCDull + (a >> 29);
        }
        return a ^ (b >> 32) ^ (b << 11);
    }

    struct PipeHash
    {
        size_t operator()(const Pipe &p) const { return static_cast<size_t>(hashBytes(&p, sizeof(p))); }
    };

    // The same for the whole microprogram memory, which changes many times per picture; `size` in steps of 128 bytes.
    uint64_t hashCode(const uint8_t *code, size_t size)
    {
        __m256i sum[4], key[4];
        for (int i = 0; i < 4; ++i)
        {
            key[i] = _mm256_setr_epi64x(0x9E3779B97F4A7C15ll * (2 * i + 1), 0x165667B19E3779F9ll * (2 * i + 1), 0x27D4EB2F165667C5ll * (2 * i + 1), 0x2545F4914F6CDD1Dll * (2 * i + 1));
            sum[i] = key[i];
        }
        const __m256i step = _mm256_set1_epi64x(0x61C8864680B583EBll);
        for (size_t at = 0; at + 128u <= size; at += 128u)
            for (int i = 0; i < 4; ++i)
            {
                const __m256i data = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(code + at) + i), mixed = _mm256_xor_si256(data, key[i]);
                key[i] = _mm256_add_epi64(key[i], step); // so that it matters where something is
                sum[i] = _mm256_add_epi64(_mm256_add_epi64(sum[i], _mm256_shuffle_epi32(data, 0x4E)), _mm256_mul_epu32(mixed, _mm256_srli_epi64(mixed, 32)));
            }
        alignas(32) uint8_t all[128];
        for (int i = 0; i < 4; ++i)
            _mm256_store_si256(reinterpret_cast<__m256i *>(all) + i, sum[i]);
        _mm256_zeroupper();
        return hashBytes(all, sizeof(all));
    }

    struct Unsupported
    {
        uint32_t pc;
    };

    enum Gpr
    {
        RAX = 0,
        RCX = 1,
        RDX = 2,
        RBX = 3,
        RSP = 4,
        RBP = 5,
        R12 = 12,
        R13 = 13
    };

    struct Mem
    {
        int base;
        int32_t disp;
        int index = -1;
    };

    class Assembler
    {
    public:
        uint8_t *cur = nullptr;

        void u8(uint32_t v) { *cur++ = static_cast<uint8_t>(v); }
        void u32(uint32_t v)
        {
            std::memcpy(cur, &v, 4u);
            cur += 4;
        }
        void u64(uint64_t v)
        {
            std::memcpy(cur, &v, 8u);
            cur += 8;
        }

        void modrm(int reg, const Mem &m)
        {
            const int r = (reg & 7) << 3;
            const bool sib = m.index >= 0 || (m.base & 7) == 4;
            const int rm = sib ? 4 : (m.base & 7);
            const int mod = m.disp == 0 && (m.base & 7) != 5 ? 0 : (m.disp >= -128 && m.disp <= 127 ? 1 : 2);
            u8((mod << 6) | r | rm);
            if (sib)
                u8(((m.index >= 0 ? (m.index & 7) : 4) << 3) | (m.base & 7));
            if (mod == 1)
                u8(static_cast<uint32_t>(m.disp));
            else if (mod == 2)
                u32(static_cast<uint32_t>(m.disp));
        }
        void modrm(int reg, int rm) { u8(0xC0 | ((reg & 7) << 3) | (rm & 7)); }

        void rex(int reg, int index, int base, bool wide = false, bool force = false)
        {
            const int v = (wide ? 8 : 0) | (reg >= 8 ? 4 : 0) | (index >= 8 ? 2 : 0) | (base >= 8 ? 1 : 0);
            if (v || force)
                u8(0x40 | v);
        }
        // op reg32, [mem] and friends; op may carry a 0F prefix in its second byte.
        void gm(uint32_t op, int reg, const Mem &m, bool op16 = false, bool wide = false)
        {
            if (op16)
                u8(0x66);
            rex(reg, m.index, m.base, wide);
            if (op > 0xFFu)
                u8(op >> 8);
            u8(op);
            modrm(reg, m);
        }
        void gr(uint32_t op, int reg, int rm)
        {
            rex(reg, -1, rm);
            if (op > 0xFFu)
                u8(op >> 8);
            u8(op);
            modrm(reg, rm);
        }
        void load(int reg, const Mem &m) { gm(0x8B, reg, m); }
        void store(const Mem &m, int reg) { gm(0x89, reg, m); }
        void storeImm(const Mem &m, uint32_t imm)
        {
            gm(0xC7, 0, m);
            u32(imm);
        }
        void movImm(int reg, uint32_t imm)
        {
            rex(0, -1, reg);
            u8(0xB8 | (reg & 7));
            u32(imm);
        }
        void movImm64(int reg, uint64_t imm)
        {
            rex(0, -1, reg, true);
            u8(0xB8 | (reg & 7));
            u64(imm);
        }
        // ext: 0 add, 1 or, 4 and, 5 sub, 7 cmp
        void aluImm(int ext, int reg, uint32_t imm)
        {
            rex(0, -1, reg);
            const auto s = static_cast<int32_t>(imm);
            const bool imm8 = s >= -128 && s <= 127;
            u8(imm8 ? 0x83 : 0x81);
            modrm(ext, reg);
            imm8 ? u8(imm) : u32(imm);
        }
        void shl(int reg, int n)
        {
            rex(0, -1, reg);
            u8(0xC1);
            modrm(4, reg);
            u8(static_cast<uint32_t>(n));
        }
        void cwde() { u8(0x98); } // eax = sign extended ax

        // VEX.128 encodings. pp: 0 none, 1 66, 2 F3, 3 F2. map: 1 0F, 2 0F38, 3 0F3A.
        void vexPrefix(int map, int pp, int reg, int vvvv, int index, int base)
        {
            const bool r = reg >= 8, x = index >= 8, b = base >= 8;
            if (!x && !b && map == 1)
            {
                u8(0xC5);
                u8((r ? 0 : 0x80) | ((~vvvv & 15) << 3) | pp);
            }
            else
            {
                u8(0xC4);
                u8((r ? 0 : 0x80) | (x ? 0 : 0x40) | (b ? 0 : 0x20) | map);
                u8(((~vvvv & 15) << 3) | pp);
            }
        }
        void v(int map, int pp, uint32_t op, int reg, int vvvv, int rm)
        {
            vexPrefix(map, pp, reg, vvvv, 0, rm);
            u8(op);
            modrm(reg, rm);
        }
        void v(int map, int pp, uint32_t op, int reg, int vvvv, const Mem &m)
        {
            vexPrefix(map, pp, reg, vvvv, m.index, m.base);
            u8(op);
            modrm(reg, m);
        }
    };

    int blendImm(int dest) // DEST order (x = 8) to blend order (x = 1)
    {
        return ((dest & 8) >> 3) | ((dest & 4) >> 1) | ((dest & 2) << 1) | ((dest & 1) << 3);
    }

    enum class Op : uint8_t
    {
        Nop,
        Add,
        Sub,
        Madd,
        Msub,
        Mul,
        Max,
        Mini,
        Opmsub,
        Opmula,
        Itof,
        Ftoi,
        Abs,
        Clip,
        Bad
    };
    enum class Src : uint8_t
    {
        Lane,
        Vector,
        Q,
        I
    };
    struct Upper
    {
        Op op = Op::Bad;
        Src src = Src::Vector;
        bool acc = false;
        int lane = 0;
        int fd = 0;
        bool fmac() const { return op >= Op::Add && op <= Op::Opmula && op != Op::Max && op != Op::Mini; }
    };

    Upper decodeUpper(uint32_t u)
    {
        static constexpr Op groups[7] = {Op::Add, Op::Sub, Op::Madd, Op::Msub, Op::Max, Op::Mini, Op::Mul};
        Upper r;
        uint32_t op = u & 63u;
        r.fd = FD(u);
        if (op >= 0x3Cu)
        {
            op = (u & 3u) | ((u >> 4) & 0x7Cu);
            if (op >= 0x10u && op <= 0x17u)
            {
                r.op = op < 0x14u ? Op::Itof : Op::Ftoi;
                r.lane = static_cast<int>(op & 3u);
                r.fd = FT(u);
                return r;
            }
            if (op == 0x1Du)
            {
                r.op = Op::Abs;
                r.fd = FT(u);
                return r;
            }
            if (op == 0x1Fu)
            {
                r.op = Op::Clip;
                return r;
            }
            if (op == 0x2Fu || op == 0x30u)
            {
                r.op = Op::Nop;
                return r;
            }
            if (op == 0x2Bu || op > 0x2Eu)
                return r;
            r.acc = true;
            if (op == 0x2Eu)
            {
                r.op = Op::Opmula;
                return r;
            }
        }
        else if (op > 0x2Fu)
            return r;
        r.lane = static_cast<int>(op & 3u);
        if (op < 0x1Cu)
        {
            r.op = groups[op >> 2];
            r.src = Src::Lane;
            return r;
        }
        static constexpr struct
        {
            Op op;
            Src src;
        } table[0x14] = {
            {Op::Mul, Src::Q}, {Op::Max, Src::I}, {Op::Mul, Src::I}, {Op::Mini, Src::I}, {Op::Add, Src::Q}, {Op::Madd, Src::Q}, {Op::Add, Src::I}, {Op::Madd, Src::I}, {Op::Sub, Src::Q}, {Op::Msub, Src::Q}, {Op::Sub, Src::I}, {Op::Msub, Src::I}, {Op::Add, Src::Vector}, {Op::Madd, Src::Vector}, {Op::Mul, Src::Vector}, {Op::Max, Src::Vector}, {Op::Sub, Src::Vector}, {Op::Msub, Src::Vector}, {Op::Opmsub, Src::Vector}, {Op::Mini, Src::Vector}};
        r.op = table[op - 0x1Cu].op;
        r.src = table[op - 0x1Cu].src;
        return r;
    }

    int lowerSpecial(uint32_t l) // -1 when not a "lower special" instruction
    {
        return (l >> 25) == 0x40u && (l & 0x3Cu) == 0x3Cu ? static_cast<int>((l & 3u) | ((l >> 4) & 0x7Cu)) : -1;
    }
    bool isNopLower(uint32_t l) { return l == 0u || l == 0x8000033Cu; }
    bool isConditionalBranch(uint32_t l)
    {
        const uint32_t op = l >> 25;
        return op == 0x28u || op == 0x29u || (op >= 0x2Cu && op <= 0x2Fu);
    }
    bool isBranch(uint32_t l)
    {
        const uint32_t op = l >> 25;
        return op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u || isConditionalBranch(l);
    }
}

class Vu1Jit
{
    using Pair = VU1Interpreter::DecodedInstructionPair;
    using Usage = VU1Interpreter::InstructionUsage;

    struct Key
    {
        uint32_t pc;
        uint32_t pipe;
        bool operator==(const Key &) const = default;
    };
    struct KeyHash
    {
        size_t operator()(const Key &k) const { return (static_cast<size_t>(k.pipe) << 11) ^ k.pc; }
    };
    struct Image
    {
        std::vector<uint8_t> code;
        std::vector<Pair> pairs;
        std::unordered_map<Key, uint8_t *, KeyHash> blocks;
        std::unordered_map<Pipe, uint32_t, PipeHash> pipeIds;
        std::vector<Pipe> pipes;
        std::unordered_map<uint32_t, std::unique_ptr<uint8_t *[]>> registerTables;
        std::vector<int8_t> macLive;
        std::vector<uint8_t *> starts; // the block for a start at each place
        bool interpret = false;
    };
    struct Exit
    {
        Image *image;
        uint32_t pc;
        uint32_t pipe;
        uint8_t *site; // rel32 to patch, or null for a register jump
    };

public:
    static Vu1Jit &instance()
    {
        static Vu1Jit jit;
        return jit;
    }

    bool available() const { return m_arena != nullptr; }

    // True when the program ran to its end (or out of budget). False hands the
    // rest over to the interpreter, starting at m_state.pc.
    bool run(VU1Interpreter &vu, const uint8_t *code, uint8_t *data, GS &gs, PS2Memory *memory, uint32_t maxCycles)
    {
        VU1State &state = vu.m_state;
        // FBRST may enable D/T halts; instructions carrying those bits are never compiled.
        if ((state.pc & 7u) != 0u)
            return false;
        Image &image = selectImage(vu, code, memory);
        if (image.interpret)
            return false;
        if (m_arenaEnd - m_asm.cur < (1 << 20))
        {
            resetAll();
            return run(vu, code, data, gs, memory, maxCycles);
        }

        m_ctx.data = data;
        m_ctx.memory = memory;
        m_ctx.gs = &gs;
        m_ctx.cyclesLeft = static_cast<int32_t>(maxCycles);
        m_ctx.hostCsr = _mm_getcsr();
        m_ctx.vuCsr = 0x1F80u | 0x6000u | 0x8040u; // toward zero, flush denormals

        uint32_t pc = (state.pc >> 3) & (kPairs - 1u);
        uint8_t *&start = image.starts[pc];
        if (!start)
            start = block(vu, image, pc, pipeId(image, normalize(image, pc, Pipe{})));
        uint8_t *entry = start;
        bool finished = false;
        while (entry)
        {
            _mm_setcsr(m_ctx.vuCsr);
            const uint32_t reason = m_enter(&m_ctx, &state, data, entry);
            _mm_setcsr(m_ctx.hostCsr);
            if (reason == ExitDone || reason == ExitBudget)
            {
                finished = true;
                break;
            }
            const Exit exit = m_exits[m_ctx.exitId];
            if (reason == ExitLink)
            {
                pc = exit.pc;
                entry = block(vu, image, pc, exit.pipe);
                if (entry)
                {
                    const auto rel = static_cast<int32_t>(entry - (exit.site + 4));
                    std::memcpy(exit.site, &rel, 4u);
                }
            }
            else
            {
                pc = m_ctx.exitPc;
                const uint32_t id = pipeId(image, normalize(image, pc, image.pipes[exit.pipe]));
                entry = block(vu, image, pc, id);
                if (entry)
                    image.registerTables[exit.pipe][pc] = entry;
            }
        }
        const auto used = static_cast<uint32_t>(static_cast<int32_t>(maxCycles) - m_ctx.cyclesLeft);
        vu.m_cycle += used;
        state.cycles = vu.m_cycle;
        if (!finished)
        {
            state.pc = pc * 8u;
            vu.m_workingClip = state.clip;
        }
        return finished;
    }

private:
    using EnterFn = uint32_t (*)(Context *, VU1State *, uint8_t *, uint8_t *);

    Context m_ctx;
    Assembler m_asm;
    uint8_t *m_arena = nullptr;
    uint8_t *m_arenaEnd = nullptr;
    uint8_t *m_blocksStart = nullptr;
    uint8_t *m_epilogue = nullptr;
    EnterFn m_enter = nullptr;
    std::unordered_map<uint64_t, std::unique_ptr<Image>> m_images;
    std::vector<Exit> m_exits;
    Image *m_image = nullptr;
    const PS2Memory *m_imageMemory = nullptr;
    uint64_t m_imageGeneration = 0;

    Vu1Jit()
    {
        int regs[4];
        __cpuidex(regs, 7, 0);
        if ((regs[1] & (1 << 5)) == 0) // AVX2
            return;
        m_arena = static_cast<uint8_t *>(VirtualAlloc(nullptr, kArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!m_arena)
            return;
        m_arenaEnd = m_arena + kArenaSize;
        m_asm.cur = m_arena;
        emitGlue();
        m_blocksStart = m_asm.cur;
    }

    void resetAll()
    {
        m_images.clear();
        m_exits.clear();
        m_image = nullptr;
        m_asm.cur = m_blocksStart;
    }

    void emitGlue()
    {
        Assembler &a = m_asm;
        m_enter = reinterpret_cast<EnterFn>(a.cur);
        for (int r : {0x53, 0x55, 0x56, 0x57}) // rbx rbp rsi rdi
            a.u8(r);
        for (int r = 4; r < 8; ++r) // r12-r15
        {
            a.u8(0x41);
            a.u8(0x50 | r);
        }
        a.u8(0x48), a.u8(0x81), a.u8(0xEC), a.u32(200); // sub rsp, 200
        for (int i = 6; i < 16; ++i)
            a.v(1, 0, 0x29, i, 0, Mem{RSP, 32 + (i - 6) * 16});
        a.u8(0x48), a.u8(0x89), a.u8(0xCB);                       // mov rbx, rcx
        a.u8(0x48), a.u8(0x8D), a.u8(0xAA), a.u32(128);           // lea rbp, [rdx + 128]
        a.u8(0x4D), a.u8(0x89), a.u8(0xC4);                       // mov r12, r8
        a.u8(0x41), a.u8(0xFF), a.u8(0xE1);                       // jmp r9
        m_epilogue = a.cur;
        for (int i = 6; i < 16; ++i)
            a.v(1, 0, 0x28, i, 0, Mem{RSP, 32 + (i - 6) * 16});
        a.u8(0x48), a.u8(0x81), a.u8(0xC4), a.u32(200);
        for (int r = 7; r >= 4; --r)
        {
            a.u8(0x41);
            a.u8(0x58 | r);
        }
        for (int r : {0x5F, 0x5E, 0x5D, 0x5B})
            a.u8(r);
        a.u8(0xC3);
    }

    Image &selectImage(VU1Interpreter &vu, const uint8_t *code, PS2Memory *memory)
    {
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (m_image && m_imageMemory == memory && m_imageGeneration == generation)
            return *m_image;
        auto &slot = m_images[hashCode(code, PS2_VU1_CODE_SIZE)];
        if (!slot)
        {
            slot = std::make_unique<Image>();
            slot->code.assign(code, code + PS2_VU1_CODE_SIZE);
            slot->pairs.resize(kPairs);
            slot->macLive.assign(kPairs, -1);
            slot->starts.assign(kPairs, nullptr);
            for (uint32_t i = 0; i < kPairs; ++i)
                slot->pairs[i] = vu.decodeInstructionPair(code, i * 8u);
        }
        m_image = slot.get();
        m_imageMemory = memory;
        m_imageGeneration = generation;
        return *m_image;
    }

    static uint32_t pipeId(Image &image, const Pipe &pipe)
    {
        const auto [it, fresh] = image.pipeIds.try_emplace(pipe, static_cast<uint32_t>(image.pipes.size()));
        if (fresh)
            image.pipes.push_back(pipe);
        return it->second;
    }

    static bool writesMac(const Pair &p)
    {
        return decodeUpper(p.upper).fmac() && DEST(p.upper) != 0u;
    }
    static bool readsMac(const Pair &p)
    {
        const uint32_t op = p.lower >> 25;
        return !p.iBit && (op == 0x18u || op == 0x1Au || op == 0x1Bu);
    }

    // Can the MAC flags visible (or in flight) at pc still be read?
    static bool macLive(Image &image, uint32_t start)
    {
        int8_t &memo = image.macLive[start];
        if (memo >= 0)
            return memo != 0;
        struct Item
        {
            uint32_t pc;
            int left; // pairs until a newer result has certainly replaced the flags
        };
        std::vector<Item> work{{start, -1}};
        std::vector<int8_t> seen(kPairs, -2);
        bool live = false;
        while (!work.empty() && !live)
        {
            auto [pc, left] = work.back();
            work.pop_back();
            int slot = 0; // 1 while in the delay slot
            std::vector<uint32_t> targets;
            bool ends = false;
            for (;;)
            {
                if (left == 0)
                    break;
                const Pair &p = image.pairs[pc];
                if (slot == 0)
                {
                    const int budget = left < 0 ? 127 : left;
                    if (seen[pc] >= budget)
                        break;
                    seen[pc] = static_cast<int8_t>(budget);
                }
                if (readsMac(p))
                {
                    live = true;
                    break;
                }
                if (left > 0)
                    --left;
                if (left < 0 && writesMac(p))
                    left = 4;
                const bool last = slot == 1;
                if (!last && !p.iBit && isBranch(p.lower))
                {
                    const uint32_t op = p.lower >> 25;
                    if (op == 0x24u || op == 0x25u)
                    {
                        live = true; // unknown target
                        break;
                    }
                    targets.push_back((pc + 1u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(p.lower)))) & (kPairs - 1u));
                    if (isConditionalBranch(p.lower))
                        targets.push_back((pc + 2u) & (kPairs - 1u));
                    slot = 1;
                }
                else if (!last && p.eBit)
                {
                    ends = true;
                    slot = 1;
                }
                else if (last)
                {
                    if (!ends)
                        for (uint32_t t : targets)
                            work.push_back({t, left});
                    break;
                }
                pc = (pc + 1u) & (kPairs - 1u);
            }
        }
        memo = live ? 1 : 0;
        return live;
    }

    static bool branchReads(const Pair &p, uint8_t reg)
    {
        if (reg == 0u || p.iBit || !isConditionalBranch(p.lower))
            return false;
        const uint32_t op = p.lower >> 25;
        return VIS(p.lower) == reg || (op <= 0x29u && VIT(p.lower) == reg);
    }

    // Drops whatever the code at pc cannot observe, so fewer variants are needed.
    static Pipe normalize(Image &image, uint32_t pc, Pipe pipe)
    {
        if (!branchReads(image.pairs[pc], pipe.backup))
            pipe.backup = 0;
        if (pipe.macCount != 0u && !macLive(image, pc))
        {
            pipe.macCount = 0;
            std::memset(pipe.mac, 0, sizeof(pipe.mac));
        }
        return pipe;
    }

    uint8_t *block(VU1Interpreter &vu, Image &image, uint32_t pc, uint32_t pipe)
    {
        const auto it = image.blocks.find(Key{pc, pipe});
        if (it != image.blocks.end())
            return it->second;
        uint8_t *const start = m_asm.cur;
        const size_t exits = m_exits.size();
        try
        {
            Compiler c(*this, vu, image, pc, image.pipes[pipe]);
            c.compile();
            image.blocks.emplace(Key{pc, pipe}, start);
            return start;
        }
        catch (const Unsupported &u)
        {
            m_asm.cur = start;
            m_exits.resize(exits);
            image.interpret = true;
            std::cerr << "[VU1] microcode pair 0x" << std::hex << u.pc << " (" << image.pairs[u.pc].upper << ' ' << image.pairs[u.pc].lower
                      << std::dec << ") needs the interpreter" << std::endl;
            return nullptr;
        }
    }

    // XGKICK: walk the GIF tags and hand the packet over.
    static void kick(Context *ctx, uint32_t vi) noexcept
    {
        _mm_setcsr(ctx->hostCsr);
        const uint8_t *data = ctx->data;
        const uint32_t start = (vi * 16u) & (PS2_VU1_DATA_SIZE - 1u);
        uint32_t size = 0;
        bool eop = false;
        while (!eop && size < 0x10000u)
        {
            uint64_t tag;
            std::memcpy(&tag, data + ((start + size) & (PS2_VU1_DATA_SIZE - 1u)), 8u);
            const auto nloop = static_cast<uint32_t>(tag & 0x7FFFu);
            const auto format = static_cast<uint32_t>((tag >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>(tag >> 60);
            nreg = nreg == 0u ? 16u : nreg;
            size += 16u + (format == 0u ? nloop * nreg * 16u : format == 1u ? ((nloop * nreg + 1u) & ~1u) * 8u
                                                                           : nloop * 16u);
            eop = ((tag >> 15) & 1u) != 0u;
        }
        if (eop && size <= 0x10000u)
        {
            try
            {
                const uint8_t *packet = data + start;
                static thread_local std::vector<uint8_t> wrapped;
                if (start + size > PS2_VU1_DATA_SIZE)
                {
                    wrapped.resize(size);
                    for (uint32_t i = 0; i < size; i += 16u)
                        std::memcpy(wrapped.data() + i, data + ((start + i) & (PS2_VU1_DATA_SIZE - 1u)), 16u);
                    packet = wrapped.data();
                }
                if (ctx->memory)
                    ctx->memory->submitGifPacket(GifPathId::Path1, packet, size);
                else if (ctx->gs)
                    ctx->gs->processGIFPacket(packet, size);
            }
            catch (const std::exception &e)
            {
                std::cerr << "[VU1] XGKICK failed: " << e.what() << std::endl;
            }
        }
        _mm_setcsr(ctx->vuCsr);
    }

    class Compiler
    {
    public:
        Compiler(Vu1Jit &jit, VU1Interpreter &vu, Image &image, uint32_t pc, const Pipe &entry)
            : j(jit), a(jit.m_asm), image(image), start(pc), entry(entry)
        {
            (void)vu;
        }

        void compile()
        {
            schedule();
            emit();
        }

    private:
        enum class End : uint8_t
        {
            Fall,
            Jump,
            Conditional,
            Register,
            Program
        };
        struct Instance // one value of a delayed result (MAC, CLIP, Q or P)
        {
            int ready;
            Mem at;
            bool needed = false;
        };
        struct Step
        {
            const Pair *p;
            uint32_t pc;
            Upper up;
            int mac = -1, clip = -1, q = -1, pr = -1; // instance produced
            int seesMac = 0, seesClip = 0, seesQ = 0, seesP = 0;
            bool saveBackup = false;
            bool useBackup = false;
        };
        struct Reg
        {
            int id = -1; // 0-31 VF, 32 ACC, 64+ clamped copy
            bool dirty = false;
            int clean = 0; // lanes (DEST order) known not to hold an exponent of 255
            bool pinned = false;
            uint32_t use = 0;
        };

        Vu1Jit &j;
        Assembler &a;
        Image &image;
        uint32_t start;
        Pipe entry;
        std::vector<Step> steps;
        std::vector<Instance> macs, clips, qs, ps;
        End end = End::Fall;
        uint32_t target = 0, next = 0;
        int cycles = 0;
        Pipe out;
        bool macOut = false;
        Reg regs[16];
        uint32_t clock = 0;

        static constexpr int kFirst = 3; // xmm0-2 are scratch
        static constexpr int kAcc = 32;
        static constexpr int kClamped = 64;

        static Mem ctx(size_t offset) { return Mem{RBX, static_cast<int32_t>(offset)}; }
        static Mem st(size_t offset) { return Mem{RBP, static_cast<int32_t>(offset) - 128}; }
        static Mem vi(int r) { return st(offsetof(VU1State, vi) + static_cast<size_t>(r) * 4u); }
        static Mem vf(int id) { return id == kAcc ? st(offsetof(VU1State, acc)) : st(static_cast<size_t>(id) * 16u); }

        static int visible(const std::vector<Instance> &list, int t)
        {
            int v = 0;
            for (size_t i = 1; i < list.size(); ++i)
                if (list[i].ready <= t)
                    v = static_cast<int>(i);
            return v;
        }

        // ---- timing -----------------------------------------------------------
        void schedule()
        {
            int vfReady[32][4], viReady[16];
            for (int r = 0; r < 32; ++r)
                for (int c = 0; c < 4; ++c)
                    vfReady[r][c] = entry.vf[r][c];
            for (int r = 0; r < 16; ++r)
                viReady[r] = entry.vi[r];
            int efuReady = entry.efu;
            macs.push_back({-1000, st(offsetof(VU1State, mac))});
            for (int i = 0; i < entry.macCount; ++i)
                macs.push_back({entry.mac[i], ctx(offsetof(Context, macPending) + i * 4u)});
            clips.push_back({-1000, st(offsetof(VU1State, clip))});
            for (int i = 0; i < entry.clipCount; ++i)
                clips.push_back({entry.clip[i], ctx(offsetof(Context, clipPending) + i * 4u)});
            qs.push_back({-1000, st(offsetof(VU1State, q))});
            if (entry.q)
                qs.push_back({entry.q, ctx(offsetof(Context, qPending))});
            ps.push_back({-1000, st(offsetof(VU1State, p))});
            for (int i = 0; i < 2; ++i)
                if (entry.p[i])
                    ps.push_back({entry.p[i], ctx(offsetof(Context, pPending) + i * 4u)});

            int t = 0, qCount = 0, pCount = 0;
            uint32_t pc = start;
            bool delay = false;
            uint8_t backup = entry.backup;
            for (;;)
            {
                const Pair &p = image.pairs[pc];
                Step s{&p, pc, decodeUpper(p.upper)};
                if (p.upperUsage.reserved || p.lowerUsage.reserved || s.up.op == Op::Bad || p.dBit || p.tBit)
                    throw Unsupported{pc};
                const uint32_t opHi = p.lower >> 25;
                const int special = p.iBit ? -1 : lowerSpecial(p.lower);
                if (!p.iBit && !isNopLower(p.lower))
                {
                    if (opHi >= 0x14u && opHi <= 0x17u) // status flags
                        throw Unsupported{pc};
                    if (special >= 0x40 && special <= 0x43) // random numbers
                        throw Unsupported{pc};
                    if (special >= 0x70 && special != 0x71 && special != 0x7B) // EFU
                        throw Unsupported{pc};
                }
                const bool branch = !p.iBit && isBranch(p.lower);
                if (delay && (branch || p.eBit))
                    throw Unsupported{pc};
                if (branch && p.eBit)
                    throw Unsupported{pc};

                int ready = t;
                for (const Usage *u : {&p.upperUsage, &p.lowerUsage})
                {
                    for (uint32_t i = 0; i < u->vfReadCount; ++i)
                        for (int c = 0; c < 4; ++c)
                            if (u->vfRead[i].lanes & (8u >> c))
                                ready = std::max(ready, vfReady[u->vfRead[i].reg][c]);
                    for (int r = 1; r < 16; ++r)
                        if (u->viRead & (1u << r))
                            ready = std::max(ready, viReady[r]);
                }
                if (p.lowerUsage.pipeline == VU1Interpreter::PipelineFdiv && qs.back().ready > ready) // DIV and WAITQ
                    ready = qs.back().ready;
                if (p.lowerUsage.pipeline == VU1Interpreter::PipelineEfu)
                    ready = std::max(ready, efuReady);
                if (p.lowerUsage.waitP)
                    ready = std::max(ready, ps.back().ready);
                t = ready;

                s.seesMac = visible(macs, t);
                s.seesClip = visible(clips, t);
                s.seesQ = visible(qs, t);
                s.seesP = visible(ps, t);
                if (readsMac(p))
                    macs[s.seesMac].needed = true;
                if (s.up.fmac() && DEST(p.upper) != 0u)
                {
                    s.mac = static_cast<int>(macs.size());
                    macs.push_back({t + 4, ctx(offsetof(Context, macLocal) + steps.size() * 4u)});
                }
                if (s.up.op == Op::Clip || (!p.iBit && opHi == 0x11u))
                {
                    s.clip = static_cast<int>(clips.size());
                    clips.push_back({t + 4, ctx(offsetof(Context, clipLocal) + steps.size() * 4u)});
                }
                if (special >= 0x38 && special <= 0x3A)
                {
                    s.q = static_cast<int>(qs.size());
                    qs.push_back({t + static_cast<int>(p.lowerUsage.latency), ctx(offsetof(Context, qLocal) + (qCount++ & 1) * 4u)});
                }
                if (special == 0x71)
                {
                    s.pr = static_cast<int>(ps.size());
                    ps.push_back({t + static_cast<int>(p.lowerUsage.latency), ctx(offsetof(Context, pLocal) + (pCount++ & 3) * 4u)});
                    efuReady = t + p.lowerUsage.latency - 1;
                }

                s.useBackup = backup != 0u && branchReads(p, backup);
                backup = 0;
                const uint16_t viWrite = p.lowerUsage.viWrite & 0xFFFEu;
                if (viWrite && p.lowerUsage.delaysNextBranchRead)
                {
                    unsigned long bit;
                    _BitScanForward(&bit, viWrite);
                    backup = static_cast<uint8_t>(bit);
                }

                const auto mark = [&](const Usage &u, bool skip)
                {
                    if (u.vfWrite.reg == 0u || skip)
                        return;
                    const int latency = u.vfLatency ? u.vfLatency : u.latency;
                    for (int c = 0; c < 4; ++c)
                        if (u.vfWrite.lanes & (8u >> c))
                            vfReady[u.vfWrite.reg][c] = t + latency;
                };
                mark(p.lowerUsage, p.suppressedLowerVf == p.lowerUsage.vfWrite.reg);
                mark(p.upperUsage, false);
                for (int r = 1; r < 16; ++r)
                    if (viWrite & (1u << r))
                        viReady[r] = t + (p.lowerUsage.viLatency ? p.lowerUsage.viLatency : p.lowerUsage.latency);
                ++t;
                steps.push_back(s);

                if (delay)
                    break;
                if (branch)
                {
                    delay = true;
                    target = (pc + 1u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(p.lower)))) & (kPairs - 1u);
                    end = isConditionalBranch(p.lower) ? End::Conditional : (opHi == 0x24u || opHi == 0x25u) ? End::Register
                                                                                                             : End::Jump;
                }
                else if (p.eBit)
                {
                    delay = true;
                    end = End::Program;
                }
                pc = (pc + 1u) & (kPairs - 1u);
                if (!delay && steps.size() >= kMaxBlockPairs)
                    break;
            }
            next = (steps.back().pc + 1u) & (kPairs - 1u);
            if (end == End::Fall)
                target = next;
            cycles = t;

            // A pair saves the old VI value when the pair after it branches on it.
            for (size_t i = 0; i < steps.size(); ++i)
            {
                const uint16_t w = steps[i].p->lowerUsage.viWrite & 0xFFFEu;
                if (!w || !steps[i].p->lowerUsage.delaysNextBranchRead)
                    continue;
                if (i + 1u < steps.size())
                    steps[i].saveBackup = steps[i + 1u].useBackup;
                else
                    steps[i].saveBackup = end == End::Register || (end != End::Program && branchReads(image.pairs[target], backup)) ||
                                          (end == End::Conditional && branchReads(image.pairs[next], backup));
            }

            // Pipeline contents handed to the next block.
            for (int r = 1; r < 32; ++r)
                for (int c = 0; c < 4; ++c)
                    out.vf[r][c] = static_cast<uint8_t>(std::max(0, vfReady[r][c] - t));
            for (int r = 1; r < 16; ++r)
                out.vi[r] = static_cast<uint8_t>(std::max(0, viReady[r] - t));
            out.efu = static_cast<uint8_t>(std::max(0, efuReady - t));
            out.backup = backup;
            if (end == End::Program)
            {
                macs.back().needed = true;
                return;
            }
            macOut = end == End::Register || macLive(image, target) || (end == End::Conditional && macLive(image, next));
            const int v = visible(macs, t);
            if (macOut)
            {
                macs[v].needed = true;
                for (size_t i = v + 1; i < macs.size(); ++i)
                {
                    macs[i].needed = true;
                    out.mac[out.macCount++] = static_cast<uint8_t>(macs[i].ready - t);
                }
            }
            for (size_t i = visible(clips, t) + 1; i < clips.size(); ++i)
                out.clip[out.clipCount++] = static_cast<uint8_t>(clips[i].ready - t);
            if (qs.back().ready > t)
                out.q = static_cast<uint8_t>(qs.back().ready - t);
            int n = 0;
            for (size_t i = visible(ps, t) + 1; i < ps.size(); ++i)
                out.p[n++] = static_cast<uint8_t>(ps[i].ready - t);
        }

        // ---- register cache -----------------------------------------------------
        int find(int id) const
        {
            for (int r = kFirst; r < 16; ++r)
                if (regs[r].id == id)
                    return r;
            return -1;
        }
        void writeBack(int r)
        {
            if (regs[r].dirty)
                a.v(1, 0, 0x11, r, 0, vf(regs[r].id));
            regs[r].dirty = false;
        }
        int alloc()
        {
            int best = -1;
            for (int r = kFirst; r < 16; ++r)
            {
                if (regs[r].pinned)
                    continue;
                if (regs[r].id < 0)
                {
                    best = r;
                    break;
                }
                if (best < 0 || regs[r].use < regs[best].use)
                    best = r;
            }
            writeBack(best);
            regs[best] = Reg{};
            regs[best].pinned = true;
            regs[best].use = ++clock;
            return best;
        }
        int touch(int r)
        {
            regs[r].pinned = true;
            regs[r].use = ++clock;
            return r;
        }
        void unpin()
        {
            for (Reg &r : regs)
                r.pinned = false;
        }
        int raw(int id)
        {
            int r = find(id);
            if (r >= 0)
                return touch(r);
            r = alloc();
            a.v(1, 0, 0x10, r, 0, vf(id));
            regs[r].id = id;
            regs[r].clean = id == 0 || id == kAcc ? 15 : 0;
            return r;
        }
        // The register as an arithmetic operand: exponent 255 is an ordinary
        // large number on the VU and is clamped to the largest IEEE one.
        int operand(int id, int lanes)
        {
            const int r = find(id);
            if (r >= 0 && (regs[r].clean & lanes) == lanes)
                return touch(r);
            if (id == 0 || id == kAcc)
                return raw(id);
            int c = find(kClamped + id);
            if (c >= 0)
                return touch(c);
            if (r >= 0)
                touch(r);
            c = alloc();
            if (r >= 0)
                a.v(2, 1, 0x39, c, r, ctx(offsetof(Context, maxFloat))); // vpminsd
            else
            {
                a.v(1, 0, 0x10, c, 0, vf(id));
                a.v(2, 1, 0x39, c, c, ctx(offsetof(Context, maxFloat)));
            }
            a.v(2, 1, 0x3B, c, c, ctx(offsetof(Context, minFloat))); // vpminud
            regs[c].id = kClamped + id;
            regs[c].clean = 15;
            return c;
        }
        void commit(int id, int r, int dest, int clean)
        {
            const int old = find(id);
            const int copy = find(kClamped + id);
            if (dest != 15)
            {
                if (old >= 0)
                    a.v(3, 0x1, 0x0C, r, old, r), a.u8(blendImm(dest));
                else
                    a.v(3, 0x1, 0x0C, r, r, vf(id)), a.u8(blendImm(dest) ^ 15);
                clean = (clean & dest) | ((old >= 0 ? regs[old].clean : (id == kAcc ? 15 : 0)) & ~dest);
            }
            if (old >= 0)
                regs[old] = Reg{};
            if (copy >= 0)
                regs[copy] = Reg{};
            regs[r].id = id;
            regs[r].dirty = true;
            regs[r].clean = clean & 15;
        }

        // ---- upper instructions ---------------------------------------------------
        struct Result
        {
            int reg = -1;
            int id = 0;
            int dest = 0;
            int clean = 15;
        };

        int broadcast(const Step &s, int dest, int scratch, bool clamp)
        {
            const uint32_t u = s.p->upper;
            switch (s.up.src)
            {
            case Src::Vector:
                return clamp ? operand(FT(u), dest) : raw(FT(u));
            case Src::Lane:
            {
                const int r = clamp ? operand(FT(u), 8 >> s.up.lane) : raw(FT(u));
                if (s.up.lane == 0)
                    a.v(2, 1, 0x18, scratch, 0, r); // vbroadcastss
                else
                    a.v(3, 1, 0x04, scratch, 0, r), a.u8(s.up.lane * 0x55); // vpermilps
                return scratch;
            }
            case Src::Q:
                a.v(2, 1, 0x18, scratch, 0, qs[s.seesQ].at);
                return scratch;
            default:
                a.v(2, 1, 0x18, scratch, 0, st(offsetof(VU1State, i)));
                return scratch;
            }
        }

        Result upper(const Step &s)
        {
            const uint32_t u = s.p->upper;
            const int dest = DEST(u), fs = FS(u), ft = FT(u);
            Result res;
            if (s.up.op == Op::Nop)
                return res;
            if (s.up.op == Op::Clip)
            {
                if (!(s.p->iBit == false && (s.p->lower >> 25) == 0x11u)) // FCSET in the same pair wins
                    clip(s, fs, ft);
                return res;
            }
            if (dest == 0)
                return res;
            res.id = s.up.acc ? kAcc : s.up.fd;
            res.dest = dest;
            const bool flags = s.mac >= 0 && macs[s.mac].needed;
            if (res.id == 0 && !flags)
                return res;

            switch (s.up.op)
            {
            case Op::Add:
            case Op::Sub:
            case Op::Mul:
            case Op::Madd:
            case Op::Msub:
            {
                const int x = operand(fs, dest);
                const int y = broadcast(s, dest, 1, true);
                if (s.up.op == Op::Madd || s.up.op == Op::Msub)
                {
                    const int acc = operand(kAcc, dest);
                    res.reg = alloc();
                    a.v(1, 0, 0x59, 0, x, y);
                    a.v(1, 0, s.up.op == Op::Madd ? 0x58 : 0x5C, res.reg, acc, 0);
                }
                else
                {
                    res.reg = alloc();
                    a.v(1, 0, s.up.op == Op::Add ? 0x58 : s.up.op == Op::Sub ? 0x5C
                                                                            : 0x59,
                        res.reg, x, y);
                }
                break;
            }
            case Op::Opmula:
            case Op::Opmsub:
            {
                const int x = operand(fs, 14), y = operand(ft, 14);
                a.v(3, 1, 0x04, 0, 0, x), a.u8(0xC9); // yzx
                a.v(3, 1, 0x04, 1, 0, y), a.u8(0xD2); // zxy
                if (s.up.op == Op::Opmula)
                {
                    res.reg = alloc();
                    a.v(1, 0, 0x59, res.reg, 0, 1);
                }
                else
                {
                    const int acc = operand(kAcc, dest);
                    res.reg = alloc();
                    a.v(1, 0, 0x59, 0, 0, 1);
                    a.v(1, 0, 0x5C, res.reg, acc, 0);
                }
                if (dest & 1) // w is defined as zero
                    a.v(3, 1, 0x0C, res.reg, res.reg, ctx(offsetof(Context, zero))), a.u8(8);
                break;
            }
            case Op::Max:
            case Op::Mini:
            {
                // Sign-magnitude comparison of the raw bits; integers survive it.
                const int x = raw(fs);
                const int y = broadcast(s, dest, 1, false);
                const bool max = s.up.op == Op::Max;
                res.reg = alloc();
                const bool positive = fs == 0 || (ft == 0 && s.up.src != Src::I && s.up.src != Src::Q);
                a.v(2, 1, max ? 0x3D : 0x39, res.reg, x, y);
                if (!positive)
                {
                    a.v(2, 1, max ? 0x39 : 0x3D, 0, x, y);
                    a.v(1, 0, 0x54, 2, x, y);
                    a.v(3, 1, 0x4A, res.reg, res.reg, 0), a.u8(2 << 4); // vblendvps
                }
                res.clean = regs[x].clean & (s.up.src == Src::Vector ? regs[y].clean : 0);
                if (s.up.src == Src::I || (s.up.src == Src::Lane && ft == 0))
                    res.clean = regs[x].clean;
                break;
            }
            case Op::Abs:
            {
                const int x = raw(fs);
                res.reg = alloc();
                a.v(1, 0, 0x54, res.reg, x, ctx(offsetof(Context, absMask)));
                res.clean = regs[x].clean;
                break;
            }
            case Op::Itof:
            {
                const int x = raw(fs);
                res.reg = alloc();
                a.v(1, 0, 0x5B, res.reg, 0, x); // vcvtdq2ps
                if (s.up.lane)
                    a.v(1, 0, 0x59, res.reg, res.reg, ctx(offsetof(Context, fromFixed) + (s.up.lane - 1) * 16u));
                break;
            }
            case Op::Ftoi:
            {
                int x = operand(fs, dest);
                res.reg = alloc();
                if (s.up.lane)
                {
                    a.v(1, 0, 0x59, 0, x, ctx(offsetof(Context, toFixed) + (s.up.lane - 1) * 16u));
                    x = 0;
                }
                a.v(1, 2, 0x5B, 1, 0, x);                                             // vcvttps2dq
                a.v(1, 0, 0xC2, 2, x, ctx(offsetof(Context, intLimit))), a.u8(0x0D); // too large
                a.v(1, 0, 0x57, res.reg, 1, 2);                                       // 80000000 -> 7fffffff
                res.clean = 0;
                break;
            }
            default:
                throw Unsupported{s.pc};
            }
            if (flags)
                macFlags(res.reg, dest, macs[s.mac].at);
            return res;
        }

        void macFlags(int r, int dest, const Mem &slot)
        {
            a.v(3, 1, 0x04, 2, 0, r), a.u8(0x1B);                              // wzyx, flag order
            a.v(1, 0, 0x50, RAX, 0, 2);                                       // sign
            a.v(1, 0, 0xC2, 1, 2, ctx(offsetof(Context, zero))), a.u8(0);     // zero
            a.v(1, 0, 0x50, RCX, 0, 1);
            a.shl(RAX, 4);
            a.gr(0x0B, RAX, RCX);
            a.v(1, 0, 0x54, 2, 2, ctx(offsetof(Context, absMask)));
            a.v(1, 1, 0x76, 2, 2, ctx(offsetof(Context, maxFloat))); // overflow
            a.v(1, 0, 0x50, RCX, 0, 2);
            a.shl(RCX, 12);
            a.gr(0x0B, RAX, RCX);
            a.aluImm(4, RAX, static_cast<uint32_t>(dest) * 0x1111u);
            a.store(slot, RAX);
        }

        void clip(const Step &s, int fs, int ft)
        {
            const int x = raw(fs), w = raw(ft);
            a.v(1, 1, 0x70, 0, 0, w), a.u8(0xFF);
            a.v(1, 1, 0xDB, 0, 0, ctx(offsetof(Context, absMask)));
            a.v(2, 1, 0x3F, 0, 0, ctx(offsetof(Context, maxDenormal))); // vpmaxud
            a.v(1, 1, 0x66, 1, x, 0);                                   // beyond +w
            a.v(1, 1, 0xEF, 2, x, ctx(offsetof(Context, signMask)));
            a.v(1, 1, 0x66, 2, 2, 0); // beyond -w
            a.v(1, 1, 0x62, 0, 1, 2);
            a.v(1, 0, 0x50, RAX, 0, 0);
            a.v(1, 1, 0x6A, 1, 1, 2);
            a.v(1, 0, 0x50, RCX, 0, 1);
            a.aluImm(4, RCX, 3);
            a.shl(RCX, 4);
            a.gr(0x0B, RAX, RCX);
            a.load(RCX, clips[s.clip - 1].at);
            a.shl(RCX, 6);
            a.gr(0x0B, RAX, RCX);
            a.aluImm(4, RAX, 0xFFFFFFu);
            a.store(clips[s.clip].at, RAX);
        }

        // ---- lower instructions ---------------------------------------------------
        // Address of quadword vi[base] + imm; may leave the offset in rax.
        Mem address(int base, int imm)
        {
            if (base == 0)
                return Mem{R12, (imm & 0x3FF) * 16};
            a.load(RAX, vi(base));
            if (imm)
                a.aluImm(0, RAX, static_cast<uint32_t>(imm));
            a.shl(RAX, 4);
            a.aluImm(4, RAX, PS2_VU1_DATA_SIZE - 16u);
            return Mem{R12, 0, RAX};
        }
        void saveOld(const Step &s, int reg)
        {
            if (!s.saveBackup || reg == 0)
                return;
            a.load(RCX, vi(reg));
            a.store(ctx(offsetof(Context, viBackup)), RCX);
        }
        void setVi(const Step &s, int reg) // from eax
        {
            if (reg == 0)
                return;
            saveOld(s, reg);
            a.cwde();
            a.store(vi(reg), RAX);
        }
        void bump(const Step &s, int reg, int by)
        {
            if (reg == 0)
                return;
            a.load(RAX, vi(reg));
            if (s.saveBackup)
                a.store(ctx(offsetof(Context, viBackup)), RAX);
            a.aluImm(0, RAX, static_cast<uint32_t>(by));
            a.cwde();
            a.store(vi(reg), RAX);
        }
        void storeQuad(const Mem &m, int r, int dest)
        {
            if (dest == 15)
                a.v(1, 0, 0x11, r, 0, m);
            else if (dest == 8)
                a.v(1, 2, 0x11, r, 0, m);
            else if ((dest & (dest - 1)) == 0 && dest)
            {
                const int lane = dest == 4 ? 1 : dest == 2 ? 2
                                                           : 3;
                a.v(3, 1, 0x17, r, 0, Mem{m.base, m.disp + lane * 4, m.index}), a.u8(lane); // vextractps
            }
            else if (dest)
            {
                a.v(1, 0, 0x10, 0, 0, m);
                a.v(3, 1, 0x0C, 0, 0, r), a.u8(blendImm(dest));
                a.v(1, 0, 0x11, 0, 0, m);
            }
        }
        int loadQuad(const Mem &m)
        {
            const int r = alloc();
            a.v(1, 0, 0x10, r, 0, m);
            return r;
        }
        void flagToVi(const Step &s, int cc, int reg) // reg = condition ? 1 : 0
        {
            a.u8(0x0F), a.u8(0x90 | cc), a.u8(0xC0);  // setcc al
            a.u8(0x0F), a.u8(0xB6), a.u8(0xC0);       // movzx eax, al
            setVi(s, reg);
        }
        Mem branchVi(const Step &s, int reg)
        {
            if (s.useBackup && reg != 0 && reg == backupReg(s))
                return ctx(offsetof(Context, viBackup));
            return vi(reg);
        }
        int backupReg(const Step &s) const
        {
            if (&s == &steps[0])
                return entry.backup;
            unsigned long bit = 0;
            _BitScanForward(&bit, (&s - 1)->p->lowerUsage.viWrite & 0xFFFEu);
            return static_cast<int>(bit);
        }
        void scalar(int dst, int id, int lane)
        {
            const int r = operand(id, 8 >> lane);
            a.v(3, 1, 0x04, dst, 0, r), a.u8(lane * 0x55);
        }

        Result lower(const Step &s)
        {
            const uint32_t l = s.p->lower;
            Result res;
            if (isNopLower(l))
                return res;
            const int dest = DEST(l), it = VIT(l), is = VIS(l), id = VID(l), ft = FT(l), fs = FS(l);
            const int imm = IMM11(l);
            const bool keep = s.p->suppressedLowerVf == 0u; // the upper half writes the same register
            const auto result = [&](int r, int clean)
            {
                res = Result{r, ft, dest, clean};
            };
            switch (l >> 25)
            {
            case 0x00: // LQ
                if (ft && dest && keep)
                    result(loadQuad(address(is, imm)), 0);
                return res;
            case 0x01: // SQ
            {
                const int r = raw(fs);
                storeQuad(address(it, imm), r, dest);
                return res;
            }
            case 0x04: // ILW
            case 0x05: // ISW
            {
                const bool isLoad = (l >> 25) == 4u;
                Mem m = address(is, imm);
                integerMemory(s, m, isLoad, it, dest);
                return res;
            }
            case 0x08: // IADDIU
            case 0x09: // ISUBIU
            {
                const int value = static_cast<int16_t>((l & 0x7FFu) | ((l >> 10) & 0x7800u));
                if (it == 0)
                    return res;
                const int add = (l >> 25) == 8u ? value : -value;
                if (is == 0)
                {
                    saveOld(s, it);
                    a.storeImm(vi(it), static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(add))));
                    return res;
                }
                a.load(RAX, vi(is));
                a.aluImm(0, RAX, static_cast<uint32_t>(add));
                setVi(s, it);
                return res;
            }
            case 0x10: // FCEQ
                a.load(RAX, clips[s.seesClip].at);
                a.aluImm(4, RAX, 0xFFFFFFu);
                a.aluImm(7, RAX, l & 0xFFFFFFu);
                flagToVi(s, 4, 1);
                return res;
            case 0x11: // FCSET
                a.storeImm(clips[s.clip].at, l & 0xFFFFFFu);
                return res;
            case 0x12: // FCAND
                a.load(RAX, clips[s.seesClip].at);
                a.aluImm(4, RAX, l & 0xFFFFFFu);
                flagToVi(s, 5, 1);
                return res;
            case 0x13: // FCOR
                a.load(RAX, clips[s.seesClip].at);
                a.aluImm(1, RAX, l & 0xFFFFFFu);
                a.aluImm(7, RAX, 0xFFFFFFu);
                flagToVi(s, 4, 1);
                return res;
            case 0x18: // FMEQ
                a.gm(0x0FB7, RCX, vi(is));
                a.load(RAX, macs[s.seesMac].at);
                a.gr(0x3B, RAX, RCX);
                flagToVi(s, 4, it);
                return res;
            case 0x1A: // FMAND
            case 0x1B: // FMOR
                a.load(RAX, macs[s.seesMac].at);
                a.gm((l >> 25) == 0x1Au ? 0x23 : 0x0B, RAX, vi(is));
                setVi(s, it);
                return res;
            case 0x1C: // FCGET
                a.load(RAX, clips[s.seesClip].at);
                a.aluImm(4, RAX, 0xFFFu);
                setVi(s, it);
                return res;
            case 0x20: // B
                return res;
            case 0x21: // BAL
                if (it)
                    a.storeImm(vi(it), (s.pc + 2u));
                return res;
            case 0x24: // JR
            case 0x25: // JALR
                a.gm(0x0FB7, R13, vi(is));
                a.aluImm(4, R13, kPairs - 1u);
                if ((l >> 25) == 0x25u && it)
                    a.storeImm(vi(it), (s.pc + 2u));
                return res;
            case 0x28: // IBEQ
            case 0x29: // IBNE
                a.load(RAX, branchVi(s, is));
                a.gr(0x33, R13, R13);
                a.gm(0x3B, RAX, branchVi(s, it), true);
                condition((l >> 25) == 0x28u ? 4 : 5);
                return res;
            case 0x2C: // IBLTZ
            case 0x2D: // IBGTZ
            case 0x2E: // IBLEZ
            case 0x2F: // IBGEZ
            {
                static constexpr int cc[4] = {0xC, 0xF, 0xE, 0xD};
                a.gr(0x33, R13, R13);
                a.gm(0x83, 7, branchVi(s, is), true);
                a.u8(0);
                condition(cc[(l >> 25) & 3u]);
                return res;
            }
            case 0x40:
                break;
            default:
                throw Unsupported{s.pc};
            }

            switch (l & 0x3Fu)
            {
            case 0x30: // IADD
            case 0x31: // ISUB
            case 0x34: // IAND
            case 0x35: // IOR
            {
                static constexpr uint8_t ops[6] = {0x03, 0x2B, 0, 0, 0x23, 0x0B};
                if (id == 0)
                    return res;
                a.load(RAX, vi(is));
                a.gm(ops[(l & 0x3Fu) - 0x30u], RAX, vi(it));
                setVi(s, id);
                return res;
            }
            case 0x32: // IADDI
                if (it == 0)
                    return res;
                a.load(RAX, vi(is));
                a.aluImm(0, RAX, static_cast<uint32_t>(static_cast<int32_t>(((l >> 6) & 0x1Fu) << 27) >> 27));
                setVi(s, it);
                return res;
            default:
                break;
            }

            const int special = lowerSpecial(l);
            const int lane = static_cast<int>((l >> 21) & 3u), laneT = static_cast<int>((l >> 23) & 3u);
            switch (special)
            {
            case 0x30: // MOVE
            case 0x31: // MR32
            {
                if (ft == 0 || dest == 0 || !keep)
                    return res;
                const int x = raw(fs);
                const int r = alloc();
                const int clean = regs[x].clean;
                if (special == 0x30)
                {
                    a.v(1, 0, 0x28, r, 0, x);
                    result(r, clean);
                }
                else
                {
                    a.v(3, 1, 0x04, r, 0, x), a.u8(0x39);
                    result(r, ((clean << 1) | (clean >> 3)) & 15);
                }
                return res;
            }
            case 0x34: // LQI
                if (ft && dest && keep)
                    result(loadQuad(address(is, 0)), 0);
                bump(s, is, 1);
                return res;
            case 0x35: // SQI
            {
                const int r = raw(fs);
                storeQuad(address(it, 0), r, dest);
                bump(s, it, 1);
                return res;
            }
            case 0x36: // LQD
                bump(s, is, -1);
                if (ft && dest && keep)
                    result(loadQuad(address(is, 0)), 0);
                return res;
            case 0x37: // SQD
            {
                const int r = raw(fs);
                bump(s, it, -1);
                storeQuad(address(it, 0), r, dest);
                return res;
            }
            case 0x38: // DIV
                scalar(0, fs, lane);
                scalar(1, ft, laneT);
                a.v(1, 0, 0x57, 2, 0, 1);
                a.v(1, 2, 0x5E, 0, 0, 1);
                storeQuotient(s);
                return res;
            case 0x39: // SQRT
                scalar(0, ft, laneT);
                a.v(1, 0, 0x54, 0, 0, ctx(offsetof(Context, absMask)));
                a.v(1, 2, 0x51, 0, 0, 0);
                a.v(1, 2, 0x11, 0, 0, qs[s.q].at);
                return res;
            case 0x3A: // RSQRT
                scalar(2, fs, lane);
                scalar(1, ft, laneT);
                a.v(1, 0, 0x54, 1, 1, ctx(offsetof(Context, absMask)));
                a.v(1, 2, 0x51, 1, 1, 1);
                a.v(1, 2, 0x5E, 0, 2, 1);
                storeQuotient(s);
                return res;
            case 0x3B: // WAITQ
            case 0x7B: // WAITP
                return res;
            case 0x3C: // MTIR
            {
                if (it == 0)
                    return res;
                const int x = raw(fs);
                a.v(3, 1, 0x16, x, 0, RAX), a.u8(lane); // vpextrd eax
                setVi(s, it);
                return res;
            }
            case 0x3D: // MFIR
            {
                if (ft == 0 || dest == 0 || !keep)
                    return res;
                const int r = alloc();
                a.gm(0x0FBF, RAX, vi(is));
                a.v(1, 1, 0x6E, r, 0, RAX);
                a.v(1, 1, 0x70, r, 0, r), a.u8(0);
                result(r, 0);
                return res;
            }
            case 0x3E: // ILWR
            case 0x3F: // ISWR
                integerMemory(s, address(is, 0), special == 0x3E, it, dest);
                return res;
            case 0x64: // MFP
            {
                if (ft == 0 || dest == 0 || !keep)
                    return res;
                const int r = alloc();
                a.v(2, 1, 0x18, r, 0, ps[s.seesP].at);
                result(r, 15);
                return res;
            }
            case 0x68: // XTOP
            case 0x69: // XITOP
                a.load(RAX, st(special == 0x68 ? offsetof(VU1State, top) : offsetof(VU1State, itop)));
                a.aluImm(4, RAX, 0x3FFu);
                setVi(s, it);
                return res;
            case 0x6C: // XGKICK
                kickPending = true; // once both halves have written their results
                return res;
            case 0x71: // ERSADD
            {
                const int x = operand(fs, 14);
                a.v(1, 0, 0x59, 0, x, x);
                a.v(3, 1, 0x04, 1, 0, 0), a.u8(0x55);
                a.v(1, 2, 0x58, 1, 0, 1);
                a.v(3, 1, 0x04, 0, 0, 0), a.u8(0xAA);
                a.v(1, 2, 0x58, 0, 1, 0);
                a.v(1, 2, 0x10, 1, 0, ctx(offsetof(Context, one)));
                a.v(1, 2, 0x5E, 1, 1, 0);
                a.v(1, 2, 0xC2, 2, 0, ctx(offsetof(Context, zero))), a.u8(0);
                a.v(1, 0, 0x55, 1, 2, 1); // 1/0 gives 0 here
                a.v(1, 2, 0x11, 1, 0, ps[s.pr].at);
                return res;
            }
            default:
                throw Unsupported{s.pc};
            }
        }

        bool kickPending = false;
        void kickNow(const Step &s)
        {
            kickPending = false;
            for (int r = kFirst; r < 6; ++r)
            {
                writeBack(r);
                regs[r] = Reg{};
            }
            a.gm(0x0FB7, RDX, vi(VIS(s.p->lower)));
            a.u8(0x48), a.u8(0x89), a.u8(0xD9); // mov rcx, rbx
            a.movImm64(RAX, reinterpret_cast<uint64_t>(&Vu1Jit::kick));
            a.u8(0xFF), a.u8(0xD0);
        }

        void condition(int cc) // r13d = condition
        {
            a.u8(0x41), a.u8(0x0F), a.u8(0x90 | cc), a.u8(0xC5);
        }
        void integerMemory(const Step &s, Mem m, bool isLoad, int it, int dest)
        {
            if (isLoad)
            {
                if (it == 0)
                    return;
                const int lane = dest & 8 ? 0 : dest & 4 ? 1
                                            : dest & 2   ? 2
                                                         : 3;
                m.disp += lane * 4;
                a.gm(0x0FBF, RAX, m);
                setVi(s, it);
                return;
            }
            a.gm(0x0FB7, RCX, vi(it));
            for (int c = 0; c < 4; ++c)
                if (dest & (8 >> c))
                    a.store(Mem{m.base, m.disp + c * 4, m.index}, RCX);
        }
        // xmm0 = quotient, sign of the result in xmm2. Division by zero gives the largest number.
        void storeQuotient(const Step &s)
        {
            a.v(1, 0, 0x54, 0, 0, ctx(offsetof(Context, absMask)));
            a.v(2, 1, 0x39, 0, 0, ctx(offsetof(Context, maxFloat)));
            a.v(1, 0, 0x54, 2, 2, ctx(offsetof(Context, signMask)));
            a.v(1, 0, 0x56, 0, 0, 2);
            a.v(1, 2, 0x11, 0, 0, qs[s.q].at);
        }

        // ---- block ------------------------------------------------------------------
        void copyTo(const Mem &to, const Mem &from)
        {
            if (to.base == from.base && to.disp == from.disp)
                return;
            a.load(RAX, from);
            a.store(to, RAX);
        }

        void emit()
        {
            a.gm(0x81, 5, ctx(offsetof(Context, cyclesLeft))); // sub [cyclesLeft], cycles
            a.u32(static_cast<uint32_t>(cycles));
            a.u8(0x79), a.u8(0); // jns
            uint8_t *const ok = a.cur;
            a.storeImm(st(offsetof(VU1State, pc)), start * 8u);
            leave(ExitBudget);
            ok[-1] = static_cast<uint8_t>(a.cur - ok);

            for (const Step &s : steps)
            {
                const Result up = upper(s);
                if (up.reg >= 0)
                    regs[up.reg].pinned = true;
                if (s.p->iBit)
                {
                    uint32_t bits = s.p->lower;
                    if ((bits & 0x7F800000u) == 0u)
                        bits &= 0x80000000u;
                    else if ((bits & 0x7F800000u) == 0x7F800000u)
                        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
                    a.storeImm(st(offsetof(VU1State, i)), bits);
                }
                else
                {
                    const Result low = lower(s);
                    if (low.reg >= 0)
                        commit(low.id, low.reg, low.dest, low.clean);
                }
                if (up.reg >= 0)
                {
                    if (up.id != 0)
                        commit(up.id, up.reg, up.dest, up.clean);
                    else
                        regs[up.reg] = Reg{};
                }
                if (kickPending)
                    kickNow(s);
                unpin();
            }
            for (int r = kFirst; r < 16; ++r)
                writeBack(r);

            const int final = end == End::Program ? 1 << 20 : cycles;
            if (macOut || end == End::Program)
                settle(macs, final, st(offsetof(VU1State, mac)), offsetof(Context, macPending));
            settle(clips, final, st(offsetof(VU1State, clip)), offsetof(Context, clipPending));
            settle(qs, final, st(offsetof(VU1State, q)), offsetof(Context, qPending));
            settle(ps, final, st(offsetof(VU1State, p)), offsetof(Context, pPending));

            switch (end)
            {
            case End::Program:
                a.storeImm(st(offsetof(VU1State, pc)), next * 8u);
                leave(ExitDone);
                break;
            case End::Fall:
            case End::Jump:
                link(target);
                break;
            case End::Conditional:
            {
                a.gr(0x85, R13, R13);
                a.u8(0x0F), a.u8(0x84), a.u32(0); // jz
                uint8_t *const site = a.cur;
                link(target);
                const auto rel = static_cast<int32_t>(a.cur - site);
                std::memcpy(site - 4, &rel, 4u);
                link(next);
                break;
            }
            case End::Register:
            {
                const uint32_t id = pipeId(image, out);
                auto &table = image.registerTables[id];
                if (!table)
                    table = std::make_unique<uint8_t *[]>(kPairs);
                a.movImm64(RAX, reinterpret_cast<uint64_t>(table.get()));
                a.u8(0x4A), a.u8(0x8B), a.u8(0x04), a.u8(0xE8); // mov rax, [rax + r13 * 8]
                a.u8(0x48), a.u8(0x85), a.u8(0xC0);             // test rax, rax
                a.u8(0x74), a.u8(0x02);                         // jz
                a.u8(0xFF), a.u8(0xE0);                         // jmp rax
                a.store(ctx(offsetof(Context, exitPc)), R13);
                a.storeImm(ctx(offsetof(Context, exitId)), static_cast<uint32_t>(j.m_exits.size()));
                j.m_exits.push_back(Exit{&image, 0u, id, nullptr});
                leave(ExitRegister);
                break;
            }
            }
        }

        void settle(const std::vector<Instance> &list, int t, const Mem &current, size_t pending)
        {
            const int v = visible(list, t);
            copyTo(current, list[v].at);
            for (size_t i = v + 1; i < list.size(); ++i)
                copyTo(ctx(pending + (i - v - 1) * 4u), list[i].at);
        }

        void leave(uint32_t reason)
        {
            a.movImm(RAX, reason);
            a.u8(0xE9);
            a.u32(static_cast<uint32_t>(j.m_epilogue - (a.cur + 4)));
        }

        void link(uint32_t pc)
        {
            const uint32_t id = pipeId(image, normalize(image, pc, out));
            a.u8(0xE9);
            uint8_t *const site = a.cur;
            const auto it = image.blocks.find(Key{pc, id});
            if (it != image.blocks.end())
            {
                a.u32(static_cast<uint32_t>(it->second - (site + 4)));
                return;
            }
            a.u32(0); // the stub follows
            a.storeImm(ctx(offsetof(Context, exitId)), static_cast<uint32_t>(j.m_exits.size()));
            j.m_exits.push_back(Exit{&image, pc, id, site});
            leave(ExitLink);
        }
    };
};

uint64_t vu1JitRuns = 0;

bool vu1JitRun(VU1Interpreter &vu, const uint8_t *code, uint8_t *data, GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    Vu1Jit &jit = Vu1Jit::instance();
    if (!jit.available() || !jit.run(vu, code, data, gs, memory, maxCycles))
        return false;
    ++vu1JitRuns;
    return true;
}

#else

uint64_t vu1JitRuns = 0;

bool vu1JitRun(VU1Interpreter &, const uint8_t *, uint8_t *, GS &, PS2Memory *, uint32_t)
{
    return false;
}

#endif

bool vu1JitEnabled = std::getenv("CREATURE_INTERPRET_VU") == nullptr;
