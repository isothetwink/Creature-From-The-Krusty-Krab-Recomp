#include "runtime/gs/gs_cpu_backend.h"
#include "ThreadNaming.h"
#include "gs_hires.h"
#include "gs_raster.h"
#include "runtime/creature_options.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <stdexcept>

using namespace GSInternal;

namespace
{
    constexpr size_t kChunkBytes = 128u << 10;
    constexpr size_t kMaxQueuedChunks = 256u;
    // Frames the game may run ahead of the drawing.
    constexpr uint32_t kMaxQueuedCaptures = 2u;

    uint32_t defaultThreads()
    {
        static const uint32_t threads = []()
        {
            if (const char *value = std::getenv("PS2X_GS_THREADS"))
                return static_cast<uint32_t>(std::clamp(std::atoi(value), 1, 32));
            // The game thread and the host window need cores too. Past ten there is nothing left to gain.
            const uint32_t cores = std::max(1u, std::thread::hardware_concurrency());
            return std::clamp(cores > 3u ? cores - 3u : 1u, 1u, 10u);
        }();
        return threads;
    }
    bool statsEnabled()
    {
        static const bool enabled = std::getenv("PS2X_GS_STATS") != nullptr;
        return enabled;
    }
    bool sixteenBit(uint32_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S; }

