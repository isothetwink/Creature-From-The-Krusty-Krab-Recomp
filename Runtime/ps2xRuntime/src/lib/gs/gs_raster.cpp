// Software rasterizer for the GS. See gs_raster.h.
//
// Work is split into batches. The GS thread sorts primitives into 16-row groups, decodes the textures they
// need and publishes the batch; workers then draw groups. A group of a batch waits for the same group of
// the batch before it, or for that whole batch when the render target changed, so every pixel sees its
// primitives in order. Textures are decoded copies, so uploads never have to wait for drawing unless they
// overwrite a render target.
#include "gs_raster.h"
#include "ThreadNaming.h"
#include "gs_hires.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <immintrin.h>
#include <malloc.h>

namespace
{
    constexpr uint32_t kVramMask = 4u * 1024u * 1024u - 1u;

    constexpr uint8_t kBlocks32[32] = {0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23, 8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31};
    constexpr uint8_t kBlocksZ32[32] = {24, 25, 28, 29, 8, 9, 12, 13, 26, 27, 30, 31, 10, 11, 14, 15, 16, 17, 20, 21, 0, 1, 4, 5, 18, 19, 22, 23, 2, 3, 6, 7};
    constexpr uint8_t kBlocks16[32] = {0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15, 16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31};
    constexpr uint8_t kBlocks16S[32] = {0, 2, 16, 18, 1, 3, 17, 19, 8, 10, 24, 26, 9, 11, 25, 27, 4, 6, 20, 22, 5, 7, 21, 23, 12, 14, 28, 30, 13, 15, 29, 31};
    constexpr uint8_t kBlocksZ16[32] = {24, 26, 16, 18, 25, 27, 17, 19, 28, 30, 20, 22, 29, 31, 21, 23, 8, 10, 0, 2, 9, 11, 1, 3, 12, 14, 4, 6, 13, 15, 5, 7};
    constexpr uint8_t kBlocksZ16S[32] = {24, 26, 8, 10, 25, 27, 9, 11, 16, 18, 0, 2, 17, 19, 1, 3, 28, 30, 12, 14, 29, 31, 13, 15, 20, 22, 4, 6, 21, 23, 5, 7};

    // A format's memory layout: page and block sizes as shifts, and the order of blocks in a page.
    struct Layout
    {
        const uint8_t *blocks;
        uint8_t pageW, pageH, blockW, blockH;
    };
    Layout layoutOf(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_Z32:
        case GS_PSM_Z24:
            return {kBlocksZ32, 6, 5, 3, 3};
        case GS_PSM_CT16:
            return {kBlocks16, 6, 6, 4, 3};
        case GS_PSM_CT16S:
            return {kBlocks16S, 6, 6, 4, 3};
        case GS_PSM_Z16:
            return {kBlocksZ16, 6, 6, 4, 3};
        case GS_PSM_Z16S:
            return {kBlocksZ16S, 6, 6, 4, 3};
        case GS_PSM_T8:
            return {kBlocks32, 7, 6, 4, 4};
        case GS_PSM_T4:
            return {kBlocks16, 7, 7, 5, 4};
        default:
            return {kBlocks32, 6, 5, 3, 3};
        }
    }
    bool is16(uint32_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S; }
    bool is24(uint32_t psm) { return psm == GS_PSM_CT24 || psm == GS_PSM_Z24; }
    bool isIndexed(uint32_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T4 || psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }
    bool isFourBit(uint32_t psm) { return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH; }

    uint32_t blockAddress(const Layout &l, uint32_t base, uint32_t bw, uint32_t bx, uint32_t by)
    {
        const uint32_t across = l.pageW - l.blockW, down = l.pageH - l.blockH;
        const uint32_t page = (by >> down) * ((bw * 64u) >> l.pageW) + (bx >> across);
        const uint32_t block = l.blocks[((by & ((1u << down) - 1u)) << across) | (bx & ((1u << across) - 1u))];
        return ((base + page * 32u + block) * 256u) & kVramMask;
    }

    // Positions of a block's pixels in its 256 bytes, in pixel units, taken from the reference accessors.
    struct Permutations
    {
        uint8_t p32[64], p16[128], p8[256];
        uint16_t p4[512];
        Permutations()
        {
            GSMem::InitLookupTables();
            for (uint32_t i = 0; i < 64u; ++i)
                p32[i] = static_cast<uint8_t>(GSMem::TargetPixelOffset(GS_PSM_CT32)(0, 1, i & 7u, i >> 3u) / 4u);
            for (uint32_t i = 0; i < 128u; ++i)
                p16[i] = static_cast<uint8_t>(GSMem::TargetPixelOffset(GS_PSM_CT16)(0, 1, i & 15u, i >> 4u) / 2u);
            std::vector<uint8_t> scratch(16384u);
            for (uint32_t i = 0; i < 256u; ++i)
            {
                std::fill(scratch.begin(), scratch.end(), uint8_t{0});
                GSMem::WriteP8(scratch.data(), 0, 2, i & 15u, i >> 4u, 0xFFu);
                p8[i] = static_cast<uint8_t>(std::find(scratch.begin(), scratch.end(), 0xFFu) - scratch.begin());
            }
            for (uint32_t i = 0; i < 512u; ++i)
            {
                std::fill(scratch.begin(), scratch.end(), uint8_t{0});
                GSMem::WriteP4(scratch.data(), 0, 2, i & 31u, i >> 5u, 0xFu);
                const auto at = std::find_if(scratch.begin(), scratch.end(), [](uint8_t b) { return b != 0u; });
                p4[i] = static_cast<uint16_t>((at - scratch.begin()) * 2 + (*at == 0xF0u ? 1 : 0));
            }
        }
    };
    const Permutations &permutations()
    {
        static const Permutations table;
        return table;
    }

    // Two rows of eight 32-bit words share a 64-byte column. A row of sixteen 16-bit pixels takes the place of
    // eight words: the left eight pixels are their low halves, the right eight the high ones.
    __forceinline __m256i rowOf(__m256i a, __m256i b, uint32_t half)
    {
        return _mm256_permute4x64_epi64(half ? _mm256_unpackhi_epi64(a, b) : _mm256_unpacklo_epi64(a, b), 0xD8);
    }
    __forceinline void storeRow(uint8_t *p, __m256i a, __m256i b, uint32_t half, __m256i v)
    {
        const __m256i m = _mm256_permute4x64_epi64(v, 0xD8);
        if (half)
        {
            a = _mm256_blend_epi32(a, _mm256_unpacklo_epi64(m, m), 0xCC);
            b = _mm256_blend_epi32(b, m, 0xCC);
        }
        else
        {
            a = _mm256_blend_epi32(a, m, 0x33);
            b = _mm256_blend_epi32(b, _mm256_unpackhi_epi64(m, m), 0x33);
        }
        _mm256_store_si256(reinterpret_cast<__m256i *>(p), a);
        _mm256_store_si256(reinterpret_cast<__m256i *>(p + 32), b);
    }

    // Addresses of the 64-byte columns of one row of a render target.
    struct RowAddress
    {
        uint32_t base, half;
        const uint8_t *blocks;
        bool sixteen;
        RowAddress(uint32_t psmIs16, const uint8_t *table, uint32_t baseBlock, uint32_t bw, uint32_t y)
        {
            sixteen = psmIs16 != 0u;
            const uint32_t column = ((y & 7u) >> 1u) * 64u;
            half = y & 1u;
            if (sixteen)
            {
                base = baseBlock * 256u + (y >> 6u) * bw * 8192u + column;
                blocks = table + ((y >> 3u) & 7u) * 4u;
            }
            else
            {
                base = baseBlock * 256u + (y >> 5u) * bw * 8192u + column;
                blocks = table + ((y >> 3u) & 3u) * 8u;
            }
        }
        __forceinline uint32_t at(uint32_t group) const // group = x / 8
        {
            const uint32_t block = sixteen ? blocks[(group >> 1u) & 3u] : blocks[group & 7u];
            return (base + (group >> 3u) * 8192u + block * 256u) & kVramMask;
        }
    };

    __forceinline __m256i expand16(__m256i v)
    {
        const auto part = [&](int mask, int shift) { return _mm256_slli_epi32(_mm256_and_si256(v, _mm256_set1_epi32(mask)), shift); };
        return _mm256_or_si256(_mm256_or_si256(part(0x1F, 3), part(0x3E0, 6)), _mm256_or_si256(part(0x7C00, 9), part(0x8000, 16)));
    }
    __forceinline __m256i pack16(__m256i c)
    {
        const auto part = [&](int shift, int mask) { return _mm256_and_si256(_mm256_srli_epi32(c, shift), _mm256_set1_epi32(mask)); };
        return _mm256_or_si256(_mm256_or_si256(part(3, 0x1F), part(6, 0x3E0)), _mm256_or_si256(part(9, 0x7C00), part(16, 0x8000)));
    }

    // Texel alpha of formats without a full one.
    __forceinline __m256i applyTexa(__m256i c, const GSTexaReg &texa, bool sixteen)
    {
        const __m256i rgb = _mm256_and_si256(c, _mm256_set1_epi32(0xFFFFFF));
        __m256i alpha = _mm256_set1_epi32(static_cast<int>(static_cast<uint32_t>(texa.ta0) << 24u));
        if (texa.aem)
            alpha = _mm256_andnot_si256(_mm256_cmpeq_epi32(rgb, _mm256_setzero_si256()), alpha);
        if (sixteen)
            alpha = _mm256_blendv_epi8(alpha, _mm256_set1_epi32(static_cast<int>(static_cast<uint32_t>(texa.ta1) << 24u)), _mm256_srai_epi32(c, 31));
        return _mm256_or_si256(rgb, alpha);
    }

    uint64_t mix(uint64_t a, uint64_t b)
    {
        uint64_t hi;
        const uint64_t lo = _umul128(a ^ 0xA0761D6478BD642Full, b ^ 0xE7037ED1A0B428DBull, &hi);
        return lo ^ hi;
    }
    struct Hasher
    {
        __m256i a = _mm256_set_epi64x(0x165667B19E3779F9, 0x27D4EB2F165667C5, 0x9E3779B185EBCA87, 0x4CF5AD432745937F);
        __m256i b = _mm256_set_epi64x(0x52DCE72938495AB5, 0x71D67FFFEDA60000, 0x0EEB44ACCD95A1F7, 0x38495AB5C2B2AE3D);
        __m256i key = _mm256_set_epi64x(0x1CAD21F72C81017C, 0x3F349CE33F76FAA8, 0x1D4F0BC7C7BBDCF9, 0x2B16BE587D47FC72);
        void block(const uint8_t *p) // 256 bytes
        {
            for (int i = 0; i < 4; ++i, p += 64)
            {
                step(a, _mm256_load_si256(reinterpret_cast<const __m256i *>(p)));
                step(b, _mm256_load_si256(reinterpret_cast<const __m256i *>(p + 32)));
                key = _mm256_add_epi64(key, _mm256_set1_epi64x(0x4F1BBCDD5A3C9E1B));
            }
            a = _mm256_xor_si256(a, _mm256_srli_epi64(a, 47));
            b = _mm256_xor_si256(b, _mm256_srli_epi64(b, 47));
            a = _mm256_add_epi64(_mm256_mul_epu32(a, _mm256_set1_epi64x(0x9E3779B1)), _mm256_slli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(a, 32), _mm256_set1_epi64x(0x9E3779B1)), 32));
            b = _mm256_add_epi64(_mm256_mul_epu32(b, _mm256_set1_epi64x(0x85EBCA77)), _mm256_slli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(b, 32), _mm256_set1_epi64x(0x85EBCA77)), 32));
        }
        void step(__m256i &acc, __m256i data)
        {
            const __m256i k = _mm256_xor_si256(data, key);
            acc = _mm256_add_epi64(acc, _mm256_shuffle_epi32(data, 0x4E));
            acc = _mm256_add_epi64(acc, _mm256_mul_epu32(k, _mm256_srli_epi64(k, 32)));
        }
        uint64_t finish() const
        {
            alignas(32) uint64_t v[8];
            _mm256_store_si256(reinterpret_cast<__m256i *>(v), a);
            _mm256_store_si256(reinterpret_cast<__m256i *>(v + 4), b);
            return mix(mix(v[0], v[1]) ^ mix(v[2], v[3]), mix(v[4], v[5]) ^ mix(v[6], v[7]));
        }
    };

    void pause(uint32_t &spins)
    {
        if (++spins < 4096u)
            _mm_pause();
        else
            std::this_thread::yield();
    }
}

