#pragma once

// Draws the game's picture a second time, on the graphics card and with several pixels in each direction
// for every one of the console's.
//
// The software rasterizer keeps drawing everything at the console's resolution. Local memory therefore
// stays exact, and uploads, read backs and effects that reinterpret memory work as before. The same
// primitives come here, where the large buffers (picture, depth, shadow counts) exist once more in high
// resolution. For each page of local memory this side remembers whether its own copy is current; what is
// not gets copied over from local memory, so anything unforeseen costs sharpness and not correctness.
//
// Three threads take part: the GS thread hands over batches, a thread of this class talks to OpenGL, and
// the window's thread shows the finished pictures.
#include "gs_raster.h"
#include "runtime/gs/gs_backend.h"

#include <chrono>
#include <climits>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct GSHiResImage; // a texture on the graphics card

// A drawing state as the shader reads it.
struct GSHiResState
{
    enum Mode : uint32_t
    {
        kTextured = 1u << 0,
        kLinear = 1u << 1,
        kBlended = 1u << 2,
        kFogged = 1u << 3,
        kSmooth = 1u << 4, // a colour per vertex
        kTexelCoordinates = 1u << 5,
        kTfxShift = 6, // two bits
        kTextureAlpha = 1u << 8,
        kAlphaTest = 1u << 9,
        kAtstShift = 10,  // three bits
        kAfailShift = 13, // two bits
        kRgbOnly = 1u << 15,
        kDestTest = 1u << 16,
        kDestBit = 1u << 17,
        kForceAlpha = 1u << 18,
        kPabe = 1u << 19,
        kColourClamp = 1u << 20,
        kDepthRead = 1u << 21,
        kDepthWrite = 1u << 22,
        kDepthGreater = 1u << 23,
        kFrame24 = 1u << 24,
        kFrame16 = 1u << 25,
        kTruncate = 1u << 26, // keep only the bits a 16-bit pixel has
        kDithered = 1u << 27,
        kPicture = 1u << 28,    // the texture is one of the high-resolution buffers
        kByHand = 1u << 29,     // fetch and filter texels one by one, exactly as the console does
        kEarlyDepth = 1u << 30, // depth only grows since the last barrier: hidden pixels can be dropped early
        kShadow = 1u << 31,     // copies where shadows are into the picture's alpha
    };
    uint32_t mode;
    uint32_t mask;      // bits of the picture that drawing may change
    uint32_t blend;     // A, B, C, D in two bits each, FIX << 8, AREF << 16
    uint32_t fog;
    int32_t scissor[4]; // pixels, end exclusive
    int32_t offset[2];  // sixteenths
    uint32_t depthMax, depthKeep;
    float texelScale[2]; // texels per unit of S and T
    uint32_t texa;       // TA0, TA1 << 8, AEM << 16, format << 24 (1: 24 bits, 2: 16 bits)
    uint32_t primitive;  // GS type
    int32_t texLo[2], texHi[2], texAnd[2], texOr[2];
    uint32_t dither[2];
    int32_t texOrigin[2]; // the texel at the image's corner
    float texInverse[2];  // one over the image's size in texels
    uint32_t pad[2];
};
static_assert(sizeof(GSHiResState) == 128u);

// What a state samples.
struct GSHiResTexture
{
    const uint32_t *texels = nullptr; // RGBA, decoded by the rasterizer
    uint32_t w = 0, h = 0;
    std::shared_ptr<const void> owner;   // keeps the texels
    std::shared_ptr<GSHiResImage> image; // for textures that never change
    uint8_t wrap[2]{};                   // CLAMP modes
    // A picture the game drew. Its texels are only decoded in [x0, x1] x [y0, y1], what this batch samples.
    bool drawn = false;
    uint32_t base = 0, width = 0, psm = 0; // TBP0, TBW
    int x0 = INT_MAX, y0 = INT_MAX, x1 = -1, y1 = -1;
};

struct GSHiResBatch
{
    uint32_t frameBase = 0, frameWidth = 0, framePsm = 0; // base in pages, width / 64
    uint32_t depthBase = 0, depthPsm = 0;
    bool depthUsed = false, depthWritten = false;
    const void *primitives = nullptr; // 128 bytes each: state, 28 bytes unused, three vertices
    uint32_t primitiveCount = 0;
    GSHiResState *states = nullptr;
    GSHiResTexture *textures = nullptr; // one per state
    uint32_t stateCount = 0;
    int x0 = INT_MAX, y0 = INT_MAX, x1 = -1, y1 = -1; // console pixels it can touch
};

class GSHiRes
{
public:
    struct Picture
    {
        uint32_t texture = 0; // in the context create() was called with; row 0 is the top
        int width = 0, height = 0;
        uint64_t number = 0;
    };

    // To be called on the window's thread with its OpenGL context current, as must be the destructor. Null
    // if the driver cannot do it. Starting up goes on in the background.
    static std::unique_ptr<GSHiRes> create(int scale);
    ~GSHiRes();
    GSHiRes(const GSHiRes &) = delete;
    GSHiRes &operator=(const GSHiRes &) = delete;

    // ---- GS thread ----
    // To be called between batches: whether drawing should come here from now on, and at which scale.
    bool begin();
    int scale() const;
    std::shared_ptr<GSHiResImage> newImage() const;
    void draw(GSHiResBatch &batch, GSRaster &raster, const uint8_t *vram);
    // Local memory is written by something else than drawing.
    void nativeWrite(const GSPageSet &pages, uint32_t psm);
    // Takes what the display shows as picture `number`. False if that is not in high resolution.
    bool capture(const GSPresentationRequest &display, uint64_t number);

    // ---- any thread ----
    void setScale(int scale);
    int wantedScale() const;
    bool ready() const;
    bool failed() const;
    // Milliseconds the graphics card spent on drawing per vertical blank, lately.
    double gpuMilliseconds() const;
    // Whether the graphics card has been too slow for the present scale for a while.
    bool strained() const;
    std::string report();

    // ---- window's thread ----
    // Waits for picture `number`. If that takes too long, the newest one after `after` will do. It stays valid
    // until the next call.
    bool acquire(uint64_t number, uint64_t after, std::chrono::milliseconds timeout, Picture &out);

    // ---- tests ----
    bool readBack(uint64_t number, std::vector<uint32_t> &rgba, int &width, int &height);
    // Compares the high-resolution buffers with local memory, at the console's sampling points. GS thread.
    std::string compare(GSRaster &raster, const uint8_t *vram, int tolerance, const char *dump);

private:
    struct Impl;
    explicit GSHiRes(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m;
};