    using Reader = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    using Writer = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    struct Access
    {
        Reader read[64];
        Writer write[64];
        Access()
        {
            using namespace GSMem;
            InitLookupTables();
            std::fill(std::begin(read), std::end(read), ReadNull);
            std::fill(std::begin(write), std::end(write), WriteNull);
            const auto set = [&](uint32_t psm, Reader r, Writer w) { read[psm] = r, write[psm] = w; };
            set(GS_PSM_CT32, ReadCT32, WriteCT32);
            set(GS_PSM_CT24, ReadCT24, WriteCT24);
            set(GS_PSM_CT16, ReadCT16, WriteCT16);
            set(GS_PSM_CT16S, ReadCT16S, WriteCT16S);
            set(GS_PSM_T8, ReadP8, WriteP8);
            set(GS_PSM_T8H, ReadP8H, WriteP8H);
            set(GS_PSM_T4, ReadP4, WriteP4);
            set(GS_PSM_T4HH, ReadP4HH, WriteP4HH);
            set(GS_PSM_T4HL, ReadP4HL, WriteP4HL);
            set(GS_PSM_Z32, ReadZ32, WriteZ32);
            set(GS_PSM_Z24, ReadZ24, WriteZ24);
            set(GS_PSM_Z16, ReadZ16, WriteZ16);
            set(GS_PSM_Z16S, ReadZ16S, WriteZ16S);
        }
    };
    const Access &access()
    {
        static const Access table;
        return table;
    }

    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }

    // A displayed buffer as RGBA rows of the host frame.
    bool copyFrame(const uint8_t *vram, const GSFrameReg &frame, uint32_t width, uint32_t height, std::vector<uint8_t> &out,
                   bool preserveAlpha, bool baseIsPages, uint32_t originX, uint32_t originY)
    {
        const bool sixteen = frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S;
        out.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
        if (!sixteen && frame.psm != GS_PSM_CT32 && frame.psm != GS_PSM_CT24)
        {
            out.clear();
            return false;
        }
        const uint32_t base = baseIsPages ? framePageBaseToBlock(frame.fbp) : frame.fbp;
        const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t row[2048 + 8];
            const uint32_t first = originX & ~7u;
            for (uint32_t x = first; x < originX + width; x += 8u)
                GSRaster::loadRow8(vram, frame.psm, base, fbw, x & 2047u, (originY + y) & 2047u, row + (x - first));
            const uint32_t *in = row + (originX - first);
            uint8_t *dst = out.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                uint32_t c = in[x];
                if (sixteen)
                {
                    const uint32_t r = c & 31u, g = (c >> 5u) & 31u, b = (c >> 10u) & 31u;
                    c = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) | (((b << 3u) | (b >> 2u)) << 16u) | ((c & 0x8000u) << 16u);
                }
                if (!preserveAlpha || frame.psm == GS_PSM_CT24)
                    c |= 0xFF000000u;
                std::memcpy(dst + x * 4u, &c, 4u);
            }
        }
        return true;
    }

    PresentationFrame presentFromLocalMemory(const uint8_t *vram, const GSPresentationRequest &request)
    {
        PresentationFrame result{};
        const GSPmodeState pmode = decodePmode(request.pmode);
        const GSSmode2State smode2 = decodeSMode2(request.smode2);
        // In interlaced field mode (SMODE2 INT=1, FFMD=0) each field reads alternate lines of the same
        // full-height buffer and a TV shows both, so the host presents the whole buffer instead of
        // line-doubling one field, which halved the vertical resolution.
        (void)smode2;
        const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
        const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
        const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
        const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
        uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
        decodeDisplaySize(request.display1, width1, height1);
        decodeDisplaySize(request.display2, width2, height2);
        const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
        const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
        if (!valid1 && !valid2)
            return result;

        auto copySource = [&](const GSFrameReg &displayFrame,
                              const GSDisplayReadOrigin &origin,
                              uint32_t width,
                              uint32_t height,
                              bool allowPreferred,
                              bool preserveAlpha,
                              GSFrameReg &selected,
                              std::vector<uint8_t> &pixels,
                              bool &usedPreferred) -> bool
        {
            selected = displayFrame;
            pixels.clear();
            usedPreferred = false;
            if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
                (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
                copyFrame(vram, request.preferredSource, width, height, pixels, preserveAlpha, false, 0u, 0u))
            {
                selected = request.preferredSource;
                usedPreferred = true;
            }
            if (pixels.empty() && !copyFrame(vram, displayFrame, width, height, pixels, preserveAlpha, true, origin.x, origin.y))
                return false;

            if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
            {
                for (const GSFrameReg &candidate : request.contextFrames)
                {
                    if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                        continue;
                    std::vector<uint8_t> candidatePixels;
                    if (!copyFrame(vram, candidate, width, height, candidatePixels, preserveAlpha, true, 0u, 0u))
                        continue;
                    if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                        continue;
                    selected = candidate;
                    pixels.swap(candidatePixels);
                    break;
                }
            }
            return true;
        };

        if (valid1 && valid2)
        {
            GSFrameReg selected1{}, selected2{};
            std::vector<uint8_t> crt1, crt2;
            bool preferred1 = false, preferred2 = false;
            if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
                copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
            {
                result.width = std::max(width1, width2);
                result.height = std::max(height1, height2);
                result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
                const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
                const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
                const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
                for (uint32_t y = 0; y < result.height; ++y)
                    for (uint32_t x = 0; x < result.width; ++x)
                    {
                        uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                        dst[0] = bgR;
                        dst[1] = bgG;
                        dst[2] = bgB;
                        dst[3] = pmode.alp;
                    }
                if (!pmode.slbg)
                    for (uint32_t y = 0; y < height2; ++y)
                        std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
                for (uint32_t y = 0; y < height1; ++y)
                    for (uint32_t x = 0; x < width1; ++x)
                    {
                        const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                        uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                        const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                        dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                        dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                        dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                        dst[3] = pmode.amod ? dst[3] : src[3];
                    }
                normalizePresentationAlpha(result.pixels, result.width, result.height);
                result.displayFbp = displayFrame1.fbp;
                result.sourceFbp = selected1.fbp;
                return result;
            }
        }

        const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
        const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
        result.width = valid1 ? width1 : width2;
        result.height = valid1 ? height1 : height2;
        GSFrameReg selected = displayFrame;
        if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
            return {};
        normalizePresentationAlpha(result.pixels, result.width, result.height);
        result.displayFbp = displayFrame.fbp;
        result.sourceFbp = selected.fbp;
        return result;
    }
}

GSCpuBackend::GSCpuBackend()
{
    (void)access();
}

GSCpuBackend::~GSCpuBackend()
{
    SetAsync(false);
}

void GSCpuBackend::SetRasterThreads(uint32_t participants)
{
    WaitForQueue();
    m_threads = participants;
    if (m_vram)
        m_raster = std::make_unique<GSRaster>(m_vram, m_threads ? m_threads : defaultThreads());
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");
    if (reinterpret_cast<uintptr_t>(vram) & 63u)
        throw std::invalid_argument("GS CPU backend requires cache-line aligned VRAM");
    WaitForQueue();
    m_raster.reset();
    m_vram = vram;
    m_vramSize = vramSize;
    if (vram)
        m_raster = std::make_unique<GSRaster>(vram, m_threads ? m_threads : defaultThreads());
    Reset();
}

void GSCpuBackend::Reset()
{
    WaitForQueue();
    if (m_raster)
    {
        // Local memory may have been replaced as well.
        GSPageSet all;
        std::fill(std::begin(all.w), std::end(all.w), ~uint64_t{0});
        m_raster->finish();
        m_raster->beginWrite(all);
        m_raster->resetClut();
    }
    m_hasState = false;
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHost.clear();
    m_localToHostRead = 0u;
    m_carryBytes = 0u;
    drawStateDirty = true;
}