void GSPageSet::addRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, int x0, int y0, int x1, int y1)
{
    if (x1 < x0 || y1 < y0)
        return;
    const Layout l = layoutOf(psm);
    const uint32_t stride = (bw * 64u) >> l.pageW;
    const uint32_t first = baseBlock >> 5u;
    const uint32_t spill = (baseBlock & 31u) != 0u ? 1u : 0u; // blocks past a page's end land in the next one
    for (uint32_t py = static_cast<uint32_t>(y0) >> l.pageH; py <= static_cast<uint32_t>(y1) >> l.pageH; ++py)
        for (uint32_t px = static_cast<uint32_t>(x0) >> l.pageW; px <= (static_cast<uint32_t>(x1) >> l.pageW) + spill; ++px)
            add(first + py * stride + px);
}

void GSRaster::loadRow8(const uint8_t *vram, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t *out)
{
    const RowAddress row(is16(psm), layoutOf(psm).blocks, baseBlock, bw, y);
    const uint8_t *p = vram + row.at(x >> 3u);
    __m256i v = rowOf(_mm256_load_si256(reinterpret_cast<const __m256i *>(p)), _mm256_load_si256(reinterpret_cast<const __m256i *>(p + 32)), row.half);
    if (row.sixteen)
        v = ((x >> 3u) & 1u) ? _mm256_srli_epi32(v, 16) : _mm256_and_si256(v, _mm256_set1_epi32(0xFFFF));
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out), v);
}

void GSRaster::storeBlock32(uint8_t *vram, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, const uint8_t *src, size_t stride)
{
    uint8_t *p = vram + blockAddress(layoutOf(psm), baseBlock, bw, x >> 3u, y >> 3u);
    for (int i = 0; i < 4; ++i, p += 64, src += stride * 2u)
    {
        const __m256i r0 = _mm256_permute4x64_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(src)), 0xD8);
        const __m256i r1 = _mm256_permute4x64_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + stride)), 0xD8);
        _mm256_store_si256(reinterpret_cast<__m256i *>(p), _mm256_unpacklo_epi64(r0, r1));
        _mm256_store_si256(reinterpret_cast<__m256i *>(p + 32), _mm256_unpackhi_epi64(r0, r1));
    }
}

// ---- state -----------------------------------------------------------------------------------------------

struct GSRaster::Texture
{
    uint32_t *texels = nullptr;
    size_t capacity = 0;
    uint32_t w = 0, h = 0;
    uint32_t psm = 0, tbp = 0, tbw = 0;
    GSTexaReg texa{};
    bool lazy = false;         // a render target: decoded tile by tile as primitives need it
    uint64_t tiles[4]{};       // 64x64 tiles already decoded
    uint32_t palette[256]{};
    uint64_t lastUse = 0;
    std::shared_ptr<GSHiResImage> image; // the same on the graphics card
    Texture() = default;
    ~Texture() { _aligned_free(texels); }
    void reserve(size_t count)
    {
        if (count <= capacity)
            return;
        _aligned_free(texels);
        texels = static_cast<uint32_t *>(_aligned_malloc(count * 4u, 64));
        capacity = count;
        if (!texels)
            throw std::bad_alloc();
    }
};

namespace
{
    enum Variant : uint32_t
    {
        kTextured = 1,
        kLinear = 2,
        kShaded = 4,
        kBlended = 8,
        kFogged = 16,
        kVariants = 32
    };
    struct Prim
    {
        uint32_t state;
        uint32_t pad[7];
        GSRasterVertex v[3];
    };
}

struct alignas(32) GSRaster::State
{
    __m256i texAnd[2], texOr[2], texLo[2], texHi[2];
    __m256i dither[4];
    uint32_t frameBase, frameWidth, frame16;
    const uint8_t *frameBlocks;
    uint32_t depthBase, depth16;
    const uint8_t *depthBlocks;
    uint32_t framePsm, depthPsm;
    uint32_t depthMax, depthKeep; // bits of the depth word that are not depth
    uint32_t frameMask;           // bits drawing may change
    uint32_t type, variant;
    uint32_t ztst;
    bool depthRead, depthWrite, alphaTest, rgbOnly, destTest, destBit, fba, pabe, colclamp, dithered;
    uint8_t atst, afail;
    int aref;
    uint8_t blendA, blendB, blendC, blendD;
    int fix;
    uint32_t fogColor;
    int x0, y0, x1, y1; // scissor, end exclusive
    int ofx, ofy;
    const uint32_t *texels;
    uint32_t texStride;
    float texW, texH;
    uint8_t tfx;
    bool tcc, fst, iip;
};

struct GSRaster::Batch
{
    std::vector<State> states;
    std::vector<Prim> prims;
    std::array<std::vector<uint32_t>, kGroups> bins;
    std::vector<std::shared_ptr<Texture>> textures;
    std::vector<GSHiResState> hiresStates;
    std::vector<GSHiResTexture> hiresTextures;
    int bounds[4]{}; // of its primitives, for drawing in high resolution
    GSPageSet written, touched;
    uint64_t pixels = 0;
    // Batches that must be complete before this one draws: all of those before the last change of target,
    // since rows of one target can overlap other rows of another.
    uint64_t after = 0;
    std::atomic<uint32_t> left{0};
};

// ---- drawing ---------------------------------------------------------------------------------------------

namespace
{
    using State = GSRaster::State;

    struct Plane
    {
        __m256 ramp, step;
        float v, dx, dy;
        void set(float value, float gx, float gy)
        {
            v = value;
            dx = gx;
            dy = gy;
            ramp = _mm256_mul_ps(_mm256_set1_ps(gx), _mm256_set_ps(7, 6, 5, 4, 3, 2, 1, 0));
            step = _mm256_set1_ps(gx * 8.0f);
        }
        __forceinline __m256 at(float fx, float fy) const { return _mm256_add_ps(_mm256_set1_ps(v + dx * fx + dy * fy), ramp); }
    };
    struct Planes
    {
        Plane r, g, b, a, f, s, t, q;
        __m256i rb, ga, fog; // constant colour and fog
        float x0, y0;
        double z, zdx, zdy, zmin, zmax;
        bool zflat, perspective;
    };

    alignas(32) const int kFrom[8][8] = {{-1, -1, -1, -1, -1, -1, -1, -1}, {0, -1, -1, -1, -1, -1, -1, -1}, {0, 0, -1, -1, -1, -1, -1, -1}, {0, 0, 0, -1, -1, -1, -1, -1}, {0, 0, 0, 0, -1, -1, -1, -1}, {0, 0, 0, 0, 0, -1, -1, -1}, {0, 0, 0, 0, 0, 0, -1, -1}, {0, 0, 0, 0, 0, 0, 0, -1}};

    __forceinline __m256i toFixed(__m256 v) { return _mm256_cvttps_epi32(_mm256_floor_ps(v)); }
    __forceinline __m256i both(__m256i v) { return _mm256_or_si256(v, _mm256_slli_epi32(v, 16)); }

