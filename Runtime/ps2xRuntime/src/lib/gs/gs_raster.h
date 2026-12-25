#pragma once

// Software rasterizer for the GS: exact hardware fill rules, eight pixels at a time (AVX2), rows shared
// between worker threads. One thread (the GS thread) calls into it; drawing runs behind that thread, and
// anything that touches local memory first says so through beginRead/beginWrite.
#include "runtime/gs/gs_types.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

class GSHiRes;

struct GSRasterVertex
{
    uint16_t x, y; // 12.4, before XYOFFSET
    uint32_t z;
    uint32_t rgba;
    float s, t, q;
    uint16_t u, v; // 10.4
    uint32_t fog;
};
static_assert(sizeof(GSRasterVertex) == 32u);

// A set of the 512 pages of local memory.
struct GSPageSet
{
    uint64_t w[8]{};
    void add(uint32_t page) { w[(page >> 6u) & 7u] |= 1ull << (page & 63u); }
    bool test(uint32_t page) const { return (w[(page >> 6u) & 7u] >> (page & 63u)) & 1u; }
    void add(const GSPageSet &o)
    {
        for (int i = 0; i < 8; ++i)
            w[i] |= o.w[i];
    }
    bool meets(const GSPageSet &o) const
    {
        uint64_t any = 0;
        for (int i = 0; i < 8; ++i)
            any |= w[i] & o.w[i];
        return any != 0;
    }
    // Pages holding pixels [x0, x1] x [y0, y1] of a buffer.
    void addRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, int x0, int y0, int x1, int y1);
};

class GSRaster
{
public:
    GSRaster(uint8_t *vram, unsigned threads);
    ~GSRaster();
    GSRaster(const GSRaster &) = delete;
    GSRaster &operator=(const GSRaster &) = delete;

    void setState(const GSDrawState &state);
    // One primitive of the state's type: 1, 2 or 3 vertices.
    void draw(const GSRasterVertex *vertices);
    void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    void resetClut();
    // Textures may have changed: look them up again before the next primitive.
    void textureFlush() { m_stateDirty = true; }

    // Local memory is about to be read or written outside the rasterizer.
    void beginRead(const GSPageSet &pages);
    void beginWrite(const GSPageSet &pages, uint32_t psm = ~0u); // psm: how the pixels are stored, if that is known
    void submit(); // start drawing what is batched
    // Where primitives go as well, to be drawn in high resolution; null for nowhere. Between batches only.
    void setHiRes(GSHiRes *hires);
    bool hiResOn() const { return m_hiresOn; }
    void finish(); // and wait for it

    // Rows of eight aligned pixels in a render target's layout; used by transfers and presentation.
    static void loadRow8(const uint8_t *vram, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t *out);
    // An 8x8 block of 32-bit pixels whose rows are `stride` bytes apart.
    static void storeBlock32(uint8_t *vram, uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, const uint8_t *src, size_t stride);
    static bool selfTest(); // memory layouts against the reference accessors

    struct Stats
    {
        uint64_t batches = 0, prims = 0, culled = 0, textures = 0, hashed = 0, decoded = 0, waits = 0;
        uint64_t waitNs = 0;
    };
    Stats stats;

    struct State;
    struct Texture;

private:
    struct Batch;
    struct TextureEntry
    {
        std::shared_ptr<Texture> texture;
        uint64_t stamp = 0;
    };
    struct TextureKey
    {
        uint64_t a = 0, b = 0;
        bool operator==(const TextureKey &) const = default;
    };
    struct TextureKeyHash
    {
        size_t operator()(const TextureKey &k) const { return static_cast<size_t>((k.a * 0x9E3779B97F4A7C15ull) ^ (k.b * 0xC2B2AE3D27D4EB4Full) ^ (k.b >> 29)); }
    };

    static constexpr uint64_t kRing = 16u;
    static constexpr uint32_t kGroups = 32u; // 16-row groups, repeating every 512 rows

    void prepare();
    void resolveTexture(State &state);
    std::shared_ptr<Texture> lookup(const GSTex0Reg &tex, uint32_t w, uint32_t h, const uint32_t *palette, uint64_t paletteKey);
    void ensureTiles(Texture &texture, const GSRasterVertex *v, unsigned count, int (&sampled)[4]);
    void describe(const State &state);
    void handOver(Batch &batch);
    void decode(Texture &texture, uint32_t bx0, uint32_t by0, uint32_t bx1, uint32_t by1);
    void expandPalette();
    void evictTextures();
    void openBatch();
    void waitFor(uint64_t count);
    uint64_t conflictingBatch(const GSPageSet &pages, bool writing);
    void touchPages(const State &state, int x0, int y0, int x1, int y1);

    bool claim(Batch *&batch, uint32_t &group, uint64_t &seq);
    void drawGroup(Batch &batch, uint32_t group, uint64_t seq);
    void workerLoop();

    uint8_t *m_vram;
    GSHiRes *m_hires = nullptr;
    bool m_hiresOn = false; // for the open batch
    GSDrawState m_draw{};
    bool m_stateDirty = true;
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    uint64_t m_clutSerial = 1;
    alignas(32) uint32_t m_palette[256]{};
    uint64_t m_paletteHash = 0;
    uint64_t m_paletteFor[2]{};

    uint64_t m_writeSerial = 1;
    std::array<uint64_t, 512> m_pageSerial{};
    GSPageSet m_drawnPages; // last written by drawing rather than by a transfer
    std::unordered_map<TextureKey, TextureEntry, TextureKeyHash> m_byAddress;
    std::unordered_map<TextureKey, std::shared_ptr<Texture>, TextureKeyHash> m_byContent;
    std::vector<std::shared_ptr<Texture>> m_transient;
    size_t m_textureBytes = 0;
    uint64_t m_textureClock = 0;

    std::unique_ptr<Batch[]> m_ring;
    Batch *m_batch = nullptr;
    uint64_t m_batchKey[2]{};
    uint64_t m_targetSince = 0; // the batch that last changed the target
    std::shared_ptr<Texture> m_texture;
    const State *m_state = nullptr;

    alignas(64) std::atomic<uint64_t> m_published{0};
    alignas(64) std::atomic<uint64_t> m_cursor{0};
    alignas(64) std::atomic<uint64_t> m_completed{0};
    alignas(64) std::array<std::atomic<uint64_t>, kGroups> m_groupDone{};
    std::atomic<uint32_t> m_sleeping{0};
    std::atomic<bool> m_stop{false};
    std::vector<std::thread> m_threads;
};