// ---- recording -------------------------------------------------------------------------------------------

uint8_t *GSCpuBackend::Append(Kind kind, size_t bytes)
{
    m_open = nullptr;
    const size_t need = sizeof(Header) + ((bytes + 31u) & ~size_t{31});
    if (m_chunk && m_chunk->used + need > m_chunk->capacity)
        Publish();
    if (!m_chunk)
    {
        if (need <= kChunkBytes)
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (!m_free.empty())
            {
                m_chunk = std::move(m_free.back());
                m_free.pop_back();
            }
        }
        if (!m_chunk)
        {
            m_chunk = std::make_unique<Chunk>();
            m_chunk->capacity = std::max(need, kChunkBytes);
            m_chunk->storage.reset(new uint8_t[m_chunk->capacity + 31u]);
            m_chunk->data = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(m_chunk->storage.get()) + 31u) & ~uintptr_t{31});
        }
        m_chunk->used = 0;
        m_chunk->captures = 0;
    }
    Header *header = reinterpret_cast<Header *>(m_chunk->data + m_chunk->used);
    header->kind = kind;
    header->bytes = static_cast<uint32_t>(bytes);
    header->vertices = 0;
    m_chunk->used += need;
    if (kind == Kind::Primitives)
        m_open = header;
    return reinterpret_cast<uint8_t *>(header + 1);
}

// The display registers and local memory belong together as they were at the vblank, which is here in the
// stream if nothing was recorded since.
void GSCpuBackend::CheckVblank()
{
    if (!m_displayRegs)
        return;
    const uint64_t tick = m_displayRegs->vsyncTick.load(std::memory_order_acquire);
    if (tick == m_lastVblank)
        return;
    m_lastVblank = tick;
    GSPresentationRequest display{};
    display.pmode = m_displayRegs->pmode;
    display.smode2 = m_displayRegs->smode2;
    display.dispfb1 = m_displayRegs->dispfb1;
    display.display1 = m_displayRegs->display1;
    display.dispfb2 = m_displayRegs->dispfb2;
    display.display2 = m_displayRegs->display2;
    display.bgcolor = m_displayRegs->bgcolor;
    display.vsyncTick = tick;
    std::memcpy(Append(Kind::Capture, sizeof(display)), &display, sizeof(display));
    ++m_chunk->captures;
    if (m_async)
        Publish();
}

void GSCpuBackend::Publish()
{
    m_open = nullptr;
    if (!m_chunk || m_chunk->used == 0u)
        return;
    if (!m_async)
    {
        const std::unique_ptr<Chunk> chunk = std::move(m_chunk);
        Execute(*chunk);
        return;
    }
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        m_queueProgress.wait(lock, [this]() { return m_queue.size() < kMaxQueuedChunks && m_capturesQueued <= kMaxQueuedCaptures; });
        m_capturesQueued += m_chunk->captures;
        m_queue.push_back(std::move(m_chunk));
        ++m_submitted;
    }
    m_queueReady.notify_one();
}

void GSCpuBackend::SetDrawState(const GSDrawState &state)
{
    CheckVblank();
    static_assert(std::is_trivially_copyable_v<GSDrawState>);
    if (m_hasState && std::memcmp(&state, &m_state, sizeof(state)) == 0)
        return;
    m_hasState = true;
    std::memcpy(&m_state, &state, sizeof(state));
    std::memcpy(Append(Kind::State, sizeof(state)), &state, sizeof(state));
    m_primitiveType = state.prim.type;
    const GSContext &c = state.context;
    m_offset[0] = c.xyoffset.ofx;
    m_offset[1] = c.xyoffset.ofy;
    m_scissor[0] = c.scissor.x0 * 16 + m_offset[0];
    m_scissor[1] = c.scissor.x1 * 16 + m_offset[0];
    m_scissor[2] = c.scissor.y0 * 16 + m_offset[1];
    m_scissor[3] = c.scissor.y1 * 16 + m_offset[1];
}