    // Pixels [xl, xr) of row y.
    template <uint32_t F>
    __forceinline void drawRow(const State &s, const Planes &g, int y, int xl, int xr, uint8_t *vram)
    {
        const __m256i zero = _mm256_setzero_si256();
        const __m256i byteMask = _mm256_set1_epi32(0x00FF00FF);
        const __m256i signBit = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        int x = xl & ~7;
        const float fx = static_cast<float>(x) - g.x0, fy = static_cast<float>(y) - g.y0;

        const RowAddress frameRow(s.frame16, s.frameBlocks, s.frameBase, s.frameWidth, static_cast<uint32_t>(y));
        const RowAddress depthRow(s.depth16, s.depthBlocks, s.depthBase, s.frameWidth, static_cast<uint32_t>(y));

        __m256 r, gr, b, a, f, ts, tt, tq;
        if constexpr (F & kShaded)
        {
            r = g.r.at(fx, fy);
            gr = g.g.at(fx, fy);
            b = g.b.at(fx, fy);
            a = g.a.at(fx, fy);
        }
        if constexpr (F & kFogged)
            f = g.f.at(fx, fy);
        if constexpr (F & kTextured)
        {
            ts = g.s.at(fx, fy);
            tt = g.t.at(fx, fy);
            tq = g.q.at(fx, fy);
        }
        const bool depth = s.depthRead || s.depthWrite;
        __m256d z0, z1, zstep;
        __m256i zs = zero;
        if (depth)
        {
            const double start = g.z + g.zdx * static_cast<double>(fx) + g.zdy * static_cast<double>(fy);
            if (g.zflat)
                zs = _mm256_set1_epi32(static_cast<int>(static_cast<uint32_t>(g.zmin) ^ 0x80000000u));
            else
            {
                const __m256d dx = _mm256_set1_pd(g.zdx);
                z0 = _mm256_add_pd(_mm256_set1_pd(start), _mm256_mul_pd(dx, _mm256_set_pd(3, 2, 1, 0)));
                z1 = _mm256_add_pd(_mm256_set1_pd(start), _mm256_mul_pd(dx, _mm256_set_pd(7, 6, 5, 4)));
                zstep = _mm256_set1_pd(g.zdx * 8.0);
            }
        }

        for (; x < xr; x += 8)
        {
            __m256i mask = _mm256_set1_epi32(-1);
            if (x < xl)
                mask = _mm256_load_si256(reinterpret_cast<const __m256i *>(kFrom[xl & 7]));
            if (x + 8 > xr)
                mask = _mm256_andnot_si256(_mm256_load_si256(reinterpret_cast<const __m256i *>(kFrom[xr & 7])), mask);

            // Depth.
            const bool high = (x & 8) != 0; // which halves of the words, in 16-bit formats
            uint8_t *depthPixels = nullptr;
            __m256i da, db, depthWords;
            if (depth)
            {
                if (!g.zflat)
                {
                    const __m256d lo = _mm256_set1_pd(g.zmin), hi = _mm256_set1_pd(g.zmax), bias = _mm256_set1_pd(2147483648.0);
                    const __m128i a0 = _mm256_cvttpd_epi32(_mm256_sub_pd(_mm256_floor_pd(_mm256_min_pd(_mm256_max_pd(z0, lo), hi)), bias));
                    const __m128i a1 = _mm256_cvttpd_epi32(_mm256_sub_pd(_mm256_floor_pd(_mm256_min_pd(_mm256_max_pd(z1, lo), hi)), bias));
                    zs = _mm256_inserti128_si256(_mm256_castsi128_si256(a0), a1, 1);
                    z0 = _mm256_add_pd(z0, zstep);
                    z1 = _mm256_add_pd(z1, zstep);
                }
                depthPixels = vram + depthRow.at(static_cast<uint32_t>(x) >> 3u);
                da = _mm256_load_si256(reinterpret_cast<const __m256i *>(depthPixels));
                db = _mm256_load_si256(reinterpret_cast<const __m256i *>(depthPixels + 32));
                depthWords = rowOf(da, db, depthRow.half);
                if (s.depthRead)
                {
                    __m256i stored = depthWords;
                    if (s.depth16)
                        stored = high ? _mm256_srli_epi32(stored, 16) : _mm256_and_si256(stored, _mm256_set1_epi32(0xFFFF));
                    else if (s.depthKeep)
                        stored = _mm256_and_si256(stored, _mm256_set1_epi32(0xFFFFFF));
                    stored = _mm256_xor_si256(stored, signBit);
                    if (s.ztst == 2u)
                        mask = _mm256_andnot_si256(_mm256_cmpgt_epi32(stored, zs), mask);
                    else
                        mask = _mm256_and_si256(mask, _mm256_cmpgt_epi32(zs, stored));
                }
            }

            if (!_mm256_testz_si256(mask, mask))
            {
                // Destination.
                uint8_t *framePixels = vram + frameRow.at(static_cast<uint32_t>(x) >> 3u);
                const __m256i fa = _mm256_load_si256(reinterpret_cast<const __m256i *>(framePixels));
                const __m256i fb = _mm256_load_si256(reinterpret_cast<const __m256i *>(framePixels + 32));
                const __m256i frameWords = rowOf(fa, fb, frameRow.half);
                __m256i dst = frameWords;
                if (s.frame16)
                    dst = expand16(high ? _mm256_srli_epi32(dst, 16) : _mm256_and_si256(dst, _mm256_set1_epi32(0xFFFF)));
                else if (s.framePsm == GS_PSM_CT24)
                    dst = _mm256_or_si256(_mm256_and_si256(dst, _mm256_set1_epi32(0xFFFFFF)), signBit);
                if (s.destTest)
                {
                    const __m256i set = _mm256_srai_epi32(dst, 31);
                    mask = s.destBit ? _mm256_and_si256(mask, set) : _mm256_andnot_si256(set, mask);
                }

                // Colour as 16-bit lanes: red and blue, green and alpha.
                __m256i rb = g.rb, ga = g.ga;
                if constexpr (F & kShaded)
                {
                    const __m256 lo = _mm256_setzero_ps(), hi = _mm256_set1_ps(255.0f);
                    const auto channel = [&](__m256 v) { return _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(v, lo), hi)); };
                    rb = _mm256_or_si256(channel(r), _mm256_slli_epi32(channel(b), 16));
                    ga = _mm256_or_si256(channel(gr), _mm256_slli_epi32(channel(a), 16));
                }
                if constexpr (F & kTextured)
                {
                    __m256 su = ts, tv = tt;
                    if (g.perspective)
                    {
                        const __m256 inverse = _mm256_div_ps(_mm256_set1_ps(1.0f), tq);
                        su = _mm256_mul_ps(su, inverse);
                        tv = _mm256_mul_ps(tv, inverse);
                    }
                    __m256i u = toFixed(su), v = toFixed(tv);
                    const auto wrap = [&](__m256i c, int axis)
                    {
                        c = _mm256_min_epi32(_mm256_max_epi32(c, s.texLo[axis]), s.texHi[axis]);
                        return _mm256_or_si256(_mm256_and_si256(c, s.texAnd[axis]), s.texOr[axis]);
                    };
                    const __m256i stride = _mm256_set1_epi32(static_cast<int>(s.texStride));
                    const int *texels = reinterpret_cast<const int *>(s.texels);
                    __m256i trb, tga;
                    if constexpr (F & kLinear)
                    {
                        const __m256i eight = _mm256_set1_epi32(8), fifteen = _mm256_set1_epi32(15), one = _mm256_set1_epi32(1);
                        u = _mm256_sub_epi32(u, eight);
                        v = _mm256_sub_epi32(v, eight);
                        const __m256i fu = both(_mm256_and_si256(u, fifteen)), fv = both(_mm256_and_si256(v, fifteen));
                        u = _mm256_srai_epi32(u, 4);
                        v = _mm256_srai_epi32(v, 4);
                        const __m256i u0 = wrap(u, 0), u1 = wrap(_mm256_add_epi32(u, one), 0);
                        const __m256i v0 = _mm256_mullo_epi32(wrap(v, 1), stride), v1 = _mm256_mullo_epi32(wrap(_mm256_add_epi32(v, one), 1), stride);
                        const __m256i c00 = _mm256_i32gather_epi32(texels, _mm256_add_epi32(v0, u0), 4);
                        const __m256i c10 = _mm256_i32gather_epi32(texels, _mm256_add_epi32(v0, u1), 4);
                        const __m256i c01 = _mm256_i32gather_epi32(texels, _mm256_add_epi32(v1, u0), 4);
                        const __m256i c11 = _mm256_i32gather_epi32(texels, _mm256_add_epi32(v1, u1), 4);
                        const auto blend = [&](__m256i p00, __m256i p10, __m256i p01, __m256i p11)
                        {
                            const __m256i top = _mm256_add_epi16(_mm256_slli_epi16(p00, 4), _mm256_mullo_epi16(_mm256_sub_epi16(p10, p00), fu));
                            const __m256i bottom = _mm256_add_epi16(_mm256_slli_epi16(p01, 4), _mm256_mullo_epi16(_mm256_sub_epi16(p11, p01), fu));
                            return _mm256_srli_epi16(_mm256_add_epi16(_mm256_slli_epi16(top, 4), _mm256_mullo_epi16(_mm256_sub_epi16(bottom, top), fv)), 8);
                        };
                        const auto low = [&](__m256i c) { return _mm256_and_si256(c, byteMask); };
                        const auto high = [&](__m256i c) { return _mm256_srli_epi16(c, 8); };
                        trb = blend(low(c00), low(c10), low(c01), low(c11));
                        tga = blend(high(c00), high(c10), high(c01), high(c11));
                    }
                    else
                    {
                        const __m256i u0 = wrap(_mm256_srai_epi32(u, 4), 0);
                        const __m256i v0 = _mm256_mullo_epi32(wrap(_mm256_srai_epi32(v, 4), 1), stride);
                        const __m256i c = _mm256_i32gather_epi32(texels, _mm256_add_epi32(v0, u0), 4);
                        trb = _mm256_and_si256(c, byteMask);
                        tga = _mm256_srli_epi16(c, 8);
                    }
                    const __m256i full = _mm256_set1_epi16(255);
                    const __m256i vertexGa = ga;
                    if (s.tfx == 0u)
                    {
                        rb = _mm256_min_epu16(_mm256_srli_epi16(_mm256_mullo_epi16(trb, rb), 7), full);
                        ga = _mm256_min_epu16(_mm256_srli_epi16(_mm256_mullo_epi16(tga, ga), 7), full);
                    }
                    else if (s.tfx == 1u)
                    {
                        rb = trb;
                        ga = tga;
                    }
                    else
                    {
                        const __m256i av = _mm256_srli_epi32(ga, 16);
                        const __m256i a2 = both(av);
                        rb = _mm256_min_epu16(_mm256_add_epi16(_mm256_srli_epi16(_mm256_mullo_epi16(trb, rb), 7), a2), full);
                        const __m256i green = _mm256_min_epu16(_mm256_add_epi16(_mm256_srli_epi16(_mm256_mullo_epi16(tga, ga), 7), a2), full);
                        const __m256i alpha = s.tfx == 2u ? _mm256_min_epu16(_mm256_add_epi16(tga, a2), full) : tga;
                        ga = _mm256_blend_epi16(green, alpha, 0xAA);
                    }
                    if (!s.tcc)
                        ga = _mm256_blend_epi16(ga, vertexGa, 0xAA);
                }
                if constexpr (F & kFogged)
                {
                    const __m256i amount = both(_mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(f, _mm256_setzero_ps()), _mm256_set1_ps(255.0f))));
                    const __m256i rest = _mm256_sub_epi16(_mm256_set1_epi16(255), amount);
                    const __m256i fogRb = _mm256_set1_epi32(static_cast<int>(s.fogColor & 0x00FF00FFu)), fogG = _mm256_set1_epi32(static_cast<int>((s.fogColor >> 8u) & 0xFFu));
                    rb = _mm256_srli_epi16(_mm256_add_epi16(_mm256_mullo_epi16(rb, amount), _mm256_mullo_epi16(fogRb, rest)), 8);
                    ga = _mm256_blend_epi16(_mm256_srli_epi16(_mm256_add_epi16(_mm256_mullo_epi16(ga, amount), _mm256_mullo_epi16(fogG, rest)), 8), ga, 0xAA);
                }

                // Alpha test.
                const __m256i alpha = _mm256_srli_epi32(ga, 16);
                __m256i frameMask = mask, depthMask = mask, alphaPass = _mm256_set1_epi32(-1);
                if (s.alphaTest)
                {
                    const __m256i ref = _mm256_set1_epi32(s.aref);
                    __m256i pass;
                    switch (s.atst)
                    {
                    case 0: pass = zero; break;
                    case 2: pass = _mm256_cmpgt_epi32(ref, alpha); break;
                    case 3: pass = _mm256_xor_si256(_mm256_cmpgt_epi32(alpha, ref), _mm256_set1_epi32(-1)); break;
                    case 4: pass = _mm256_cmpeq_epi32(alpha, ref); break;
                    case 5: pass = _mm256_xor_si256(_mm256_cmpgt_epi32(ref, alpha), _mm256_set1_epi32(-1)); break;
                    case 6: pass = _mm256_cmpgt_epi32(alpha, ref); break;
                    default: pass = _mm256_xor_si256(_mm256_cmpeq_epi32(alpha, ref), _mm256_set1_epi32(-1)); break;
                    }
                    switch (s.afail)
                    {
                    case 0: frameMask = depthMask = _mm256_and_si256(mask, pass); break;
                    case 1: depthMask = _mm256_and_si256(mask, pass); break;
                    case 2: frameMask = _mm256_and_si256(mask, pass); break;
                    default:
                        depthMask = _mm256_and_si256(mask, pass);
                        if (s.rgbOnly)
                            alphaPass = _mm256_or_si256(pass, _mm256_set1_epi32(0xFFFFFF));
                        break;
                    }
                }

                if (s.depthWrite)
                {
                    __m256i value = _mm256_xor_si256(zs, signBit);
                    __m256i bits = depthMask;
                    if (s.depth16)
                    {
                        value = both(value);
                        bits = _mm256_and_si256(bits, _mm256_set1_epi32(high ? static_cast<int>(0xFFFF0000u) : 0xFFFF));
                    }
                    else if (s.depthKeep)
                        bits = _mm256_and_si256(bits, _mm256_set1_epi32(0xFFFFFF));
                    storeRow(depthPixels, da, db, depthRow.half, _mm256_blendv_epi8(depthWords, value, bits));
                }

                if (!_mm256_testz_si256(frameMask, frameMask))
                {
                    if constexpr (F & kBlended)
                    {
                        const __m256i drb = _mm256_and_si256(dst, byteMask), dga = _mm256_srli_epi16(dst, 8);
                        const auto pick = [&](uint8_t sel, __m256i source, __m256i dest) { return sel == 0u ? source : sel == 1u ? dest : zero; };
                        const __m256i c = _mm256_slli_epi16(s.blendC == 0u ? both(alpha) : s.blendC == 1u ? both(_mm256_srli_epi32(dst, 24)) : _mm256_set1_epi16(static_cast<short>(s.fix)), 5);
                        const auto blend = [&](__m256i source, __m256i dest)
                        {
                            const __m256i difference = _mm256_sub_epi16(pick(s.blendA, source, dest), pick(s.blendB, source, dest));
                            const __m256i v = _mm256_add_epi16(_mm256_mulhi_epi16(_mm256_slli_epi16(difference, 4), c), pick(s.blendD, source, dest));
                            return s.colclamp ? _mm256_min_epi16(_mm256_max_epi16(v, zero), _mm256_set1_epi16(255)) : _mm256_and_si256(v, _mm256_set1_epi16(255));
                        };
                        __m256i nrb = blend(rb, drb);
                        __m256i nga = _mm256_blend_epi16(blend(ga, dga), ga, 0xAA);
                        if (s.pabe)
                        {
                            const __m256i on = _mm256_srai_epi32(_mm256_slli_epi32(alpha, 24), 31);
                            nrb = _mm256_blendv_epi8(rb, nrb, on);
                            nga = _mm256_blendv_epi8(ga, nga, on);
                        }
                        rb = nrb;
                        ga = nga;
                    }
                    if (s.dithered)
                    {
                        const __m256i d = s.dither[y & 3];
                        const auto apply = [&](__m256i c)
                        {
                            c = _mm256_add_epi16(c, d);
                            return s.colclamp ? _mm256_min_epi16(_mm256_max_epi16(c, zero), _mm256_set1_epi16(255)) : _mm256_and_si256(c, _mm256_set1_epi16(255));
                        };
                        rb = apply(rb);
                        ga = _mm256_blend_epi16(apply(ga), ga, 0xAA);
                    }
                    if (s.fba)
                        ga = _mm256_or_si256(ga, _mm256_set1_epi32(0x00800000));
                    const __m256i color = _mm256_or_si256(rb, _mm256_slli_epi32(ga, 8));
                    const __m256i bits = _mm256_and_si256(_mm256_and_si256(frameMask, alphaPass), _mm256_set1_epi32(static_cast<int>(s.frameMask)));
                    __m256i result;
                    if (s.frame16)
                    {
                        const __m256i mixed = pack16(_mm256_or_si256(_mm256_andnot_si256(bits, dst), _mm256_and_si256(bits, color)));
                        result = high ? _mm256_blend_epi16(frameWords, _mm256_slli_epi32(mixed, 16), 0xAA) : _mm256_blend_epi16(frameWords, mixed, 0x55);
                    }
                    else
                        result = _mm256_or_si256(_mm256_andnot_si256(bits, frameWords), _mm256_and_si256(bits, color));
                    storeRow(framePixels, fa, fb, frameRow.half, result);
                }
            }

            if constexpr (F & kShaded)
            {
                r = _mm256_add_ps(r, g.r.step);
                gr = _mm256_add_ps(gr, g.g.step);
                b = _mm256_add_ps(b, g.b.step);
                a = _mm256_add_ps(a, g.a.step);
            }
            if constexpr (F & kFogged)
                f = _mm256_add_ps(f, g.f.step);
            if constexpr (F & kTextured)
            {
                ts = _mm256_add_ps(ts, g.s.step);
                tt = _mm256_add_ps(tt, g.t.step);
                tq = _mm256_add_ps(tq, g.q.step);
            }
        }
    }

    int ceil16(int v) { return (v + 15) >> 4; }

    // Where an edge crosses pixel rows, as the first pixel at or right of it. Exact, so neighbours sharing an
    // edge neither overlap nor leave a gap.
    struct Edge
    {
        int64_t q, r, qs, rs, d;
        static int64_t floorDiv(int64_t n, int64_t d)
        {
            const int64_t q = n / d;
            return q - ((n % d) < 0 ? 1 : 0);
        }
        void start(int xa, int ya, int xb, int yb, int row)
        {
            const int64_t dy = yb - ya, dx = xb - xa;
            d = 16 * dy;
            const int64_t n = static_cast<int64_t>(xa) * dy + (16 * static_cast<int64_t>(row) - ya) * dx + d - 1;
            q = floorDiv(n, d);
            r = n - q * d;
            qs = floorDiv(16 * dx, d);
            rs = 16 * dx - qs * d;
        }
        void next()
        {
            q += qs;
            r += rs;
            if (r >= d)
            {
                r -= d;
                ++q;
            }
        }
    };

    void setConstants(const State &s, const GSRasterVertex &v, Planes &g)
    {
        g.rb = _mm256_set1_epi32(static_cast<int>(v.rgba & 0x00FF00FFu));
        g.ga = _mm256_set1_epi32(static_cast<int>((v.rgba >> 8u) & 0x00FF00FFu));
        (void)s;
    }
    void clampDepth(const State &s, Planes &g)
    {
        g.zmin = std::min(g.zmin, static_cast<double>(s.depthMax));
        g.zmax = std::min(g.zmax, static_cast<double>(s.depthMax));
        g.zflat = g.zmin == g.zmax;
    }
    // Texel coordinates in sixteenths, over q when the primitive needs a division per pixel.
    void textureCoordinates(const State &s, const GSRasterVertex *v, int n, Planes &g, float *u, float *w, float *q)
    {
        if (s.fst)
        {
            for (int i = 0; i < n; ++i)
            {
                u[i] = v[i].u;
                w[i] = v[i].v;
                q[i] = 1.0f;
            }
            g.perspective = false;
            return;
        }
        const float sx = s.texW * 16.0f, sy = s.texH * 16.0f;
        g.perspective = false;
        for (int i = 1; i < n; ++i)
            g.perspective |= v[i].q != v[0].q;
        for (int i = 0; i < n; ++i)
        {
            u[i] = v[i].s * sx;
            w[i] = v[i].t * sy;
            q[i] = v[i].q;
            if (!g.perspective)
            {
                const float inverse = v[i].q != 0.0f ? 1.0f / v[i].q : 1.0f;
                u[i] *= inverse;
                w[i] *= inverse;
            }
        }
    }

    template <uint32_t F>
    void drawTriangle(const State &s, const GSRasterVertex *v, int bandY0, int bandY1, uint8_t *vram)
    {
        const int x[3] = {v[0].x - s.ofx, v[1].x - s.ofx, v[2].x - s.ofx};
        const int y[3] = {v[0].y - s.ofy, v[1].y - s.ofy, v[2].y - s.ofy};
        int top = 0, mid = 1, bottom = 2;
        if (y[mid] < y[top])
            std::swap(top, mid);
        if (y[bottom] < y[top])
            std::swap(top, bottom);
        if (y[bottom] < y[mid])
            std::swap(mid, bottom);
        const int first = std::max({ceil16(y[top]), bandY0, s.y0});
        const int last = std::min({ceil16(y[bottom]), bandY1, s.y1});
        if (first >= last)
            return;
        const int64_t dx1 = x[1] - x[0], dy1 = y[1] - y[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0];
        const int64_t cross = dx1 * dy2 - dx2 * dy1;
        if (cross == 0)
            return;

        Planes g;
        g.x0 = static_cast<float>(x[0]) / 16.0f;
        g.y0 = static_cast<float>(y[0]) / 16.0f;
        const double inverse = 16.0 / static_cast<double>(cross);
        const float ax = static_cast<float>(static_cast<double>(dy2) * inverse), bx = static_cast<float>(static_cast<double>(-dy1) * inverse);
        const float ay = static_cast<float>(static_cast<double>(-dx2) * inverse), by = static_cast<float>(static_cast<double>(dx1) * inverse);
        const auto plane = [&](Plane &p, float a0, float a1, float a2)
        {
            const float d1 = a1 - a0, d2 = a2 - a0;
            p.set(a0, d1 * ax + d2 * bx, d1 * ay + d2 * by);
        };
        setConstants(s, v[2], g);
        if constexpr (F & kShaded)
        {
            const auto channel = [&](Plane &p, int shift) { plane(p, static_cast<float>((v[0].rgba >> shift) & 255u), static_cast<float>((v[1].rgba >> shift) & 255u), static_cast<float>((v[2].rgba >> shift) & 255u)); };
            channel(g.r, 0);
            channel(g.g, 8);
            channel(g.b, 16);
            channel(g.a, 24);
        }
        if constexpr (F & kFogged)
            plane(g.f, static_cast<float>(v[0].fog), static_cast<float>(v[1].fog), static_cast<float>(v[2].fog));
        if constexpr (F & kTextured)
        {
            float u[3], w[3], q[3];
            textureCoordinates(s, v, 3, g, u, w, q);
            plane(g.s, u[0], u[1], u[2]);
            plane(g.t, w[0], w[1], w[2]);
            plane(g.q, q[0], q[1], q[2]);
        }
        const double dz1 = static_cast<double>(v[1].z) - v[0].z, dz2 = static_cast<double>(v[2].z) - v[0].z;
        g.z = v[0].z;
        g.zdx = (dz1 * static_cast<double>(dy2) - dz2 * static_cast<double>(dy1)) * inverse;
        g.zdy = (dz2 * static_cast<double>(dx1) - dz1 * static_cast<double>(dx2)) * inverse;
        g.zmin = std::min({v[0].z, v[1].z, v[2].z});
        g.zmax = std::max({v[0].z, v[1].z, v[2].z});
        clampDepth(s, g);

        // The long edge runs from top to bottom; the middle vertex is left or right of it.
        const int64_t side = static_cast<int64_t>(x[mid] - x[top]) * (y[bottom] - y[top]) - static_cast<int64_t>(x[bottom] - x[top]) * (y[mid] - y[top]);
        Edge longEdge, shortEdge;
        longEdge.start(x[top], y[top], x[bottom], y[bottom], first);
        const int split = std::clamp(ceil16(y[mid]), first, last);
        int row = first;
        for (int half = 0; half < 2; ++half)
        {
            const int stop = half ? last : split;
            if (row >= stop)
                continue;
            if (half)
                shortEdge.start(x[mid], y[mid], x[bottom], y[bottom], row);
            else
                shortEdge.start(x[top], y[top], x[mid], y[mid], row);
            for (; row < stop; ++row, longEdge.next(), shortEdge.next())
            {
                const int64_t left = side < 0 ? shortEdge.q : longEdge.q, right = side < 0 ? longEdge.q : shortEdge.q;
                const int xl = static_cast<int>(std::max<int64_t>(left, s.x0)), xr = static_cast<int>(std::min<int64_t>(right, s.x1));
                if (xl < xr)
                    drawRow<F>(s, g, row, xl, xr, vram);
            }
        }
    }

    template <uint32_t F>
    void drawSprite(const State &s, const GSRasterVertex *v, int bandY0, int bandY1, uint8_t *vram)
    {
        const int x[2] = {v[0].x - s.ofx, v[1].x - s.ofx}, y[2] = {v[0].y - s.ofy, v[1].y - s.ofy};
        const int xl = std::max(ceil16(std::min(x[0], x[1])), s.x0), xr = std::min(ceil16(std::max(x[0], x[1])), s.x1);
        const int first = std::max({ceil16(std::min(y[0], y[1])), bandY0, s.y0}), last = std::min({ceil16(std::max(y[0], y[1])), bandY1, s.y1});
        if (xl >= xr || first >= last)
            return;
        Planes g;
        g.x0 = static_cast<float>(x[0]) / 16.0f;
        g.y0 = static_cast<float>(y[0]) / 16.0f;
        setConstants(s, v[1], g);
        if constexpr (F & kFogged)
            g.f.set(static_cast<float>(v[1].fog), 0.0f, 0.0f);
        if constexpr (F & kTextured)
        {
            float u[2], w[2], q[2];
            textureCoordinates(s, v, 2, g, u, w, q);
            if (g.perspective) // each corner divides by its own q
            {
                for (int i = 0; i < 2; ++i)
                {
                    u[i] /= q[i] != 0.0f ? q[i] : 1.0f;
                    w[i] /= q[i] != 0.0f ? q[i] : 1.0f;
                }
                g.perspective = false;
            }
            g.s.set(u[0], (u[1] - u[0]) * 16.0f / static_cast<float>(x[1] - x[0]), 0.0f);
            g.t.set(w[0], 0.0f, (w[1] - w[0]) * 16.0f / static_cast<float>(y[1] - y[0]));
            g.q.set(1.0f, 0.0f, 0.0f);
        }
        g.z = g.zmin = g.zmax = v[1].z;
        g.zdx = g.zdy = 0.0;
        clampDepth(s, g);
        for (int row = first; row < last; ++row)
            drawRow<F>(s, g, row, xl, xr, vram);
    }

    // Lines and points, a pixel at a time.
    template <uint32_t F>
    void drawLine(const State &s, const GSRasterVertex *v, int bandY0, int bandY1, uint8_t *vram)
    {
        const bool point = s.type == GS_PRIM_POINT;
        const GSRasterVertex &e = v[point ? 0 : 1];
        const int x[2] = {v[0].x - s.ofx, e.x - s.ofx}, y[2] = {v[0].y - s.ofy, e.y - s.ofy};
        const int dx = x[1] - x[0], dy = y[1] - y[0];
        const bool steep = std::abs(dy) > std::abs(dx);
        const float length = static_cast<float>(steep ? dy : dx) / 16.0f;
        Planes g;
        g.x0 = static_cast<float>(x[0]) / 16.0f;
        g.y0 = static_cast<float>(y[0]) / 16.0f;
        setConstants(s, e, g);
        const auto along = [&](Plane &p, float a, float b)
        {
            const float d = length != 0.0f ? (b - a) / length : 0.0f;
            p.set(a, steep ? 0.0f : d, steep ? d : 0.0f);
        };
        if constexpr (F & kShaded)
        {
            const auto channel = [&](Plane &p, int shift) { along(p, static_cast<float>((v[0].rgba >> shift) & 255u), static_cast<float>((e.rgba >> shift) & 255u)); };
            channel(g.r, 0);
            channel(g.g, 8);
            channel(g.b, 16);
            channel(g.a, 24);
        }
        if constexpr (F & kFogged)
            along(g.f, static_cast<float>(v[0].fog), static_cast<float>(e.fog));
        if constexpr (F & kTextured)
        {
            const GSRasterVertex ends[2] = {v[0], e};
            float u[2], w[2], q[2];
            textureCoordinates(s, ends, 2, g, u, w, q);
            along(g.s, u[0], u[1]);
            along(g.t, w[0], w[1]);
            along(g.q, q[0], q[1]);
        }
        const double dz = length != 0.0f ? (static_cast<double>(e.z) - v[0].z) / length : 0.0;
        g.z = v[0].z;
        g.zdx = steep ? 0.0 : dz;
        g.zdy = steep ? dz : 0.0;
        g.zmin = std::min(v[0].z, e.z);
        g.zmax = std::max(v[0].z, e.z);
        clampDepth(s, g);
        const auto plot = [&](int px, int py)
        {
            if (py >= std::max(bandY0, s.y0) && py < std::min(bandY1, s.y1) && px >= s.x0 && px < s.x1)
                drawRow<F>(s, g, py, px, px + 1, vram);
        };
        if (point || (dx == 0 && dy == 0))
        {
            if (point)
                plot((x[0] + 8) >> 4, (y[0] + 8) >> 4);
            return;
        }
        const int from = ((steep ? y[0] : x[0]) + 8) >> 4, to = ((steep ? y[1] : x[1]) + 8) >> 4, step = to >= from ? 1 : -1;
        const float slope = steep ? static_cast<float>(dx) / static_cast<float>(dy) : static_cast<float>(dy) / static_cast<float>(dx);
        for (int i = from; i != to; i += step)
        {
            const float other = (steep ? g.x0 : g.y0) + (static_cast<float>(i) - (steep ? g.y0 : g.x0)) * slope;
            const int o = static_cast<int>(std::floor(other + 0.5f));
            steep ? plot(o, i) : plot(i, o);
        }
    }

    using DrawFn = void (*)(const State &, const GSRasterVertex *, int, int, uint8_t *);
    struct DrawTable
    {
        DrawFn triangle[kVariants], sprite[kVariants], line[kVariants];
        template <uint32_t F>
        void fill()
        {
            triangle[F] = drawTriangle<F>;
            sprite[F] = drawSprite<F & ~static_cast<uint32_t>(kShaded)>;
            line[F] = drawLine<F>;
            if constexpr (F + 1u < kVariants)
                fill<F + 1u>();
        }
        DrawTable() { fill<0>(); }
    };
    const DrawTable kDraw;
}

// ---- batches and workers ---------------------------------------------------------------------------------

GSRaster::GSRaster(uint8_t *vram, unsigned threads)
    : m_vram(vram), m_ring(std::make_unique<Batch[]>(kRing))
{
    (void)permutations();
    for (unsigned i = 1; i < threads; ++i)
        m_threads.emplace_back([this]() { workerLoop(); });
}

GSRaster::~GSRaster()
{
    finish();
    m_stop.store(true);
    m_published.fetch_add(1); // only to wake them; m_stop is checked first
    m_published.notify_all();
    for (std::thread &t : m_threads)
        t.join();
}

bool GSRaster::claim(Batch *&batch, uint32_t &group, uint64_t &seq)
{
    uint64_t c = m_cursor.load(std::memory_order_relaxed);
    for (;;)
    {
        seq = c >> 8u;
        group = static_cast<uint32_t>(c & 0xFFu);
        if (seq >= m_published.load(std::memory_order_acquire) || m_stop.load(std::memory_order_relaxed))
            return false;
        const uint64_t next = group + 1u < kGroups ? c + 1u : (seq + 1u) << 8u;
        if (m_cursor.compare_exchange_weak(c, next, std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            batch = &m_ring[seq % kRing];
            return true;
        }
    }
}

void GSRaster::drawGroup(Batch &batch, uint32_t group, uint64_t seq)
{
    const std::vector<uint32_t> &bin = batch.bins[group];
    uint32_t spins = 0;
    while (m_groupDone[group].load(std::memory_order_acquire) != seq)
        pause(spins);
    if (!bin.empty())
    {
        while (m_completed.load(std::memory_order_acquire) < batch.after)
            pause(spins);
        for (uint32_t index : bin)
        {
            const Prim &prim = batch.prims[index];
            const State &s = batch.states[prim.state];
            uint32_t variant = s.variant;
            if (s.iip && (prim.v[0].rgba != prim.v[1].rgba || (s.type != GS_PRIM_LINE && s.type != GS_PRIM_LINESTRIP && prim.v[0].rgba != prim.v[2].rgba)))
                variant |= kShaded;
            const DrawFn fn = s.type == GS_PRIM_SPRITE ? kDraw.sprite[variant] : s.type >= GS_PRIM_TRIANGLE ? kDraw.triangle[variant]
                                                                                                          : kDraw.line[variant];
            for (int y = static_cast<int>(group * 16u); y < s.y1; y += static_cast<int>(kGroups * 16u))
                fn(s, prim.v, y, y + 16, m_vram);
        }
    }
    // The next batch's group starts once groupDone says so, which comes last: batches therefore complete in
    // order, and a completed batch is never touched again and can be reused.
    if (batch.left.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
        m_completed.store(seq + 1u, std::memory_order_release);
    m_groupDone[group].store(seq + 1u, std::memory_order_release);
}

void GSRaster::workerLoop()
{
    ThreadNaming::SetCurrentThreadName("GSRaster");
    while (!m_stop.load(std::memory_order_acquire))
    {
        Batch *batch;
        uint32_t group;
        uint64_t seq;
        if (claim(batch, group, seq))
        {
            drawGroup(*batch, group, seq);
            continue;
        }
        const uint64_t seen = m_published.load(std::memory_order_acquire);
        if ((m_cursor.load(std::memory_order_acquire) >> 8u) < seen)
            continue;
        bool more = false;
        for (int i = 0; i < 1500 && !more; ++i)
        {
            _mm_pause();
            more = m_published.load(std::memory_order_acquire) != seen;
        }
        if (more)
            continue;
        m_sleeping.fetch_add(1u);
        m_published.wait(seen);
        m_sleeping.fetch_sub(1u);
    }
}

void GSRaster::openBatch()
{
    const uint64_t seq = m_published.load(std::memory_order_relaxed);
    if (seq >= kRing)
        waitFor(seq - kRing + 1u);
    Batch &b = m_ring[seq % kRing];
    b.states.clear();
    b.prims.clear();
    for (auto &bin : b.bins)
        bin.clear();
    b.textures.clear();
    b.hiresStates.clear();
    b.hiresTextures.clear();
    b.bounds[0] = b.bounds[1] = INT_MAX;
    b.bounds[2] = b.bounds[3] = -1;
    m_hiresOn = m_hires && m_hires->begin();
    b.written = {};
    b.touched = {};
    b.pixels = 0;
    b.after = seq;
    m_batch = &b;
    m_stateDirty = true;
}

void GSRaster::submit()
{
    if (!m_batch || m_batch->prims.empty())
        return;
    ++stats.batches;
    Batch &b = *m_batch;
    b.left.store(kGroups, std::memory_order_relaxed);
    m_batch = nullptr;
    m_state = nullptr;
    m_texture.reset();
    m_stateDirty = true;
    if (!b.hiresStates.empty())
        handOver(b);
    m_published.fetch_add(1u);
    if (m_sleeping.load() != 0u)
        m_published.notify_all();
}

void GSRaster::waitFor(uint64_t count)
{
    if (m_completed.load(std::memory_order_acquire) >= count)
        return;
    const auto start = std::chrono::steady_clock::now();
    ++stats.waits;
    uint32_t spins = 0;
    while (m_completed.load(std::memory_order_acquire) < count)
    {
        Batch *batch;
        uint32_t group;
        uint64_t seq;
        if (claim(batch, group, seq))
            drawGroup(*batch, group, seq);
        else
            pause(spins);
    }
    stats.waitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

void GSRaster::finish()
{
    submit();
    waitFor(m_published.load(std::memory_order_relaxed));
}

// How many batches have to complete before these pages are free of drawing.
uint64_t GSRaster::conflictingBatch(const GSPageSet &pages, bool writing)
{
    if (m_batch && !m_batch->prims.empty() && pages.meets(writing ? m_batch->touched : m_batch->written))
    {
        submit();
        return m_published.load(std::memory_order_relaxed);
    }
    const uint64_t completed = m_completed.load(std::memory_order_acquire);
    for (uint64_t seq = m_published.load(std::memory_order_relaxed); seq > completed; --seq)
    {
        const Batch &b = m_ring[(seq - 1u) % kRing];
        if (pages.meets(writing ? b.touched : b.written))
            return seq;
    }
    return 0u;
}

void GSRaster::beginRead(const GSPageSet &pages)
{
    waitFor(conflictingBatch(pages, false));
}

void GSRaster::beginWrite(const GSPageSet &pages, uint32_t psm)
{
    waitFor(conflictingBatch(pages, true));
    if (m_hires)
        m_hires->nativeWrite(pages, psm);
    ++m_writeSerial;
    for (uint32_t i = 0; i < 8u; ++i)
    {
        m_drawnPages.w[i] &= ~pages.w[i];
        unsigned long bit;
        for (uint64_t rest = pages.w[i]; _BitScanForward64(&bit, rest); rest &= rest - 1u)
            m_pageSerial[i * 64u + bit] = m_writeSerial;
    }
    m_stateDirty = true;
}

// ---- textures --------------------------------------------------------------------------------------------

void GSRaster::resetClut()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    ++m_clutSerial;
    m_stateDirty = true;
}

void GSRaster::loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!isIndexed(tex0.psm))
        return;
    switch (tex0.cld)
    {
    case 1u:
        break;
    case 2u:
    case 3u:
        m_clutCbp[tex0.cld - 2u] = tex0.cbp;
        break;
    case 4u:
    case 5u:
        if (m_clutCbp[tex0.cld - 4u] == tex0.cbp)
            return;
        m_clutCbp[tex0.cld - 4u] = tex0.cbp;
        break;
    default:
        return;
    }
    const bool fourBit = isFourBit(tex0.psm), sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwo = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteen && !thirtyTwo)
        return;
    const uint32_t entries = fourBit ? 16u : 256u;
    const uint32_t base = (static_cast<uint32_t>(tex0.csa) & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
    const bool suffix = tex0.csm == 0u && thirtyTwo && !fourBit;
    const uint32_t width = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
    GSPageSet pages;
    if (tex0.csm == 0u)
        pages.addRect(tex0.cpsm, tex0.cbp, 1u, 0, 0, 15, 15);
    else
        pages.addRect(tex0.cpsm, tex0.cbp, width, texclut.cou * 16, texclut.cov, texclut.cou * 16 + static_cast<int>(entries) - 1, texclut.cov);
    beginRead(pages);
    ++m_clutSerial;
    m_stateDirty = true;
    const auto offset = GSMem::TargetPixelOffset(tex0.cpsm);
    for (uint32_t entry = suffix ? base : 0u; entry < entries; ++entry)
    {
        uint32_t x, y;
        if (tex0.csm == 0u)
        {
            const uint32_t i = (entry & ~0x18u) | ((entry & 0x08u) << 1u) | ((entry & 0x10u) >> 1u);
            x = i & 15u;
            y = i >> 4u;
        }
        else
        {
            x = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            y = texclut.cov;
        }
        const uint32_t at = offset(tex0.cbp, width, x, y) & kVramMask;
        const uint32_t destination = (suffix ? entry : base + entry) & (sixteen ? 0x1FFu : 0xFFu);
        if (sixteen)
            std::memcpy(&m_clut[destination], m_vram + at, 2u);
        else
        {
            uint32_t raw;
            std::memcpy(&raw, m_vram + at, 4u);
            m_clut[destination] = static_cast<uint16_t>(raw);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

// The palette the current texture sees, as RGBA.
void GSRaster::expandPalette()
{
    const GSTex0Reg &tex = m_draw.context.tex0;
    const GSTexaReg &texa = m_draw.texa;
    const bool sixteen = tex.cpsm == GS_PSM_CT16 || tex.cpsm == GS_PSM_CT16S, fourBit = isFourBit(tex.psm);
    const uint64_t shape = tex.cpsm | (static_cast<uint64_t>(tex.csa) << 8u) | (static_cast<uint64_t>(tex.csm) << 16u) | (static_cast<uint64_t>(fourBit) << 17u) |
                           (static_cast<uint64_t>(texa.ta0) << 24u) | (static_cast<uint64_t>(texa.ta1) << 32u) | (static_cast<uint64_t>(texa.aem) << 40u);
    if (m_paletteFor[0] == m_clutSerial && m_paletteFor[1] == shape)
        return;
    m_paletteFor[0] = m_clutSerial;
    m_paletteFor[1] = shape;
    const uint32_t base = (static_cast<uint32_t>(tex.csa) & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
    alignas(32) uint32_t raw[256];
    for (uint32_t i = 0; i < 256u; ++i)
    {
        const uint32_t source = fourBit ? i & 15u : i;
        uint32_t index = (base + source) & (sixteen ? 0x1FFu : 0xFFu);
        if (!sixteen && tex.csm == 0u && !fourBit)
            index = std::min((source & 0xF0u) + base, 240u) + (source & 15u);
        raw[i] = sixteen ? m_clut[index] : m_clut[index] | (static_cast<uint32_t>(m_clut[index + 256u]) << 16u);
    }
    for (uint32_t i = 0; i < 256u; i += 8u)
    {
        __m256i c = _mm256_load_si256(reinterpret_cast<const __m256i *>(raw + i));
        if (sixteen)
            c = applyTexa(expand16(c), texa, true);
        else if (tex.cpsm == GS_PSM_CT24)
            c = applyTexa(c, texa, false);
        _mm256_store_si256(reinterpret_cast<__m256i *>(m_palette + i), c);
    }
    Hasher h;
    for (uint32_t i = 0; i < 1024u; i += 256u)
        h.block(reinterpret_cast<const uint8_t *>(m_palette) + i);
    m_paletteHash = h.finish();
}

void GSRaster::decode(Texture &t, uint32_t bx0, uint32_t by0, uint32_t bx1, uint32_t by1)
{
    const Layout l = layoutOf(t.psm);
    const Permutations &perm = permutations();
    const uint32_t bw = 1u << l.blockW, bh = 1u << l.blockH;
    for (uint32_t by = by0; by < by1; ++by)
        for (uint32_t bx = bx0; bx < bx1; ++bx)
        {
            const uint8_t *src = m_vram + blockAddress(l, t.tbp, t.tbw, bx, by);
            uint32_t *out = t.texels + (static_cast<size_t>(by) << l.blockH) * t.w + (static_cast<size_t>(bx) << l.blockW);
            // Textures narrower than a block are decoded through a full block.
            uint32_t whole[512];
            const bool partial = ((bx + 1u) << l.blockW) > t.w || ((by + 1u) << l.blockH) > t.h;
            uint32_t *dst = partial ? whole : out;
            const size_t stride = partial ? bw : t.w;
            switch (t.psm)
            {
            case GS_PSM_CT32:
            case GS_PSM_Z32:
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                for (uint32_t y = 0; y < 8u; ++y)
                {
                    const __m256i *column = reinterpret_cast<const __m256i *>(src + (y >> 1u) * 64u);
                    __m256i c = rowOf(_mm256_load_si256(column), _mm256_load_si256(column + 1), y & 1u);
                    if (is24(t.psm))
                        c = applyTexa(c, t.texa, false);
                    _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + y * stride), c);
                }
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                for (uint32_t y = 0; y < 8u; ++y)
                    for (uint32_t half = 0; half < 2u; ++half)
                    {
                        const __m256i *column = reinterpret_cast<const __m256i *>(src + (y >> 1u) * 64u);
                        __m256i c = rowOf(_mm256_load_si256(column), _mm256_load_si256(column + 1), y & 1u);
                        c = half ? _mm256_srli_epi32(c, 16) : _mm256_and_si256(c, _mm256_set1_epi32(0xFFFF));
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + y * stride + half * 8u), applyTexa(expand16(c), t.texa, true));
                    }
                break;
            case GS_PSM_T8:
                for (uint32_t y = 0, i = 0; y < 16u; ++y)
                    for (uint32_t x = 0; x < 16u; ++x, ++i)
                        dst[y * stride + x] = t.palette[src[perm.p8[i]]];
                break;
            case GS_PSM_T4:
                for (uint32_t y = 0, i = 0; y < 16u; ++y)
                    for (uint32_t x = 0; x < 32u; ++x, ++i)
                    {
                        const uint32_t n = perm.p4[i];
                        dst[y * stride + x] = t.palette[(src[n >> 1u] >> ((n & 1u) * 4u)) & 15u];
                    }
                break;
            case GS_PSM_T8H:
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
                for (uint32_t y = 0, i = 0; y < 8u; ++y)
                    for (uint32_t x = 0; x < 8u; ++x, ++i)
                    {
                        const uint8_t top = src[perm.p32[i] * 4u + 3u];
                        dst[y * stride + x] = t.palette[t.psm == GS_PSM_T8H ? top : t.psm == GS_PSM_T4HL ? top & 15u : top >> 4u];
                    }
                break;
            default:
                for (uint32_t y = 0; y < bh; ++y)
                    std::fill_n(dst + y * stride, bw, 0xFFFF00FFu);
                break;
            }
            if (partial)
                for (uint32_t y = 0; y < bh && (by << l.blockH) + y < t.h; ++y)
                    std::memcpy(out + static_cast<size_t>(y) * t.w, whole + static_cast<size_t>(y) * bw, std::min(bw, t.w - (bx << l.blockW)) * 4u);
        }
    ++stats.decoded;
}