void GSCpuBackend::DrawVertices(const GSVertex *v, uint32_t count)
{
    int x[3], y[3];
    for (uint32_t i = 0; i < count; ++i)
    {
        x[i] = static_cast<int>(v[i].x * 16.0f);
        y[i] = static_cast<int>(v[i].y * 16.0f);
    }
    if (count >= 2u && m_primitiveType >= GS_PRIM_TRIANGLE)
    {
        // Most primitives a frame sends are off screen, back to back or too small to reach a pixel.
        const int x2 = count > 2u ? x[2] : x[1], y2 = count > 2u ? y[2] : y[1];
        // (Not std::min({...}): Visual C++ sends that to a function for long arrays.)
        const int minX = std::min(std::min(x[0], x[1]), x2), maxX = std::max(std::max(x[0], x[1]), x2);
        const int minY = std::min(std::min(y[0], y[1]), y2), maxY = std::max(std::max(y[0], y[1]), y2);
        if (maxX <= m_scissor[0] || minX > m_scissor[1] || maxY <= m_scissor[2] || minY > m_scissor[3])
            return;
        if ((((minX - m_offset[0] + 15) >> 4) >= ((maxX - m_offset[0] + 15) >> 4) || ((minY - m_offset[1] + 15) >> 4) >= ((maxY - m_offset[1] + 15) >> 4)) &&
            (count == 2u || !m_keepSmall.load(std::memory_order_relaxed)))
            return;
        if (count > 2u && static_cast<int64_t>(x[1] - x[0]) * (y[2] - y[0]) == static_cast<int64_t>(x[2] - x[0]) * (y[1] - y[0]))
            return;
    }
    CheckVblank();
    const size_t bytes = sizeof(GSRasterVertex) * count;
    GSRasterVertex *out;
    if (m_open && m_open->vertices == count && m_chunk->used + bytes <= m_chunk->capacity)
    {
        out = reinterpret_cast<GSRasterVertex *>(m_chunk->data + m_chunk->used);
        m_chunk->used += bytes;
        m_open->bytes += static_cast<uint32_t>(bytes);
    }
    else
    {
        out = reinterpret_cast<GSRasterVertex *>(Append(Kind::Primitives, bytes));
        m_open->vertices = count;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        out[i].x = static_cast<uint16_t>(x[i]);
        out[i].y = static_cast<uint16_t>(y[i]);
        out[i].z = static_cast<uint32_t>(v[i].z);
        std::memcpy(&out[i].rgba, &v[i].r, 4u);
        out[i].s = v[i].s;
        out[i].t = v[i].t;
        out[i].q = v[i].q;
        out[i].u = v[i].u;
        out[i].v = v[i].v;
        out[i].fog = v[i].fog;
    }
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
        return;
    SetDrawState(batch.state);
    DrawVertices(batch.vertices.data(), batch.vertexCount);
    drawStateDirty = true;
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    // Without a load (CLD 0) the register only names a texture.
    if (tex0.cld == 0u || tex0.cld > 5u)
        return;
    CheckVblank();
    struct Payload
    {
        GSTex0Reg tex0;
        GSTexClutReg texclut;
    } payload{tex0, texclut};
    std::memcpy(Append(Kind::Clut, sizeof(payload)), &payload, sizeof(payload));
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    CheckVblank();
    std::memcpy(Append(Kind::Transfer, sizeof(command)), &command, sizeof(command));
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    CheckVblank();
    std::memcpy(Append(Kind::Image, sizeBytes), data, sizeBytes);
}

void GSCpuBackend::TextureFlush()
{
    CheckVblank();
    (void)Append(Kind::TextureFlush, 0u);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    CheckVblank();
    struct Payload
    {
        GSContext context;
        uint32_t rgba;
    } payload{context, rgba};
    std::memcpy(Append(Kind::Clear, sizeof(payload)), &payload, sizeof(payload));
    const uint8_t psm = context.frame.psm;
    return m_vram && context.frame.fbw != 0u && (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    CheckVblank();
    const uint32_t args[6] = {psm, base, bw, x, y, value};
    std::memcpy(Append(Kind::WriteVram, sizeof(args)), args, sizeof(args));
}

void GSCpuBackend::Flush()
{
    Publish();
}

void GSCpuBackend::Sync(GSSyncReason reason)
{
    // Presentation runs on the window's thread and shows the latest finished frame; it must not touch the
    // stream being recorded. FINISH has nothing to wait for either: the game can only see drawing by reading
    // local memory back, and that waits by itself. The queue bounds how far the game runs ahead.
    if (m_async && (reason == GSSyncReason::Presentation || reason == GSSyncReason::Finish))
        return;
    WaitForQueue();
    if (m_raster)
        m_raster->finish();
}

void GSCpuBackend::SetDisplayRegisters(const GSRegisters *regs)
{
    m_displayRegs = regs;
    m_lastVblank = regs ? regs->vsyncTick.load(std::memory_order_acquire) : 0u;
}

void GSCpuBackend::WaitForQueue() const
{
    const_cast<GSCpuBackend *>(this)->Publish();
    if (!m_async)
        return;
    std::unique_lock<std::mutex> lock(m_queueMutex);
    const uint64_t target = m_submitted;
    m_queueProgress.wait(lock, [this, target]() { return m_completed >= target; });
}

// ---- GS thread -------------------------------------------------------------------------------------------

void GSCpuBackend::SetAsync(bool enabled)
{
    if (enabled == m_async)
        return;
    WaitForQueue();
    if (enabled)
    {
        m_stop = false;
        m_async = true;
        m_thread = std::thread([this]() { RunQueue(); });
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stop = true;
    }
    m_queueReady.notify_all();
    m_thread.join();
    m_async = false;
}

void GSCpuBackend::RunQueue()
{
    ThreadNaming::SetCurrentThreadName("GSThread");
    for (;;)
    {
        std::unique_ptr<Chunk> chunk;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_queue.empty() && !m_stop)
            {
                // Out of work: let the raster threads have what is batched.
                lock.unlock();
                if (m_raster)
                    m_raster->submit();
                lock.lock();
                m_queueReady.wait(lock, [this]() { return m_stop || !m_queue.empty(); });
            }
            if (m_queue.empty())
                return;
            chunk = std::move(m_queue.front());
            m_queue.pop_front();
        }
        Execute(*chunk);
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            ++m_completed;
            m_capturesQueued -= chunk->captures;
            if (chunk->capacity == kChunkBytes && m_free.size() < 64u)
                m_free.push_back(std::move(chunk));
        }
        m_queueProgress.notify_all();
        if (statsEnabled())
            ReportStats();
    }
}