void GSRaster::evictTextures()
{
    if (m_byAddress.size() > 8192u)
        m_byAddress.clear();
    if (m_textureBytes < (384u << 20))
        return;
    m_byAddress.clear();
    std::vector<uint64_t> uses;
    for (const auto &[key, texture] : m_byContent)
        uses.push_back(texture->lastUse);
    std::nth_element(uses.begin(), uses.begin() + static_cast<ptrdiff_t>(uses.size() / 2u), uses.end());
    const uint64_t cut = uses[uses.size() / 2u];
    for (auto it = m_byContent.begin(); it != m_byContent.end();)
        if (it->second->lastUse <= cut && it->second.use_count() == 1)
        {
            m_textureBytes -= it->second->capacity * 4u;
            it = m_byContent.erase(it);
        }
        else
            ++it;
}

std::shared_ptr<GSRaster::Texture> GSRaster::lookup(const GSTex0Reg &tex, uint32_t w, uint32_t h, const uint32_t *palette, uint64_t paletteKey)
{
    GSPageSet pages;
    pages.addRect(tex.psm, tex.tbp0, tex.tbw, 0, 0, static_cast<int>(w) - 1, static_cast<int>(h) - 1);
    const uint64_t shape = (static_cast<uint64_t>(tex.psm) << 20u) | (static_cast<uint64_t>(w) << 26u) | (static_cast<uint64_t>(h) << 38u);
    const TextureKey key{tex.tbp0 | (static_cast<uint64_t>(tex.tbw) << 14u) | shape, paletteKey};
    TextureEntry &entry = m_byAddress[key];
    if (entry.texture)
    {
        bool current = true;
        for (uint32_t i = 0; i < 8u && current; ++i)
        {
            unsigned long bit;
            for (uint64_t rest = pages.w[i]; _BitScanForward64(&bit, rest); rest &= rest - 1u)
                current &= m_pageSerial[i * 64u + bit] <= entry.stamp;
        }
        if (current)
        {
            entry.texture->lastUse = ++m_textureClock;
            return entry.texture;
        }
    }
    entry.stamp = m_writeSerial;
    ++stats.textures;
    const auto fill = [&](Texture &t)
    {
        t.reserve(static_cast<size_t>(w) * h);
        t.w = w;
        t.h = h;
        t.psm = tex.psm;
        t.tbp = tex.tbp0;
        t.tbw = tex.tbw;
        t.texa = m_draw.texa;
        if (palette)
            std::memcpy(t.palette, palette, sizeof(t.palette));
        t.lastUse = ++m_textureClock;
    };
    if (pages.meets(m_drawnPages))
    {
        entry.texture.reset();
        std::shared_ptr<Texture> free;
        for (auto &candidate : m_transient)
            if (candidate.use_count() == 1 && candidate->capacity >= static_cast<size_t>(w) * h)
            {
                free = candidate;
                break;
            }
        if (!free)
        {
            free = std::make_shared<Texture>();
            m_transient.push_back(free);
            // Entries of render targets that changed since only keep their buffers from being reused.
            if (m_transient.size() > 24u)
            {
                m_byAddress.clear();
                std::erase_if(m_transient, [](const auto &t) { return t.use_count() == 1; });
                fill(*free);
                free->lazy = true;
                std::fill(std::begin(free->tiles), std::end(free->tiles), 0u);
                m_byAddress[key] = {free, m_writeSerial};
                return free;
            }
        }
        fill(*free);
        free->lazy = true;
        std::fill(std::begin(free->tiles), std::end(free->tiles), 0u);
        entry.texture = free;
        return free;
    }

    const Layout l = layoutOf(tex.psm);
    const uint32_t across = (w + (1u << l.blockW) - 1u) >> l.blockW, down = (h + (1u << l.blockH) - 1u) >> l.blockH;
    Hasher hasher;
    for (uint32_t by = 0; by < down; ++by)
        for (uint32_t bx = 0; bx < across; ++bx)
            hasher.block(m_vram + blockAddress(l, tex.tbp0, tex.tbw, bx, by));
    ++stats.hashed;
    std::shared_ptr<Texture> &cached = m_byContent[TextureKey{hasher.finish(), mix(shape + 1u, paletteKey)}];
    if (!cached)
    {
        cached = std::make_shared<Texture>();
        fill(*cached);
        m_textureBytes += cached->capacity * 4u;
        decode(*cached, 0, 0, across, down);
    }
    cached->lastUse = ++m_textureClock;
    entry.texture = cached;
    const std::shared_ptr<Texture> result = cached;
    evictTextures();
    return result;
}

void GSRaster::resolveTexture(State &state)
{
    const GSTex0Reg &tex = m_draw.context.tex0;
    const uint64_t clamp = m_draw.context.clamp;
    const uint32_t size[2] = {m_draw.textureWidth, m_draw.textureHeight};
    uint32_t extent[2];
    for (int axis = 0; axis < 2; ++axis)
    {
        const uint32_t mode = static_cast<uint32_t>(clamp >> (axis * 2)) & 3u;
        const int lo = static_cast<int>((clamp >> (axis ? 24 : 4)) & 0x3FFu), hi = static_cast<int>((clamp >> (axis ? 34 : 14)) & 0x3FFu);
        int from = INT32_MIN, to = INT32_MAX, keep = -1, set = 0;
        extent[axis] = size[axis];
        switch (mode)
        {
        case 0: keep = static_cast<int>(size[axis]) - 1; break;
        case 1: from = 0, to = static_cast<int>(size[axis]) - 1; break;
        case 2: from = lo, to = std::max(lo, hi), extent[axis] = static_cast<uint32_t>(to) + 1u; break;
        default: keep = lo, set = hi, extent[axis] = static_cast<uint32_t>(lo | hi) + 1u; break;
        }
        state.texLo[axis] = _mm256_set1_epi32(from);
        state.texHi[axis] = _mm256_set1_epi32(to);
        state.texAnd[axis] = _mm256_set1_epi32(keep);
        state.texOr[axis] = _mm256_set1_epi32(set);
    }
    uint64_t paletteKey = 0;
    if (isIndexed(tex.psm))
    {
        expandPalette();
        paletteKey = m_paletteHash;
    }
    else if (tex.psm != GS_PSM_CT32 && tex.psm != GS_PSM_Z32)
        paletteKey = 1u | (static_cast<uint64_t>(m_draw.texa.ta0) << 8u) | (static_cast<uint64_t>(m_draw.texa.ta1) << 16u) | (static_cast<uint64_t>(m_draw.texa.aem) << 24u);
    m_texture = lookup(tex, extent[0], extent[1], isIndexed(tex.psm) ? m_palette : nullptr, paletteKey);
    m_batch->textures.push_back(m_texture);
    state.texels = m_texture->texels;
    state.texStride = m_texture->w;
}