void GSCpuBackend::Execute(const Chunk &chunk)
{
    if (!m_vram)
        return;
    for (size_t at = 0; at < chunk.used;)
    {
        const Header &header = *reinterpret_cast<const Header *>(chunk.data + at);
        const uint8_t *payload = reinterpret_cast<const uint8_t *>(&header + 1);
        at += sizeof(Header) + ((static_cast<size_t>(header.bytes) + 31u) & ~size_t{31});
        try
        {
            switch (header.kind)
            {
            case Kind::State:
                m_raster->setState(*reinterpret_cast<const GSDrawState *>(payload));
                break;
            case Kind::Primitives:
            {
                const GSRasterVertex *v = reinterpret_cast<const GSRasterVertex *>(payload);
                const GSRasterVertex *const end = v + header.bytes / sizeof(GSRasterVertex);
                for (; v != end; v += header.vertices)
                    m_raster->draw(v);
                break;
            }
            case Kind::Clut:
            {
                GSTex0Reg tex0;
                GSTexClutReg texclut;
                std::memcpy(&tex0, payload, sizeof(tex0));
                std::memcpy(&texclut, payload + sizeof(tex0), sizeof(texclut));
                m_raster->loadClut(tex0, texclut);
                break;
            }
            case Kind::Transfer:
                BeginTransferNow(*reinterpret_cast<const GSTransferCommand *>(payload));
                break;
            case Kind::Image:
                UploadImageNow(payload, header.bytes);
                break;
            case Kind::TextureFlush:
                m_raster->textureFlush();
                break;
            case Kind::Clear:
            {
                uint32_t rgba;
                std::memcpy(&rgba, payload + sizeof(GSContext), 4u);
                ClearFramebufferNow(*reinterpret_cast<const GSContext *>(payload), rgba);
                break;
            }
            case Kind::WriteVram:
            {
                uint32_t a[6];
                std::memcpy(a, payload, sizeof(a));
                WriteVramNow(a[0], a[1], a[2], a[3], a[4], a[5]);
                break;
            }
            case Kind::Capture:
                CaptureFrameNow(*reinterpret_cast<const GSPresentationRequest *>(payload));
                break;
            }
        }
        catch (const std::exception &error)
        {
            // Nothing may unwind past the queue, or readers would wait forever.
            std::cerr << "[GS] command " << static_cast<uint32_t>(header.kind) << " failed: " << error.what() << std::endl;
        }
    }
}

void GSCpuBackend::ReportStats()
{
    static auto last = std::chrono::steady_clock::now();
    static GSRaster::Stats before;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 5.0)
        return;
    const GSRaster::Stats s = m_raster->stats;
    const auto rate = [&](uint64_t a, uint64_t b) { return static_cast<double>(a - b) / seconds; };
    std::fprintf(stderr, "[gsstats] /s: batches=%.0f prims=%.0f culled=%.0f textures=%.0f hashed=%.0f decoded=%.0f waits=%.0f (%.1f%%)\n",
                 rate(s.batches, before.batches), rate(s.prims, before.prims), rate(s.culled, before.culled), rate(s.textures, before.textures),
                 rate(s.hashed, before.hashed), rate(s.decoded, before.decoded), rate(s.waits, before.waits), rate(s.waitNs, before.waitNs) * 1e-7);
    before = s;
    last = now;
}