// Decodes what a primitive can sample of a render target.
void GSRaster::ensureTiles(Texture &t, const GSRasterVertex *v, unsigned count, int (&sampled)[4])
{
    const GSDrawState &d = m_draw;
    float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
    bool all = false;
    for (unsigned i = 0; i < count; ++i)
    {
        float c[2];
        if (d.prim.fst)
        {
            c[0] = v[i].u / 16.0f;
            c[1] = v[i].v / 16.0f;
        }
        else
        {
            all |= !(v[i].q > 0.0f);
            c[0] = v[i].s / v[i].q * d.textureWidth;
            c[1] = v[i].t / v[i].q * d.textureHeight;
        }
        for (int axis = 0; axis < 2; ++axis)
        {
            lo[axis] = std::min(lo[axis], c[axis]);
            hi[axis] = std::max(hi[axis], c[axis]);
        }
    }
    const int limit[2] = {static_cast<int>(t.w) - 1, static_cast<int>(t.h) - 1};
    int from[2], to[2];
    for (int axis = 0; axis < 2; ++axis)
    {
        const uint32_t mode = static_cast<uint32_t>(d.context.clamp >> (axis * 2)) & 3u;
        const bool outside = all || !(lo[axis] >= -1e6f && hi[axis] <= 1e6f);
        const auto range = [&](int first, int last, int &a, int &b)
        {
            a = outside ? 0 : first;
            b = outside ? limit[axis] : last;
            if ((mode == 0u && (a < 0 || b > limit[axis])) || mode == 3u)
                a = 0, b = limit[axis];
            if (mode == 2u) // coordinates outside the region read its edge
            {
                const int edge = static_cast<int>((d.context.clamp >> (axis ? 24 : 4)) & 0x3FFu);
                a = std::max(a, edge);
                b = std::max(b, edge);
            }
            a = std::clamp(a, 0, limit[axis]);
            b = std::clamp(b, a, limit[axis]);
        };
        range(static_cast<int>(std::floor(lo[axis])) - 1, static_cast<int>(std::ceil(hi[axis])) + 1, from[axis], to[axis]);
        // Without the margin: what the pixels really read. A sprite's last pixel lies before its corner.
        float first = lo[axis], last = hi[axis] - 1.0f / 1024.0f;
        if (d.prim.type == GS_PRIM_SPRITE && !outside)
        {
            const int offset = axis ? d.context.xyoffset.ofy : d.context.xyoffset.ofx;
            const int p0 = (axis ? v[0].y : v[0].x) - offset, p1 = (axis ? v[1].y : v[1].x) - offset;
            const float a = d.prim.fst ? (axis ? v[0].v : v[0].u) / 16.0f : (axis ? v[0].t * d.textureHeight : v[0].s * d.textureWidth) / v[0].q;
            const float b = d.prim.fst ? (axis ? v[1].v : v[1].u) / 16.0f : (axis ? v[1].t * d.textureHeight : v[1].s * d.textureWidth) / v[1].q;
            if (p0 != p1)
            {
                const float slope = (b - a) * 16.0f / static_cast<float>(p1 - p0), start = a - static_cast<float>(p0) / 16.0f * slope;
                const float u0 = start + static_cast<float>(ceil16(std::min(p0, p1))) * slope, u1 = start + static_cast<float>(ceil16(std::max(p0, p1)) - 1) * slope;
                first = std::min(u0, u1);
                last = std::max(u0, u1);
            }
        }
        const float reach = d.linearFilter ? 0.5f : 0.0f;
        range(outside ? 0 : static_cast<int>(std::floor(first - reach)), outside ? 0 : static_cast<int>(std::floor(last + reach)), sampled[axis], sampled[axis + 2]);
    }
    const Layout l = layoutOf(t.psm);
    for (int ty = from[1] >> 6; ty <= to[1] >> 6; ++ty)
        for (int tx = from[0] >> 6; tx <= to[0] >> 6; ++tx)
        {
            const uint32_t tile = static_cast<uint32_t>(ty) * 16u + static_cast<uint32_t>(tx);
            if ((t.tiles[tile >> 6u] >> (tile & 63u)) & 1u)
                continue;
            const int x1 = std::min(tx * 64 + 64, static_cast<int>(t.w)), y1 = std::min(ty * 64 + 64, static_cast<int>(t.h));
            GSPageSet pages;
            pages.addRect(t.psm, t.tbp, t.tbw, tx * 64, ty * 64, x1 - 1, y1 - 1);
            beginRead(pages);
            decode(t, static_cast<uint32_t>(tx * 64) >> l.blockW, static_cast<uint32_t>(ty * 64) >> l.blockH,
                   (static_cast<uint32_t>(x1) + (1u << l.blockW) - 1u) >> l.blockW, (static_cast<uint32_t>(y1) + (1u << l.blockH) - 1u) >> l.blockH);
            t.tiles[tile >> 6u] |= 1ull << (tile & 63u);
        }
}

// ---- recording -------------------------------------------------------------------------------------------

void GSRaster::setState(const GSDrawState &state)
{
    m_draw = state;
    m_stateDirty = true;
}

void GSRaster::prepare()
{
    const GSContext &c = m_draw.context;
    const uint32_t ztst = ((c.test >> 16u) & 1u) != 0u ? static_cast<uint32_t>((c.test >> 17u) & 3u) : 1u;
    const bool depthRead = ztst >= 2u, depthWrite = !c.zbuf.zmask && ztst != 0u;
    const uint32_t width = std::max<uint32_t>(c.frame.fbw, 1u);
    const uint64_t frameKey = c.frame.fbp | (static_cast<uint64_t>(width) << 16u) | (static_cast<uint64_t>(c.frame.psm) << 32u);
    const uint64_t depthKey = depthRead || depthWrite ? c.zbuf.zbp | (static_cast<uint64_t>(c.zbuf.psm) << 32u) | (1ull << 63u) : 0u;
    const bool sameTarget = frameKey == m_batchKey[0] && (depthKey == 0u || m_batchKey[1] == 0u || depthKey == m_batchKey[1]);
    if (m_batch && !m_batch->prims.empty() && (!sameTarget || m_batch->states.size() >= 1024u))
        submit();
    if (!m_batch)
        openBatch();
    if (!sameTarget)
        m_targetSince = m_published.load(std::memory_order_relaxed);
    m_batch->after = m_targetSince;
    if (!sameTarget)
        m_batchKey[1] = 0u;
    m_batchKey[0] = frameKey;
    if (depthKey)
        m_batchKey[1] = depthKey;

    m_batch->states.emplace_back();
    State &s = m_batch->states.back();
    std::memset(&s, 0, sizeof(s));
    s.framePsm = c.frame.psm;
    s.frameBase = c.frame.fbp * 32u;
    s.frameWidth = width;
    s.frame16 = is16(c.frame.psm);
    s.frameBlocks = layoutOf(c.frame.psm).blocks;
    s.frameMask = ~c.frame.fbmsk;
    if (is24(c.frame.psm))
        s.frameMask &= 0xFFFFFFu;
    s.depthPsm = c.zbuf.psm;
    s.depthBase = c.zbuf.zbp * 32u;
    s.depth16 = is16(c.zbuf.psm);
    s.depthBlocks = layoutOf(c.zbuf.psm).blocks;
    s.depthMax = s.depth16 ? 0xFFFFu : is24(c.zbuf.psm) ? 0xFFFFFFu : 0xFFFFFFFFu;
    s.depthKeep = is24(c.zbuf.psm) ? 0xFF000000u : 0u;
    s.ztst = ztst;
    s.depthRead = depthRead;
    s.depthWrite = depthWrite;
    s.atst = static_cast<uint8_t>((c.test >> 1u) & 7u);
    s.alphaTest = (c.test & 1u) != 0u && s.atst != 1u;
    s.aref = static_cast<int>((c.test >> 4u) & 0xFFu);
    s.afail = static_cast<uint8_t>((c.test >> 12u) & 3u);
    s.rgbOnly = s.afail == 3u && c.frame.psm == GS_PSM_CT32;
    s.destTest = ((c.test >> 14u) & 1u) != 0u && c.frame.psm != GS_PSM_CT24;
    s.destBit = ((c.test >> 15u) & 1u) != 0u;
    s.fba = (c.fba & 1u) != 0u;
    s.pabe = m_draw.pabe;
    s.colclamp = (m_draw.colclamp & 1u) != 0u;
    s.blendA = static_cast<uint8_t>(c.alpha & 3u);
    s.blendB = static_cast<uint8_t>((c.alpha >> 2u) & 3u);
    s.blendC = static_cast<uint8_t>((c.alpha >> 4u) & 3u);
    s.blendD = static_cast<uint8_t>((c.alpha >> 6u) & 3u);
    s.fix = static_cast<int>((c.alpha >> 32u) & 0xFFu);
    s.fogColor = m_draw.fogR | (static_cast<uint32_t>(m_draw.fogG) << 8u) | (static_cast<uint32_t>(m_draw.fogB) << 16u);
    s.dithered = (m_draw.dthe & 1u) != 0u && s.frame16;
    if (s.dithered)
        for (int y = 0; y < 4; ++y)
        {
            alignas(32) int row[8];
            for (int x = 0; x < 8; ++x)
            {
                const int raw = static_cast<int>((m_draw.dimx >> ((y * 4 + (x & 3)) * 4)) & 7u);
                const int d = raw >= 4 ? raw - 8 : raw;
                row[x] = static_cast<int>((static_cast<uint32_t>(d) & 0xFFFFu) | (static_cast<uint32_t>(d) << 16u));
            }
            s.dither[y] = _mm256_load_si256(reinterpret_cast<const __m256i *>(row));
        }
    s.x0 = c.scissor.x0;
    s.y0 = c.scissor.y0;
    s.x1 = c.scissor.x1 + 1;
    s.y1 = c.scissor.y1 + 1;
    s.ofx = c.xyoffset.ofx;
    s.ofy = c.xyoffset.ofy;
    s.type = m_draw.prim.type;
    s.iip = m_draw.prim.iip;
    s.fst = m_draw.prim.fst;
    s.tfx = c.tex0.tfx;
    s.tcc = c.tex0.tcc != 0u;
    s.texW = m_draw.textureWidth;
    s.texH = m_draw.textureHeight;
    m_texture.reset();
    if (m_draw.prim.tme)
        resolveTexture(s);
    s.variant = (m_draw.prim.tme ? kTextured : 0u) | (m_draw.prim.tme && m_draw.linearFilter ? kLinear : 0u) | (m_draw.prim.abe ? kBlended : 0u) | (m_draw.prim.fge ? kFogged : 0u);
    if (m_hiresOn)
        describe(s);
    m_state = &s;
    m_stateDirty = false;
}

// The same state for drawing in high resolution.
void GSRaster::describe(const State &s)
{
    using M = GSHiResState;
    const GSContext &c = m_draw.context;
    m_batch->hiresStates.emplace_back();
    m_batch->hiresTextures.emplace_back();
    GSHiResState &h = m_batch->hiresStates.back();
    std::memset(&h, 0, sizeof(h));
    const auto flag = [&](bool on, uint32_t bit) { h.mode |= on ? bit : 0u; };
    flag((s.variant & kLinear) != 0u, M::kLinear);
    flag((s.variant & kBlended) != 0u, M::kBlended);
    flag((s.variant & kFogged) != 0u, M::kFogged);
    flag(s.iip && s.type != GS_PRIM_SPRITE && s.type != GS_PRIM_POINT, M::kSmooth);
    flag(s.fst, M::kTexelCoordinates);
    flag(s.tcc, M::kTextureAlpha);
    flag(s.alphaTest, M::kAlphaTest);
    flag(s.rgbOnly, M::kRgbOnly);
    flag(s.destTest, M::kDestTest);
    flag(s.destBit, M::kDestBit);
    flag(s.fba, M::kForceAlpha);
    flag(s.pabe, M::kPabe);
    flag(s.colclamp, M::kColourClamp);
    flag(s.depthRead, M::kDepthRead);
    flag(s.depthWrite, M::kDepthWrite);
    flag(s.ztst == 3u, M::kDepthGreater);
    flag(is24(s.framePsm), M::kFrame24);
    flag(s.frame16 != 0u, M::kFrame16 | M::kTruncate);
    flag(s.dithered, M::kDithered);
    h.mode |= static_cast<uint32_t>(s.tfx & 3u) << M::kTfxShift | static_cast<uint32_t>(s.atst) << M::kAtstShift | static_cast<uint32_t>(s.afail) << M::kAfailShift;
    h.mask = s.frameMask;
    h.blend = s.blendA | (s.blendB << 2u) | (s.blendC << 4u) | (s.blendD << 6u) | (static_cast<uint32_t>(s.fix) << 8u) | (static_cast<uint32_t>(s.aref) << 16u);
    h.fog = s.fogColor;
    h.scissor[0] = s.x0;
    h.scissor[1] = s.y0;
    h.scissor[2] = s.x1;
    h.scissor[3] = s.y1;
    h.offset[0] = s.ofx;
    h.offset[1] = s.ofy;
    h.depthMax = s.depthMax;
    h.depthKeep = s.depthKeep;
    h.primitive = s.type;
    if (s.dithered)
    {
        h.dither[0] = static_cast<uint32_t>(m_draw.dimx);
        h.dither[1] = static_cast<uint32_t>(m_draw.dimx >> 32u);
    }
    if (!m_texture)
        return;
    h.mode |= M::kTextured;
    h.texelScale[0] = s.texW;
    h.texelScale[1] = s.texH;
    h.texa = m_draw.texa.ta0 | (static_cast<uint32_t>(m_draw.texa.ta1) << 8u) | (m_draw.texa.aem ? 1u << 16u : 0u);
    GSHiResTexture &t = m_batch->hiresTextures.back();
    for (int axis = 0; axis < 2; ++axis)
    {
        const auto one = [](__m256i v) { return _mm_cvtsi128_si32(_mm256_castsi256_si128(v)); };
        h.texLo[axis] = one(s.texLo[axis]);
        h.texHi[axis] = one(s.texHi[axis]);
        h.texAnd[axis] = one(s.texAnd[axis]);
        h.texOr[axis] = one(s.texOr[axis]);
        t.wrap[axis] = static_cast<uint8_t>((c.clamp >> (axis * 2)) & 3u);
    }
    t.texels = m_texture->texels;
    t.w = m_texture->w;
    t.h = m_texture->h;
    t.owner = m_texture;
    t.drawn = m_texture->lazy;
    t.base = c.tex0.tbp0;
    t.width = c.tex0.tbw;
    t.psm = c.tex0.psm;
    if (!t.drawn)
    {
        if (!m_texture->image)
            m_texture->image = m_hires->newImage();
        t.image = m_texture->image;
    }
}