// ---- transfers -------------------------------------------------------------------------------------------

void GSCpuBackend::BeginTransferNow(const GSTransferCommand &command)
{
    m_transfer = command;
    m_transfer.bitbltbuf.sbw = std::max<uint8_t>(m_transfer.bitbltbuf.sbw, 1u);
    m_transfer.bitbltbuf.dbw = std::max<uint8_t>(m_transfer.bitbltbuf.dbw, 1u);
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;
    m_carryBytes = 0u;
    if (command.direction == 2u)
        LocalToLocal();
    else if (command.direction == 1u)
        LocalToHost();
}

void GSCpuBackend::UploadImageNow(const uint8_t *data, uint32_t sizeBytes)
{
    GSTransferSnapshot &state = m_transferState;
    const uint32_t width = m_transfer.trxreg.rrw, height = m_transfer.trxreg.rrh;
    if (state.direction != 0u || state.totalPixels == 0u || width == 0u || height == 0u)
        return;
    const GSBitBltBuf &buf = m_transfer.bitbltbuf;
    const uint32_t x0 = m_transfer.trxpos.dsax, y0 = m_transfer.trxpos.dsay, psm = buf.dpsm;
    const uint32_t bits = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
    if (bits == 0u)
        return;
    GSPageSet pages;
    // Positions wrap at 2048; the page set wraps with them.
    pages.addRect(psm, buf.dbp, buf.dbw, static_cast<int>(x0), static_cast<int>(y0 + state.copiedPixels / width), static_cast<int>(x0 + width - 1u),
                  static_cast<int>(y0 + std::min(height - 1u, (state.copiedPixels + (sizeBytes + 4u) * 8u / bits) / width)));
    m_raster->beginWrite(pages, psm);

    const Writer write = access().write[psm & 63u];
    uint32_t column = state.copiedPixels % width, row = state.copiedPixels / width;
    const uint8_t *const end = data + sizeBytes;
    const auto put = [&](uint32_t value)
    {
        write(m_vram, buf.dbp, buf.dbw, (x0 + column) & 2047u, (y0 + row) & 2047u, value);
        ++state.copiedPixels;
        if (++column == width)
        {
            column = 0;
            ++row;
        }
    };

    if ((psm == GS_PSM_CT32 || psm == GS_PSM_Z32) && m_carryBytes == 0u && column == 0u && ((x0 | (y0 + row) | width) & 7u) == 0u)
    {
        // Whole blocks, which is nearly every texture upload.
        const size_t stride = static_cast<size_t>(width) * 4u;
        while (row + 8u <= height && static_cast<size_t>(end - data) >= stride * 8u)
        {
            for (uint32_t x = 0; x < width; x += 8u)
                GSRaster::storeBlock32(m_vram, psm, buf.dbp, buf.dbw, (x0 + x) & 2047u, (y0 + row) & 2047u, data + x * 4u, stride);
            data += stride * 8u;
            row += 8u;
            state.copiedPixels += width * 8u;
        }
    }
    if (bits >= 16u)
    {
        const uint32_t bytes = bits / 8u;
        while (state.copiedPixels < state.totalPixels && data < end)
        {
            if (m_carryBytes != 0u || static_cast<uint32_t>(end - data) < bytes)
            {
                while (m_carryBytes < bytes && data < end)
                    m_carry[m_carryBytes++] = *data++;
                if (m_carryBytes < bytes)
                    break;
                uint32_t value = 0;
                std::memcpy(&value, m_carry, bytes);
                m_carryBytes = 0u;
                put(value);
                continue;
            }
            uint32_t value = 0;
            std::memcpy(&value, data, bytes);
            data += bytes;
            put(value);
        }
    }
    else
    {
        for (; state.copiedPixels < state.totalPixels && data < end; ++data)
        {
            if (bits == 8u)
            {
                put(*data);
                continue;
            }
            put(*data & 15u);
            if (state.copiedPixels < state.totalPixels)
                put(*data >> 4u);
        }
    }
    if (state.copiedPixels >= state.totalPixels)
    {
        state.direction = 3u;
        state.totalPixels = 0u;
        return;
    }
    state.x = x0 + column;
    state.y = y0 + row;
}

void GSCpuBackend::LocalToLocal()
{
    const GSBitBltBuf &buf = m_transfer.bitbltbuf;
    const GSTrxPos &pos = m_transfer.trxpos;
    const uint32_t width = m_transfer.trxreg.rrw, height = m_transfer.trxreg.rrh;
    m_transferState.direction = 3u;
    if (width == 0u || height == 0u)
        return;
    GSPageSet source, destination;
    source.addRect(buf.spsm, buf.sbp, buf.sbw, pos.ssax, pos.ssay, pos.ssax + static_cast<int>(width) - 1, pos.ssay + static_cast<int>(height) - 1);
    destination.addRect(buf.dpsm, buf.dbp, buf.dbw, pos.dsax, pos.dsay, pos.dsax + static_cast<int>(width) - 1, pos.dsay + static_cast<int>(height) - 1);
    m_raster->beginRead(source);
    m_raster->beginWrite(destination, buf.dpsm);
    const Reader read = access().read[buf.spsm & 63u];
    const Writer write = access().write[buf.dpsm & 63u];
    for (uint32_t j = 0; j < height; ++j)
        for (uint32_t i = 0; i < width; ++i)
        {
            const uint32_t x = (pos.dir & 2u) != 0u ? width - i - 1u : i, y = (pos.dir & 1u) != 0u ? height - j - 1u : j;
            write(m_vram, buf.dbp, buf.dbw, (x + pos.dsax) & 2047u, (y + pos.dsay) & 2047u, read(m_vram, buf.sbp, buf.sbw, (x + pos.ssax) & 2047u, (y + pos.ssay) & 2047u));
        }
    m_transferState.copiedPixels = width * height;
}

void GSCpuBackend::LocalToHost()
{
    m_raster->finish();
    m_localToHost.clear();
    m_localToHostRead = 0u;
    const GSBitBltBuf &buf = m_transfer.bitbltbuf;
    const uint32_t width = m_transfer.trxreg.rrw, height = m_transfer.trxreg.rrh;
    const uint32_t bits = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(buf.spsm)));
    const Reader read = access().read[buf.spsm & 63u];
    m_localToHost.reserve((static_cast<size_t>(width) * height * bits + 7u) / 8u);
    uint32_t half = 0;
    bool pending = false;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t value = read(m_vram, buf.sbp, buf.sbw, (x + m_transfer.trxpos.ssax) & 2047u, (y + m_transfer.trxpos.ssay) & 2047u);
            if (bits == 4u)
            {
                if (pending)
                    m_localToHost.push_back(static_cast<uint8_t>(half | ((value & 15u) << 4u)));
                half = value & 15u;
                pending = !pending;
            }
            else
                for (uint32_t shift = 0; shift < bits; shift += 8u)
                    m_localToHost.push_back(static_cast<uint8_t>(value >> shift));
        }
    if (pending)
        m_localToHost.push_back(static_cast<uint8_t>(half));
    m_transferState.copiedPixels = width * height;
    m_transferState.localToHostPendingBytes = m_localToHost.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    WaitForQueue();
    if (!dst || m_localToHostRead >= m_localToHost.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHost.size() - m_localToHostRead);
    std::memcpy(dst, m_localToHost.data() + m_localToHostRead, count);
    m_localToHostRead += count;
    m_transferState.localToHostPendingBytes = m_localToHost.size() - m_localToHostRead;
    return static_cast<uint32_t>(count);
}

void GSCpuBackend::ClearFramebufferNow(const GSContext &c, uint32_t rgba)
{
    const uint8_t psm = c.frame.psm;
    if (c.frame.fbw == 0u || (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 && psm != GS_PSM_CT16 && psm != GS_PSM_CT16S))
        return;
    const uint32_t x0 = c.scissor.x0, y0 = c.scissor.y0, x1 = std::max<uint32_t>(x0, c.scissor.x1), y1 = std::max<uint32_t>(y0, c.scissor.y1);
    GSPageSet pages;
    pages.addRect(psm, framePageBaseToBlock(c.frame.fbp), c.frame.fbw, static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1), static_cast<int>(y1));
    m_raster->beginWrite(pages);
    if ((c.fba & 1u) != 0u && psm != GS_PSM_CT24)
        rgba |= 0x80000000u;
    uint32_t mask = c.frame.fbmsk;
    if (sixteenBit(psm))
    {
        const auto pack = [](uint32_t v) { return ((v >> 3u) & 0x1Fu) | ((v >> 6u) & 0x3E0u) | ((v >> 9u) & 0x7C00u) | ((v >> 16u) & 0x8000u); };
        rgba = pack(rgba);
        mask = pack(mask);
    }
    const Reader read = access().read[psm];
    const Writer write = access().write[psm];
    const uint32_t base = framePageBaseToBlock(c.frame.fbp);
    for (uint32_t y = y0; y <= y1; ++y)
        for (uint32_t x = x0; x <= x1; ++x)
            write(m_vram, base, c.frame.fbw, x, y, mask ? (rgba & ~mask) | (read(m_vram, base, c.frame.fbw, x, y) & mask) : rgba);
}