void GSRaster::setHiRes(GSHiRes *hires)
{
    submit();
    m_hires = hires;
    if (!hires)
        m_hiresOn = false;
}

void GSRaster::handOver(Batch &b)
{
    GSHiResBatch h;
    const State &s = b.states.front();
    h.frameBase = s.frameBase / 32u;
    h.frameWidth = s.frameWidth;
    h.framePsm = s.framePsm;
    for (const State &state : b.states)
    {
        if (!state.depthRead && !state.depthWrite)
            continue;
        h.depthUsed = true;
        h.depthWritten |= state.depthWrite;
        h.depthBase = state.depthBase / 32u;
        h.depthPsm = state.depthPsm;
    }
    h.primitives = b.prims.data();
    h.primitiveCount = static_cast<uint32_t>(b.prims.size());
    h.states = b.hiresStates.data();
    h.textures = b.hiresTextures.data();
    h.stateCount = static_cast<uint32_t>(b.hiresStates.size());
    h.x0 = b.bounds[0];
    h.y0 = b.bounds[1];
    h.x1 = b.bounds[2];
    h.y1 = b.bounds[3];
    m_hires->draw(h, *this, m_vram);
    b.hiresTextures.clear(); // they hold on to their textures
}

void GSRaster::touchPages(const State &s, int x0, int y0, int x1, int y1)
{
    GSPageSet frame;
    frame.addRect(s.framePsm, s.frameBase, s.frameWidth, x0, y0, x1, y1);
    GSPageSet depth;
    if (s.depthRead || s.depthWrite)
        depth.addRect(s.depthPsm, s.depthBase, s.frameWidth, x0, y0, x1, y1);
    Batch &b = *m_batch;
    b.touched.add(frame);
    b.touched.add(depth);
    if (s.depthWrite)
        frame.add(depth);
    bool fresh = false;
    for (uint32_t i = 0; i < 8u; ++i)
    {
        const uint64_t added = frame.w[i] & ~b.written.w[i];
        if (!added)
            continue;
        if (!fresh)
            ++m_writeSerial;
        fresh = true;
        b.written.w[i] |= added;
        m_drawnPages.w[i] |= added;
        unsigned long bit;
        for (uint64_t rest = added; _BitScanForward64(&bit, rest); rest &= rest - 1u)
            m_pageSerial[i * 64u + bit] = m_writeSerial;
    }
}

void GSRaster::draw(const GSRasterVertex *v)
{
    const GSContext &c = m_draw.context;
    const GSPrimType type = m_draw.prim.type;
    const unsigned count = type == GS_PRIM_POINT ? 1u : type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP || type == GS_PRIM_SPRITE ? 2u
                                                                                                                                    : 3u;
    int minX = v[0].x, maxX = v[0].x, minY = v[0].y, maxY = v[0].y;
    for (unsigned i = 1; i < count; ++i)
    {
        minX = std::min<int>(minX, v[i].x);
        maxX = std::max<int>(maxX, v[i].x);
        minY = std::min<int>(minY, v[i].y);
        maxY = std::max<int>(maxY, v[i].y);
    }
    int x0 = ceil16(minX - c.xyoffset.ofx), x1 = ceil16(maxX - c.xyoffset.ofx) - 1;
    int y0 = ceil16(minY - c.xyoffset.ofy), y1 = ceil16(maxY - c.xyoffset.ofy) - 1;
    if (type <= GS_PRIM_LINESTRIP) // rounded to the nearest pixel, ends included
    {
        --x0, ++x1;
        --y0, ++y1;
    }
    x0 = std::max<int>(x0, c.scissor.x0);
    x1 = std::min<int>(x1, c.scissor.x1);
    y0 = std::max<int>(y0, c.scissor.y0);
    y1 = std::min<int>(y1, c.scissor.y1);
    const bool reaches = x0 <= x1 && y0 <= y1;
    // What falls between the console's pixels still shows in high resolution.
    int bounds[4] = {x0, y0, x1, y1};
    if (m_hires && type >= GS_PRIM_TRIANGLE && type != GS_PRIM_SPRITE)
    {
        bounds[0] = std::max<int>((minX - c.xyoffset.ofx) >> 4, c.scissor.x0);
        bounds[1] = std::max<int>((minY - c.xyoffset.ofy) >> 4, c.scissor.y0);
        bounds[2] = std::min<int>((maxX - c.xyoffset.ofx - 1) >> 4, c.scissor.x1);
        bounds[3] = std::min<int>((maxY - c.xyoffset.ofy - 1) >> 4, c.scissor.y1);
    }
    if (!reaches && (!m_hires || bounds[0] > bounds[2] || bounds[1] > bounds[3]))
    {
        ++stats.culled;
        return;
    }

    if (m_stateDirty || !m_batch)
        prepare();
    if (!reaches && !m_hiresOn)
    {
        ++stats.culled;
        return;
    }
    if (m_texture && m_texture->lazy)
    {
        // Reading back what was just drawn may close the batch; the texture itself stays the same.
        int sampled[4];
        ensureTiles(*m_texture, v, count, sampled);
        if (m_stateDirty || !m_batch)
            prepare();
        if (m_hiresOn)
        {
            GSHiResTexture &t = m_batch->hiresTextures.back();
            t.x0 = std::min(t.x0, sampled[0]);
            t.y0 = std::min(t.y0, sampled[1]);
            t.x1 = std::max(t.x1, sampled[2]);
            t.y1 = std::max(t.y1, sampled[3]);
        }
    }
    Batch &b = *m_batch;
    if (m_hiresOn)
    {
        touchPages(*m_state, bounds[0], bounds[1], bounds[2], bounds[3]);
        b.bounds[0] = std::min(b.bounds[0], bounds[0]);
        b.bounds[1] = std::min(b.bounds[1], bounds[1]);
        b.bounds[2] = std::max(b.bounds[2], bounds[2]);
        b.bounds[3] = std::max(b.bounds[3], bounds[3]);
    }
    else
        touchPages(*m_state, x0, y0, x1, y1);
    const uint32_t index = static_cast<uint32_t>(b.prims.size());
    b.prims.emplace_back();
    Prim &p = b.prims.back();
    p.state = static_cast<uint32_t>(b.states.size() - 1u);
    std::memcpy(p.v, v, sizeof(GSRasterVertex) * count);
    if (reaches)
    {
        const int first = y0 >> 4, last = std::min(y1 >> 4, first + static_cast<int>(kGroups) - 1);
        for (int group = first; group <= last; ++group)
            b.bins[static_cast<uint32_t>(group) % kGroups].push_back(index);
        b.pixels += static_cast<uint64_t>(x1 - x0 + 1) * static_cast<uint64_t>(y1 - y0 + 1);
    }
    ++stats.prims;
    if (b.prims.size() >= 4096u || b.pixels >= (3u << 20))
        submit();
}

bool GSRaster::selfTest()
{
    (void)permutations(); // also fills the reference tables
    std::vector<uint8_t> raw(4u * 1024u * 1024u + 64u);
    uint8_t *vram = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(raw.data()) + 63u) & ~uintptr_t{63});
    uint64_t seed = 88172645463325252ull;
    const auto random = [&]()
    {
        seed ^= seed << 13u;
        seed ^= seed >> 7u;
        seed ^= seed << 17u;
        return static_cast<uint32_t>(seed >> 16u);
    };
    for (size_t i = 0; i < 4u * 1024u * 1024u; i += 4u)
    {
        const uint32_t v = random();
        std::memcpy(vram + i, &v, 4u);
    }
    bool ok = true;
    const auto check = [&](bool good, const char *what, uint32_t psm)
    {
        if (!good && ok)
            std::fprintf(stderr, "[gs] layout self test failed: %s psm %02x\n", what, psm);
        ok &= good;
    };
    for (uint32_t psm : {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_Z32, GS_PSM_Z24, GS_PSM_Z16, GS_PSM_Z16S})
        for (int i = 0; i < 4000; ++i)
        {
            const uint32_t base = random() % 16384u, bw = 1u + random() % 16u, x = (random() % 1024u) & ~7u, y = random() % 1024u;
            uint32_t row[8];
            loadRow8(vram, psm, base, bw, x, y, row);
            for (uint32_t j = 0; j < 8u; ++j)
            {
                uint32_t want = 0;
                std::memcpy(&want, vram + (GSMem::TargetPixelOffset(psm)(base, bw, x + j, y) & kVramMask), is16(psm) ? 2u : 4u);
                check(want == row[j], "row", psm);
            }
        }
    GSRaster raster(vram, 1);
    for (uint32_t psm : {GS_PSM_CT32, GS_PSM_Z32, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_T8, GS_PSM_T4, GS_PSM_T8H, GS_PSM_T4HL, GS_PSM_T4HH})
        for (int i = 0; i < 20; ++i)
        {
            Texture t;
            t.w = 256u;
            t.h = 256u;
            t.psm = psm;
            t.tbp = random() % 16384u;
            t.tbw = 2u + random() % 4u * 2u;
            t.texa.ta0 = 0;
            t.texa.ta1 = 0x80;
            for (uint32_t j = 0; j < 256u; ++j)
                t.palette[j] = j;
            t.reserve(256u * 256u);
            const Layout l = layoutOf(psm);
            raster.decode(t, 0, 0, 256u >> l.blockW, 256u >> l.blockH);
            GSMem::TexturePageCache cache;
            for (uint32_t y = 0; y < 256u; ++y)
                for (uint32_t x = 0; x < 256u; ++x)
                {
                    uint32_t want = GSMem::ReadTexture(cache, vram, psm, t.tbp, t.tbw, x, y);
                    if (is16(psm))
                        want = ((want & 0x1Fu) << 3u) | ((want & 0x3E0u) << 6u) | ((want & 0x7C00u) << 9u) | ((want & 0x8000u) << 16u);
                    check(want == t.texels[y * 256u + x], "texture", psm);
                }
        }
    alignas(32) uint32_t block[64], back[8];
    for (int i = 0; i < 64; ++i)
        block[i] = random();
    for (uint32_t psm : {GS_PSM_CT32, GS_PSM_Z32})
    {
        storeBlock32(vram, psm, 77u, 10u, 128u, 40u, reinterpret_cast<const uint8_t *>(block), 32u);
        for (uint32_t y = 0; y < 8u; ++y)
        {
            loadRow8(vram, psm, 77u, 10u, 128u, 40u + y, back);
            check(std::memcmp(back, block + y * 8u, 32u) == 0, "block store", psm);
        }
    }
    return ok;
}