void GSCpuBackend::WriteVramNow(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    GSPageSet pages;
    pages.addRect(psm, base, bw, static_cast<int>(x), static_cast<int>(y), static_cast<int>(x), static_cast<int>(y));
    m_raster->beginWrite(pages);
    access().write[psm & 63u](m_vram, base, bw, x, y, value);
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    WaitForQueue();
    if (!m_vram)
        return 0u;
    m_raster->finish();
    return access().read[psm & 63u](m_vram, base, bw, x, y);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    WaitForQueue();
    out.clear();
    if (!m_vram)
        return;
    m_raster->finish();
    out.assign(m_vram, m_vram + m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    WaitForQueue();
    return m_transferState;
}

// ---- presentation ----------------------------------------------------------------------------------------

void GSCpuBackend::SetHiRes(GSHiRes *hires)
{
    m_hires.store(hires, std::memory_order_release);
    if (hires && m_async)
        return;
    WaitForQueue();
    if (m_raster)
    {
        m_raster->finish();
        m_raster->setHiRes(hires);
    }
}

bool GSCpuBackend::CapturedInHiRes(uint64_t number)
{
    std::lock_guard<std::mutex> lock(m_captureMutex);
    return number > m_nativeNumber && number <= m_captureNumber;
}

void GSCpuBackend::CaptureFrameNow(const GSPresentationRequest &display)
{
    creature_options::blankOfPicture[(m_captureNumber + 1u) % creature_options::blankOfPicture.size()].store(display.vsyncTick, std::memory_order_relaxed);
    GSHiRes *hires = m_hires.load(std::memory_order_acquire);
    bool sharp = false;
    if (hires)
    {
        m_raster->setHiRes(hires); // draws what is batched
        sharp = hires->capture(display, m_captureNumber + 1u);
    }
    m_keepSmall.store(sharp, std::memory_order_relaxed);
    m_raster->finish();
    std::shared_ptr<std::vector<uint8_t>> target;
    {
        std::lock_guard<std::mutex> lock(m_captureMutex);
        if (m_captureSpare && m_captureSpare.use_count() == 1)
            target = std::move(m_captureSpare);
    }
    if (!target)
        target = std::make_shared<std::vector<uint8_t>>(GSMem::MEMORY_SIZE);
    std::memcpy(target->data(), m_vram, GSMem::MEMORY_SIZE);
    {
        std::lock_guard<std::mutex> lock(m_captureMutex);
        m_captureSpare = std::move(m_captured);
        m_captured = std::move(target);
        m_capturedDisplay = display;
        ++m_captureNumber;
        if (!sharp)
            m_nativeNumber = m_captureNumber;
    }
    m_captureReady.notify_all();
}

uint64_t GSCpuBackend::WaitForCapture(uint64_t seen, std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(m_captureMutex);
    m_captureReady.wait_for(lock, timeout, [this, seen]() { return m_captureNumber != seen; });
    return m_captureNumber;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    GSPresentationRequest shown = request;
    std::shared_ptr<std::vector<uint8_t>> frame;
    if (m_async)
    {
        std::lock_guard<std::mutex> lock(m_captureMutex);
        frame = m_captured;
        if (frame)
        {
            // Registers and memory as they were at the same vblank. Live memory races the game, which can
            // already be clearing the buffer DISPFB still names.
            shown.pmode = m_capturedDisplay.pmode;
            shown.smode2 = m_capturedDisplay.smode2;
            shown.dispfb1 = m_capturedDisplay.dispfb1;
            shown.display1 = m_capturedDisplay.display1;
            shown.dispfb2 = m_capturedDisplay.dispfb2;
            shown.display2 = m_capturedDisplay.display2;
            shown.bgcolor = m_capturedDisplay.bgcolor;
            shown.vsyncTick = m_capturedDisplay.vsyncTick;
        }
    }
    if (frame)
        return presentFromLocalMemory(frame->data(), shown);
    if (m_async || !m_vram) // nothing drawn yet
        return {};
    WaitForQueue();
    m_raster->finish();
    return presentFromLocalMemory(m_vram, shown);
}
