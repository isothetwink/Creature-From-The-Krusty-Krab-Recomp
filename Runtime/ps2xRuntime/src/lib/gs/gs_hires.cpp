// The game's picture in high resolution. See gs_hires.h.
#include "gs_hires.h"
#include "ThreadNaming.h"
#include "gs_hires_shaders.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#define GLFW_INCLUDE_NONE
#include "external/glad.h"
#include "external/glfw/include/GLFW/glfw3.h"

#ifdef _WIN32
// Notebooks with two graphics chips: use the fast one.
extern "C"
{
    __declspec(dllexport) unsigned long NvOptimusEnablement = 1;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#ifndef GL_TEXTURE_MAX_ANISOTROPY
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#endif

namespace
{
#define GS_HIRES_GL(X)                                                      \
    X(PFNGLGETINTEGERVPROC, GetIntegerv)                                    \
    X(PFNGLGETSTRINGIPROC, GetStringi)                                      \
    X(PFNGLGETERRORPROC, GetError)                                          \
    X(PFNGLENABLEPROC, Enable)                                              \
    X(PFNGLDISABLEPROC, Disable)                                            \
    X(PFNGLVIEWPORTPROC, Viewport)                                          \
    X(PFNGLSCISSORPROC, Scissor)                                            \
    X(PFNGLPIXELSTOREIPROC, PixelStorei)                                    \
    X(PFNGLDRAWARRAYSPROC, DrawArrays)                                      \
    X(PFNGLCREATEVERTEXARRAYSPROC, CreateVertexArrays)                      \
    X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray)                            \
    X(PFNGLCREATESHADERPROC, CreateShader)                                  \
    X(PFNGLSHADERSOURCEPROC, ShaderSource)                                  \
    X(PFNGLCOMPILESHADERPROC, CompileShader)                                \
    X(PFNGLGETSHADERIVPROC, GetShaderiv)                                    \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog)                          \
    X(PFNGLDELETESHADERPROC, DeleteShader)                                  \
    X(PFNGLCREATEPROGRAMPROC, CreateProgram)                                \
    X(PFNGLATTACHSHADERPROC, AttachShader)                                  \
    X(PFNGLLINKPROGRAMPROC, LinkProgram)                                    \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv)                                  \
    X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog)                        \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram)                                \
    X(PFNGLUSEPROGRAMPROC, UseProgram)                                      \
    X(PFNGLUNIFORM1UIPROC, Uniform1ui)                                      \
    X(PFNGLUNIFORM2FPROC, Uniform2f)                                        \
    X(PFNGLCREATEBUFFERSPROC, CreateBuffers)                                \
    X(PFNGLNAMEDBUFFERSTORAGEPROC, NamedBufferStorage)                      \
    X(PFNGLMAPNAMEDBUFFERRANGEPROC, MapNamedBufferRange)                    \
    X(PFNGLBINDBUFFERPROC, BindBuffer)                                      \
    X(PFNGLBINDBUFFERBASEPROC, BindBufferBase)                              \
    X(PFNGLCOPYNAMEDBUFFERSUBDATAPROC, CopyNamedBufferSubData)              \
    X(PFNGLCREATETEXTURESPROC, CreateTextures)                              \
    X(PFNGLTEXTURESTORAGE2DPROC, TextureStorage2D)                          \
    X(PFNGLTEXTURESUBIMAGE2DPROC, TextureSubImage2D)                        \
    X(PFNGLTEXTUREPARAMETERIPROC, TextureParameteri)                        \
    X(PFNGLGENERATETEXTUREMIPMAPPROC, GenerateTextureMipmap)                \
    X(PFNGLGETTEXTUREIMAGEPROC, GetTextureImage)                            \
    X(PFNGLCLEARTEXIMAGEPROC, ClearTexImage)                                \
    X(PFNGLDELETETEXTURESPROC, DeleteTextures)                              \
    X(PFNGLBINDTEXTUREUNITPROC, BindTextureUnit)                            \
    X(PFNGLCREATESAMPLERSPROC, CreateSamplers)                              \
    X(PFNGLSAMPLERPARAMETERIPROC, SamplerParameteri)                        \
    X(PFNGLSAMPLERPARAMETERFPROC, SamplerParameterf)                        \
    X(PFNGLBINDSAMPLERPROC, BindSampler)                                    \
    X(PFNGLBINDIMAGETEXTUREPROC, BindImageTexture)                          \
    X(PFNGLCOPYIMAGESUBDATAPROC, CopyImageSubData)                          \
    X(PFNGLCREATEFRAMEBUFFERSPROC, CreateFramebuffers)                      \
    X(PFNGLNAMEDFRAMEBUFFERTEXTUREPROC, NamedFramebufferTexture)            \
    X(PFNGLNAMEDFRAMEBUFFERPARAMETERIPROC, NamedFramebufferParameteri)      \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer)                            \
    X(PFNGLBLITNAMEDFRAMEBUFFERPROC, BlitNamedFramebuffer)                  \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers)                      \
    X(PFNGLMEMORYBARRIERPROC, Barrier)                                      \
    X(PFNGLFENCESYNCPROC, FenceSync)                                        \
    X(PFNGLCLIENTWAITSYNCPROC, ClientWaitSync)                              \
    X(PFNGLWAITSYNCPROC, WaitSync)                                          \
    X(PFNGLDELETESYNCPROC, DeleteSync)                                      \
    X(PFNGLCREATEQUERIESPROC, CreateQueries)                                \
    X(PFNGLBEGINQUERYPROC, BeginQuery)                                      \
    X(PFNGLENDQUERYPROC, EndQuery)                                          \
    X(PFNGLGETQUERYOBJECTUIVPROC, GetQueryObjectuiv)                        \
    X(PFNGLGETQUERYOBJECTUI64VPROC, GetQueryObjectui64v)                    \
    X(PFNGLDEBUGMESSAGECALLBACKPROC, DebugMessageCallback)                  \
    X(PFNGLFLUSHPROC, Flush)                                                \
    X(PFNGLFINISHPROC, Finish)

    struct Gl
    {
#define X(type, name) type name = nullptr;
        GS_HIRES_GL(X)
#undef X
        const char *load() // the name of a missing function, or null
        {
#define X(type, name)                                                                              \
    name = reinterpret_cast<type>(glfwGetProcAddress(std::strcmp(#name, "Barrier") ? "gl" #name : "glMemoryBarrier")); \
    if (!name)                                                                                     \
        return #name;
            GS_HIRES_GL(X)
#undef X
            return nullptr;
        }
    };

    // Names whose last user is gone; the OpenGL thread deletes them.
    struct Garbage
    {
        std::mutex mutex;
        std::vector<GLuint> textures, framebuffers;
        void texture(GLuint id)
        {
            if (!id)
                return;
            std::lock_guard lock(mutex);
            textures.push_back(id);
        }
        void framebuffer(GLuint id)
        {
            if (!id)
                return;
            std::lock_guard lock(mutex);
            framebuffers.push_back(id);
        }
    };

    enum class Format : uint8_t
    {
        None,
        Colour32,
        Colour16,
        Colour16S,
        Depth32,
        Depth16,
        Depth16S,
    };
    Format formatOf(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24: return Format::Colour32;
        case GS_PSM_CT16: return Format::Colour16;
        case GS_PSM_CT16S: return Format::Colour16S;
        case GS_PSM_Z32:
        case GS_PSM_Z24: return Format::Depth32;
        case GS_PSM_Z16: return Format::Depth16;
        case GS_PSM_Z16S: return Format::Depth16S;
        default: return Format::None;
        }
    }
    bool isDepth(Format f) { return f >= Format::Depth32; }
    bool isSixteen(Format f) { return f != Format::Colour32 && f != Format::Depth32; }
    Format depthTwin(Format f) { return f == Format::Colour32 ? Format::Depth32 : f == Format::Colour16 ? Format::Depth16 : Format::Depth16S; }
    uint32_t psmOf(Format f)
    {
        switch (f)
        {
        case Format::Colour16: return GS_PSM_CT16;
        case Format::Colour16S: return GS_PSM_CT16S;
        case Format::Depth32: return GS_PSM_Z32;
        case Format::Depth16: return GS_PSM_Z16;
        case Format::Depth16S: return GS_PSM_Z16S;
        default: return GS_PSM_CT32;
        }
    }

    constexpr uint32_t kSlotBytes = 128u; // a primitive or a state
    constexpr uint32_t kRingSlots = 1u << 19;
    constexpr int kRows = 512;            // of every buffer, in console pixels
    constexpr uint32_t kMinimumWidth = 8u; // narrower buffers hold blurred copies; sharp ones would change the effect
    constexpr size_t kTargets = 12u;

    struct Primitive
    {
        uint32_t state;
        uint32_t unused[7];
        GSRasterVertex v[3];
    };
    static_assert(sizeof(Primitive) == kSlotBytes);

    struct Rect
    {
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // end exclusive
        bool empty() const { return x0 >= x1 || y0 >= y1; }
        bool covers(const Rect &o) const { return !empty() && o.x0 >= x0 && o.x1 <= x1 && o.y0 >= y0 && o.y1 <= y1; }
        // Adds a rectangle if the sum is one again.
        void add(const Rect &o)
        {
            if (o.empty() || covers(o))
                return;
            if (empty() || o.covers(*this))
                *this = o;
            else if (o.y0 == y0 && o.y1 == y1 && o.x0 <= x1 && o.x1 >= x0)
                x0 = std::min(x0, o.x0), x1 = std::max(x1, o.x1);
            else if (o.x0 == x0 && o.x1 == x1 && o.y0 <= y1 && o.y1 >= y0)
                y0 = std::min(y0, o.y0), y1 = std::max(y1, o.y1);
        }
    };

    // One of the console's buffers in high resolution. Colours are stored as RGBA8 whatever the format, depth
    // as 32-bit integers.
    struct Target
    {
        std::shared_ptr<Garbage> garbage;
        uint32_t base = 0, width = 0; // pages, 64 pixels
        Format format = Format::None;
        uint64_t lastUse = 0;
        int pageRows() const { return isSixteen(format) ? 64 : 32; }
        Rect pageRect(uint32_t page) const
        {
            const uint32_t n = (page - base) & 511u;
            const int x = static_cast<int>(n % width) * 64, y = static_cast<int>(n / width) * pageRows();
            return {x, y, x + 64, y + pageRows()};
        }
        // OpenGL thread:
        GLuint texture = 0, framebuffer = 0;
        ~Target()
        {
            garbage->texture(texture);
            garbage->framebuffer(framebuffer);
        }
    };
}

struct GSHiResImage
{
    explicit GSHiResImage(std::shared_ptr<Garbage> g) : garbage(std::move(g)) {}
    ~GSHiResImage() { garbage->texture(texture); }
    GSHiResImage(const GSHiResImage &) = delete;
    GSHiResImage &operator=(const GSHiResImage &) = delete;
    std::shared_ptr<Garbage> garbage;
    GLuint texture = 0;               // OpenGL thread
    uint64_t packet = 0, source = 0;  // GS thread: its place in the packet being made
};

struct GSHiRes::Impl
{
    struct Refresh // console pixels to be copied into a buffer
    {
        std::shared_ptr<Target> target;
        Rect rect;
        uint64_t data; // slot of the ring, 32 bits per pixel
    };
    struct Source // what is sampled: one of the three
    {
        std::shared_ptr<GSHiResImage> image;
        const uint32_t *texels = nullptr;
        std::shared_ptr<const void> owner;
        std::shared_ptr<Target> picture;
        bool copy = false; // which is being drawn on
        uint64_t data = 0;
        int w = 0, h = 0;
    };
    struct Run // primitives with one state
    {
        uint32_t first, count;
        uint32_t state;
        int32_t source;
        uint32_t sampler;
        uint32_t corners;
        int32_t scissor[4];
        bool barrier;
    };
    struct Packet
    {
        enum Kind
        {
            Draw,
            Capture,
            Read
        } kind = Draw;
        int scale = 1;
        std::shared_ptr<Target> colour, depth;
        std::vector<Refresh> refreshes;
        std::vector<Source> sources;
        std::vector<Run> runs;
        uint64_t begin = 0, end = 0; // slots of the ring
        Rect rect;
        uint64_t number = 0;
        std::vector<uint32_t> *pixels = nullptr; // for Read
        std::atomic<bool> *done = nullptr;
    };
    struct Fence
    {
        GLsync sync;
        uint64_t end;
    };
    struct Slot // a finished picture
    {
        GLuint texture = 0;
        int width = 0, height = 0;
        uint64_t number = 0;
        GLsync ready = nullptr, released = nullptr;
        bool shown = false;
    };
    struct Upload
    {
        int w, h;
        GLuint texture;
        uint64_t use;
    };

    GLFWwindow *window = nullptr;
    Gl gl;
    std::shared_ptr<Garbage> garbage = std::make_shared<Garbage>();
    std::thread thread;
    std::atomic<bool> ready{false}, broken{false};
    std::atomic<int> wanted{4};
    std::atomic<double> gpuMs{0.0};

    // ---- GS thread ----
    int scale = 0;
    std::vector<std::shared_ptr<Target>> targets;
    std::array<Target *, 512> owner{};
    uint64_t clock = 0, packets = 0;
    uint64_t head = 0; // slots of the ring handed out so far
    uint8_t *ring = nullptr;
    std::atomic<uint64_t> tail{0}; // slots the graphics card is done with
    std::unique_ptr<Packet> packet;
    std::vector<GSHiResState> states;

    // ---- queue ----
    std::mutex queueMutex;
    std::condition_variable queueReady, queueProgress;
    std::deque<std::unique_ptr<Packet>> queue;
    std::vector<std::unique_ptr<Packet>> spare;
    bool stop = false, waiting = false;

    // ---- OpenGL thread ----
    GLuint ringBuffer = 0, localBuffer = 0, vertexArray = 0, drawFramebuffer = 0;
    GLuint samplers[4][4][3]{};
    GLuint staging[2]{}, stagingFramebuffer[2]{};
    std::unordered_map<int, GLuint> programs;
    std::deque<Fence> fences;
    uint64_t executed = 0, fenced = 0;
    std::vector<Upload> uploads;
    uint64_t uploadClock = 0;
    std::shared_ptr<Target> copies; // of a buffer that is read and drawn on at once
    uint64_t drawnVblank = 0;
    struct Timer
    {
        GLuint query;
        uint64_t vblank;
    };
    std::vector<GLuint> freeQueries;
    std::deque<Timer> timers;
    double vblankMs = 0.0;
    uint64_t timedVblank = 0;

    // ---- pictures ----
    std::mutex pictureMutex;
    std::condition_variable pictureReady;
    std::array<Slot, 4> slots;
    int shownSlot = -1;

    struct
    {
        std::atomic<uint64_t> batches{0}, runs{0}, primitives{0}, native{0}, refreshed{0}, uploads{0}, pictures{0}, missed{0}, copies{0}, ringWaits{0}, waits{0}, barriers{0};
    } stats;

    void fail(const char *why)
    {
        std::fprintf(stderr, "[hires] off: %s\n", why);
        broken.store(true, std::memory_order_release);
        ready.store(false, std::memory_order_release);
        {
            std::lock_guard lock(queueMutex);
            queueProgress.notify_all();
        }
        std::lock_guard lock(pictureMutex);
        pictureReady.notify_all();
    }

    // ================================================================ GS thread

    std::shared_ptr<Target> findTarget(uint32_t base, uint32_t width, Format format)
    {
        for (const auto &t : targets)
            if (t->base == base && t->width == width && t->format == format)
            {
                t->lastUse = ++clock;
                return t;
            }
        return nullptr;
    }
    std::shared_ptr<Target> target(uint32_t base, uint32_t width, Format format)
    {
        if (auto t = findTarget(base, width, format))
            return t;
        if (targets.size() >= kTargets)
        {
            const auto oldest = std::min_element(targets.begin(), targets.end(), [](const auto &a, const auto &b) { return a->lastUse < b->lastUse; });
            for (Target *&o : owner)
                if (o == oldest->get())
                    o = nullptr;
            targets.erase(oldest);
        }
        auto t = std::make_shared<Target>();
        t->garbage = garbage;
        t->base = base;
        t->width = width;
        t->format = format;
        t->lastUse = ++clock;
        targets.push_back(t);
        return t;
    }

    template <class F>
    static void eachPage(const GSPageSet &pages, F &&f)
    {
        for (uint32_t i = 0; i < 512u; ++i)
            if ((i & 63u) == 0u && pages.w[i >> 6u] == 0u)
                i += 63u;
            else if (pages.test(i))
                f(i);
    }
    bool ownsAll(const GSPageSet &pages, const Target *t) const
    {
        bool all = true;
        eachPage(pages, [&](uint32_t page) { all &= owner[page] == t; });
        return all;
    }
    bool ownsSome(const GSPageSet &pages, const Target *t) const
    {
        bool some = false;
        eachPage(pages, [&](uint32_t page) { some |= owner[page] == t; });
        return some;
    }

    // Room in the ring, in one piece.
    uint64_t reserve(uint32_t count)
    {
        if (head % kRingSlots + count > kRingSlots)
            head += kRingSlots - head % kRingSlots;
        const uint64_t at = head;
        if (at + count > tail.load(std::memory_order_acquire) + kRingSlots)
        {
            ++stats.ringWaits;
            ++stats.waits;
            std::unique_lock lock(queueMutex);
            waiting = true;
            queueReady.notify_one();
            queueProgress.wait(lock, [&] { return broken.load() || at + count <= tail.load(std::memory_order_acquire) + kRingSlots; });
            waiting = false;
        }
        head = at + count;
        return at;
    }
    uint8_t *at(uint64_t slot) const { return ring + (slot % kRingSlots) * kSlotBytes; }

    std::unique_ptr<Packet> newPacket(Packet::Kind kind)
    {
        std::unique_ptr<Packet> p;
        {
            std::lock_guard lock(queueMutex);
            if (!spare.empty())
            {
                p = std::move(spare.back());
                spare.pop_back();
            }
        }
        if (!p)
            p = std::make_unique<Packet>();
        p->kind = kind;
        p->scale = scale;
        p->begin = head;
        ++packets;
        return p;
    }
    void send(std::unique_ptr<Packet> p)
    {
        p->end = head;
        std::lock_guard lock(queueMutex);
        queue.push_back(std::move(p));
        queueReady.notify_one();
    }

    // Copies pages from local memory.
    void refresh(Packet &p, const std::shared_ptr<Target> &t, const GSPageSet &pages, GSRaster &raster, const uint8_t *vram)
    {
        bool any = false;
        for (uint64_t w : pages.w)
            any |= w != 0u;
        if (!any)
            return;
        raster.beginRead(pages);
        const uint32_t psm = psmOf(t->format);
        const auto load = [&](const Rect &r)
        {
            const uint32_t w = static_cast<uint32_t>(r.x1 - r.x0), h = static_cast<uint32_t>(r.y1 - r.y0);
            const uint64_t data = reserve((w * h * 4u + kSlotBytes - 1u) / kSlotBytes);
            uint32_t *out = reinterpret_cast<uint32_t *>(at(data));
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; x += 8u, out += 8)
                {
                    uint32_t row[8];
                    GSRaster::loadRow8(vram, psm, t->base * 32u, t->width, static_cast<uint32_t>(r.x0) + x, static_cast<uint32_t>(r.y0) + y, row);
                    if (t->format == Format::Colour16 || t->format == Format::Colour16S)
                        for (uint32_t &c : row)
                            c = ((c & 0x1Fu) << 3u) | ((c & 0x3E0u) << 6u) | ((c & 0x7C00u) << 9u) | ((c & 0x8000u) << 16u);
                    std::memcpy(out, row, sizeof(row));
                }
            p.refreshes.push_back({t, r, data});
        };
        // Neighbouring pages of a row in one piece.
        Rect open;
        eachPage(pages, [&](uint32_t page)
        {
            ++stats.refreshed;
            const Rect r = t->pageRect(page);
            if (r.y1 > kRows)
                return;
            if (!open.empty() && r.y0 == open.y0 && r.x0 == open.x1)
                open.x1 = r.x1;
            else
            {
                if (!open.empty())
                    load(open);
                open = r;
            }
        });
        if (!open.empty())
            load(open);
    }

    static Rect spriteRect(const GSHiResState &s, const Primitive &p)
    {
        const auto place = [&](const GSRasterVertex &v, int axis) { return (axis ? v.y : v.x) - s.offset[axis]; };
        const auto up = [](int v) { return (v + 15) >> 4; };
        Rect r;
        r.x0 = std::max(up(std::min(place(p.v[0], 0), place(p.v[1], 0))), s.scissor[0]);
        r.x1 = std::min(up(std::max(place(p.v[0], 0), place(p.v[1], 0))), s.scissor[2]);
        r.y0 = std::max(up(std::min(place(p.v[0], 1), place(p.v[1], 1))), s.scissor[1]);
        r.y1 = std::min(up(std::max(place(p.v[0], 1), place(p.v[1], 1))), s.scissor[3]);
        return r;
    }

    // Whether a batch does the same to every pixel of the pages it touches. Only then can a depth buffer be
    // drawn on as a picture: the two formats arrange a page's pixels differently.
    static bool uniformPages(const GSHiResBatch &b, int pageRows)
    {
        const Primitive *prims = static_cast<const Primitive *>(b.primitives);
        for (uint32_t i = 0; i < b.primitiveCount; ++i)
        {
            const GSHiResState &s = b.states[prims[i].state];
            if (s.primitive != GS_PRIM_SPRITE || (s.mode & (GSHiResState::kTextured | GSHiResState::kDithered)) != 0u)
                return false;
            const Rect r = spriteRect(s, prims[i]);
            if ((r.x0 | r.x1) % 64 != 0 || (r.y0 | r.y1) % pageRows != 0)
                return false;
        }
        return true;
    }

    void nativeOnly(const GSPageSet &pages)
    {
        eachPage(pages, [&](uint32_t page) { owner[page] = nullptr; });
    }

    void draw(GSHiResBatch &b, GSRaster &raster, const uint8_t *vram)
    {
        using M = GSHiResState;
        ++stats.batches;
        if (b.primitiveCount == 0u || b.x1 < b.x0 || b.y1 < b.y0)
            return;
        const Primitive *prims = static_cast<const Primitive *>(b.primitives);
        const Format frameFormat = formatOf(b.framePsm);
        GSPageSet framePages, depthPages;
        framePages.addRect(b.framePsm, b.frameBase * 32u, b.frameWidth, b.x0, b.y0, b.x1, b.y1);
        if (b.depthUsed)
            depthPages.addRect(b.depthPsm, b.depthBase * 32u, b.frameWidth, b.x0, b.y0, b.x1, b.y1);

        std::shared_ptr<Target> colour, depth;
        if (frameFormat != Format::None && b.frameWidth >= kMinimumWidth && b.x1 < static_cast<int>(b.frameWidth) * 64 && b.y1 < kRows && !(b.depthUsed && framePages.meets(depthPages)))
        {
            std::shared_ptr<Target> twin;
            if (!isDepth(frameFormat))
                twin = findTarget(b.frameBase, b.frameWidth, depthTwin(frameFormat));
            if (twin && ownsSome(framePages, twin.get()))
            {
                if (uniformPages(b, twin->pageRows()))
                    colour = twin;
            }
            else
                colour = target(b.frameBase, b.frameWidth, frameFormat);
            if (colour && b.depthUsed)
                depth = target(b.depthBase, b.frameWidth, formatOf(b.depthPsm));
        }
        if (!colour)
        {
            ++stats.native;
            nativeOnly(framePages);
            if (b.depthWritten)
                nativeOnly(depthPages);
            return;
        }

        packet = newPacket(Packet::Draw);
        Packet &p = *packet;
        p.colour = colour;
        p.depth = depth;

        // What gets sampled, as memory is before this batch.
        states.assign(b.states, b.states + b.stateCount);
        std::vector<int32_t> &sourceOf = sourceScratch;
        std::vector<uint32_t> &samplerOf = samplerScratch;
        sourceOf.assign(b.stateCount, -1);
        samplerOf.assign(b.stateCount, 0u);
        for (uint32_t i = 0; i < b.stateCount; ++i)
            if (b.textures[i].drawn && b.textures[i].x1 >= 0)
                for (uint32_t j = 0; j < i; ++j) // one rectangle per picture
                    if (b.textures[j].drawn && b.textures[j].texels == b.textures[i].texels)
                    {
                        GSHiResTexture &a = b.textures[j], &o = b.textures[i];
                        a.x0 = o.x0 = std::min(a.x0, o.x0);
                        a.y0 = o.y0 = std::min(a.y0, o.y0);
                        a.x1 = o.x1 = std::max(a.x1, o.x1);
                        a.y1 = o.y1 = std::max(a.y1, o.y1);
                    }
        for (uint32_t i = 0; i < b.stateCount; ++i)
        {
            M &s = states[i];
            if ((s.mode & M::kTextured) != 0u && !resolve(p, s, b.textures[i], sourceOf[i], samplerOf[i], raster, vram))
                s.mode &= ~static_cast<uint32_t>(M::kTextured);
            if (scale == 1)
                s.mode |= M::kByHand;
            else
            {
                // Dithering hides the steps between the few colours of a 16-bit picture. Here such a picture
                // keeps all of them, as do copies of one. Whatever counts in one still has to wrap around.
                if (s.primitive == GS_PRIM_SPRITE && (s.mode & M::kPicture) != 0u && s.texa >> 24u == 2u && s.mask == 0xFF000000u && (s.mode & (M::kAlphaTest | M::kFrame16)) == M::kAlphaTest &&
                    ((s.mode >> M::kAtstShift) & 7u) == 4u)
                    s.mode |= M::kShadow;
                if ((s.mode & (M::kDithered | M::kPicture)) != 0u)
                    s.mode &= ~static_cast<uint32_t>(M::kTruncate);
                s.mode &= ~static_cast<uint32_t>(M::kDithered);
            }
        }

        // Pages whose current content is elsewhere, except those this batch starts by filling.
        GSPageSet staleFrame, staleDepth;
        bool stale = false;
        eachPage(framePages, [&](uint32_t page) { if (owner[page] != colour.get()) staleFrame.add(page), stale = true; });
        if (depth)
            eachPage(depthPages, [&](uint32_t page) { if (owner[page] != depth.get()) staleDepth.add(page), stale = true; });
        if (stale)
        {
            Rect frameFilled, depthFilled;
            const uint32_t full = isSixteen(colour->format) ? 0x80F8F8F8u : 0xFFFFFFFFu;
            for (uint32_t i = 0; i < b.primitiveCount; ++i)
            {
                const M &s = states[prims[i].state];
                if (s.primitive != GS_PRIM_SPRITE || (s.mode & (M::kAlphaTest | M::kDestTest | M::kDepthRead)) != 0u)
                    break;
                const auto isDest = [&](uint32_t shift) { return ((s.blend >> shift) & 3u) == 1u; };
                const bool mixes = (s.mode & M::kBlended) != 0u && (isDest(0u) || isDest(2u) || isDest(4u) || isDest(6u));
                const bool fillsFrame = !mixes && (s.mask & full) == full, fillsDepth = (s.mode & M::kDepthWrite) != 0u && s.depthKeep == 0u;
                if (!fillsFrame && !fillsDepth)
                    break;
                const Rect r = spriteRect(b.states[prims[i].state], prims[i]);
                if (fillsFrame)
                    frameFilled.add(r);
                if (fillsDepth)
                    depthFilled.add(r);
            }
            const auto without = [](const GSPageSet &pages, const Target &t, const Rect &filled)
            {
                GSPageSet rest;
                eachPage(pages, [&](uint32_t page) { if (!filled.covers(t.pageRect(page))) rest.add(page); });
                return rest;
            };
            refresh(p, colour, without(staleFrame, *colour, frameFilled), raster, vram);
            if (depth)
                refresh(p, depth, without(staleDepth, *depth, depthFilled), raster, vram);
        }
        eachPage(framePages, [&](uint32_t page) { owner[page] = colour.get(); });
        if (depth)
            eachPage(depthPages, [&](uint32_t page) { owner[page] = depth.get(); });

        // States, leaving out repetitions.
        for (uint32_t i = 0; i < b.stateCount; ++i)
            for (int32_t &edge : states[i].scissor)
                edge *= scale;
        const uint64_t stateSlots = reserve(b.stateCount);
        std::memcpy(at(stateSlots), states.data(), states.size() * sizeof(M));
        const uint64_t primSlots = reserve(b.primitiveCount);
        std::memcpy(at(primSlots), prims, static_cast<size_t>(b.primitiveCount) * kSlotBytes);

        uint32_t lastState = UINT32_MAX;
        bool lowered = false;
        int barriers = 0;
        for (uint32_t i = 0; i < b.primitiveCount; ++i)
        {
            const uint32_t index = prims[i].state;
            if (index == lastState)
            {
                ++p.runs.back().count;
                continue;
            }
            const M &s = states[index];
            if (lastState != UINT32_MAX && sourceOf[index] == sourceOf[lastState] && samplerOf[index] == samplerOf[lastState] && std::memcmp(&s, &states[lastState], sizeof(M)) == 0)
            {
                lastState = index;
                ++p.runs.back().count;
                continue;
            }
            lastState = index;
            Run r{};
            r.first = static_cast<uint32_t>((primSlots + i) % kRingSlots);
            r.count = 1u;
            r.state = static_cast<uint32_t>((stateSlots + index) % kRingSlots);
            r.source = sourceOf[index];
            r.sampler = samplerOf[index];
            r.corners = s.primitive >= GS_PRIM_TRIANGLE && s.primitive <= GS_PRIM_TRIFAN ? 3u : 6u;
            std::copy_n(s.scissor, 4, r.scissor);
            // As long as depth only grows, a pixel that is hidden now stays hidden, and the test can come before
            // the texture is read. Where something lowered it, that has to be finished first.
            if ((s.mode & M::kDepthRead) != 0u)
            {
                if (lowered && barriers < 8)
                {
                    r.barrier = true;
                    ++barriers;
                    lowered = false;
                }
                if (!lowered)
                    r.state |= 0x80000000u;
            }
            else if ((s.mode & M::kDepthWrite) != 0u)
                lowered = true;
            p.runs.push_back(r);
        }
        stats.runs += p.runs.size();
        stats.primitives += b.primitiveCount;
        send(std::move(packet));
    }

    // Decides what a state samples. False if there is nothing to sample.
    bool resolve(Packet &p, GSHiResState &s, const GSHiResTexture &t, int32_t &source, uint32_t &sampler, GSRaster &raster, const uint8_t *vram)
    {
        using M = GSHiResState;
        if (!t.texels || t.w == 0u || t.h == 0u || (t.drawn && t.x1 < t.x0))
            return false;
        const bool linear = (s.mode & M::kLinear) != 0u;
        const uint32_t texa = std::exchange(s.texa, 0u);
        s.texOrigin[0] = s.texOrigin[1] = 0;
        if (!t.drawn)
        {
            if (t.image->packet != packets)
            {
                Source o;
                o.image = t.image;
                o.texels = t.texels;
                o.owner = t.owner;
                o.w = static_cast<int>(t.w);
                o.h = static_cast<int>(t.h);
                t.image->packet = packets;
                t.image->source = p.sources.size();
                p.sources.push_back(std::move(o));
            }
            source = static_cast<int32_t>(t.image->source);
            s.texInverse[0] = 1.0f / static_cast<float>(t.w);
            s.texInverse[1] = 1.0f / static_cast<float>(t.h);
            if (t.wrap[0] == 3u || t.wrap[1] == 3u)
                s.mode |= M::kByHand;
            sampler = samplerIndex(t.wrap[0] == 0u, t.wrap[1] == 0u, !linear ? 0u : scale > 1 ? 2u : 1u);
            return true;
        }

        // Something the game drew: the large buffer if that holds it, else the console's pixels.
        for (size_t i = 0; i < p.sources.size() && source < 0; ++i)
            if (p.sources[i].texels == t.texels)
                source = static_cast<int32_t>(i);
        if (source < 0)
        {
            Source o;
            o.texels = t.texels;
            const Format format = formatOf(t.psm);
            if (format != Format::None && !isDepth(format) && (t.base & 31u) == 0u && t.x1 < static_cast<int>(t.width) * 64 && t.y1 < kRows)
                if (auto picture = findTarget(t.base >> 5u, t.width, format))
                {
                    GSPageSet pages;
                    pages.addRect(t.psm, t.base, t.width, t.x0, t.y0, t.x1, t.y1);
                    if (ownsSome(pages, picture.get()))
                    {
                        GSPageSet missing;
                        eachPage(pages, [&](uint32_t page) { if (owner[page] != picture.get()) missing.add(page); });
                        refresh(p, picture, missing, raster, vram);
                        eachPage(missing, [&](uint32_t page) { if (!owner[page]) owner[page] = picture.get(); });
                        o.copy = picture == p.colour;
                        o.picture = std::move(picture);
                    }
                }
            if (!o.picture)
            {
                o.w = t.x1 - t.x0 + 1;
                o.h = t.y1 - t.y0 + 1;
                o.data = reserve(static_cast<uint32_t>((static_cast<size_t>(o.w) * static_cast<size_t>(o.h) * 4u + kSlotBytes - 1u) / kSlotBytes));
                uint8_t *out = at(o.data);
                for (int y = 0; y < o.h; ++y, out += o.w * 4)
                    std::memcpy(out, t.texels + static_cast<size_t>(t.y0 + y) * t.w + t.x0, static_cast<size_t>(o.w) * 4u);
            }
            source = static_cast<int32_t>(p.sources.size());
            p.sources.push_back(std::move(o));
        }
        const Source &o = p.sources[static_cast<size_t>(source)];
        const bool exact = (s.mode & M::kAlphaTest) != 0u && ((s.mode >> M::kAtstShift) & 7u) == 4u;
        if (o.picture)
        {
            s.mode |= M::kPicture;
            if (t.psm != GS_PSM_CT32)
                s.texa = texa | (t.psm == GS_PSM_CT24 ? 1u << 24u : 2u << 24u);
            s.texInverse[0] = 1.0f / static_cast<float>(o.picture->width * 64u * static_cast<uint32_t>(scale));
            s.texInverse[1] = 1.0f / static_cast<float>(kRows * scale);
            sampler = samplerIndex(false, false, exact ? 0u : 1u);
            return true;
        }
        s.texOrigin[0] = t.x0;
        s.texOrigin[1] = t.y0;
        s.texInverse[0] = 1.0f / static_cast<float>(o.w);
        s.texInverse[1] = 1.0f / static_cast<float>(o.h);
        if (t.wrap[0] == 3u || t.wrap[1] == 3u)
            s.mode |= M::kByHand;
        sampler = samplerIndex(t.wrap[0] == 0u && o.w == static_cast<int>(t.w), t.wrap[1] == 0u && o.h == static_cast<int>(t.h), exact ? 0u : 1u);
        return true;
    }
    static uint32_t samplerIndex(bool repeatS, bool repeatT, uint32_t filter) { return (repeatS ? 0u : 1u) * 4u * 3u + (repeatT ? 0u : 1u) * 3u + filter; }

    std::vector<int32_t> sourceScratch;
    std::vector<uint32_t> samplerScratch;

    bool capture(const GSPresentationRequest &d, uint64_t number)
    {
        const bool on1 = (d.pmode & 1u) != 0u && ((d.dispfb1 >> 9u) & 0x3Fu) != 0u, on2 = (d.pmode & 2u) != 0u && ((d.dispfb2 >> 9u) & 0x3Fu) != 0u;
        if (!on1 && !on2)
            return false;
        struct Circuit
        {
            uint32_t base, width, psm;
            int x, y, w, h;
        };
        const auto circuit = [](uint64_t fb, uint64_t display) -> Circuit
        {
            const int magH = static_cast<int>((display >> 23u) & 0xFu) + 1, magV = static_cast<int>((display >> 27u) & 3u) + 1;
            return {static_cast<uint32_t>(fb & 0x1FFu), static_cast<uint32_t>((fb >> 9u) & 0x3Fu), static_cast<uint32_t>((fb >> 15u) & 0x1Fu),
                    static_cast<int>((fb >> 32u) & 0x7FFu), static_cast<int>((fb >> 43u) & 0x7FFu),
                    (static_cast<int>((display >> 32u) & 0xFFFu) + 1) / magH, (static_cast<int>((display >> 44u) & 0x7FFu) + 1) / magV};
        };
        Circuit c = on1 ? circuit(d.dispfb1, d.display1) : circuit(d.dispfb2, d.display2);
        if (on1 && on2)
        {
            // Both circuits show the same picture a line apart, which only softens it for a television. Take all
            // the lines there are, once.
            const Circuit o = circuit(d.dispfb2, d.display2);
            if (o.base != c.base || o.width != c.width || o.psm != c.psm || o.x != c.x || o.w != c.w || std::abs(o.y - c.y) > 1)
                return false;
            const int bottom = std::max(c.y + c.h, o.y + o.h);
            c.y = std::min(c.y, o.y);
            c.h = bottom - c.y;
        }
        const auto t = findTarget(c.base, c.width, formatOf(c.psm));
        if (!t || isDepth(t->format))
            return false;
        c.w = std::min(c.w, static_cast<int>(c.width) * 64 - c.x);
        c.h = std::min(c.h, kRows - c.y);
        if (c.w <= 0 || c.h <= 0)
            return false;
        // A last line outside the buffer's drawn part would otherwise keep the whole picture away.
        GSPageSet pages;
        pages.addRect(c.psm, c.base * 32u, c.width, c.x, c.y, c.x + c.w - 1, c.y + c.h - 1);
        if (!ownsAll(pages, t.get()))
            return false;
        auto p = newPacket(Packet::Capture);
        p->colour = t;
        p->rect = {c.x, c.y, c.x + c.w, c.y + c.h};
        p->number = number;
        newest.store(number, std::memory_order_relaxed);
        send(std::move(p));
        return true;
    }

    // ================================================================ OpenGL thread

    void run()
    {
        ThreadNaming::SetCurrentThreadName("GS high res");
        glfwMakeContextCurrent(window);
        if (!setup())
        {
            glfwMakeContextCurrent(nullptr);
            return;
        }
        ready.store(true, std::memory_order_release);
        for (;;)
        {
            std::unique_ptr<Packet> p;
            {
                std::unique_lock lock(queueMutex);
                if (queue.empty())
                {
                    if (stop)
                        break;
                    if (waiting)
                    {
                        lock.unlock();
                        drain();
                        continue;
                    }
                    queueReady.wait(lock, [&] { return stop || waiting || !queue.empty(); });
                    continue;
                }
                p = std::move(queue.front());
                queue.pop_front();
            }
            if (!broken.load(std::memory_order_relaxed))
                execute(*p);
            if (p->done)
            {
                p->done->store(true, std::memory_order_release);
                p->done->notify_all();
            }
            executed = p->end;
            const bool boundary = p->kind == Packet::Capture;
            p->colour.reset();
            p->depth.reset();
            p->refreshes.clear();
            p->sources.clear();
            p->runs.clear();
            p->pixels = nullptr;
            p->done = nullptr;
            {
                std::lock_guard lock(queueMutex);
                spare.push_back(std::move(p));
            }
            if (boundary || executed - fenced >= kRingSlots / 8u)
                insertFence();
            retire();
            collect();
        }
        gl.Finish();
        glfwMakeContextCurrent(nullptr);
    }

    void insertFence()
    {
        if (executed == fenced)
            return;
        fences.push_back({gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), executed});
        fenced = executed;
        gl.Flush();
    }
    void retire()
    {
        bool progress = false;
        while (!fences.empty())
        {
            const GLenum r = gl.ClientWaitSync(fences.front().sync, 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED)
                break;
            gl.DeleteSync(fences.front().sync);
            tail.store(fences.front().end, std::memory_order_release);
            fences.pop_front();
            progress = true;
        }
        if (progress)
        {
            std::lock_guard lock(queueMutex);
            if (waiting)
                queueProgress.notify_all();
        }
    }
    // The GS thread waits for room.
    void drain()
    {
        insertFence();
        if (!fences.empty())
            gl.ClientWaitSync(fences.front().sync, GL_SYNC_FLUSH_COMMANDS_BIT, 1'000'000u);
        retire();
        if (fences.empty() && executed != tail.load(std::memory_order_relaxed))
            tail.store(executed, std::memory_order_release);
        std::lock_guard lock(queueMutex);
        queueProgress.notify_all();
    }
    void collect()
    {
        std::vector<GLuint> t, f;
        {
            std::lock_guard lock(garbage->mutex);
            t.swap(garbage->textures);
            f.swap(garbage->framebuffers);
        }
        if (!t.empty())
            gl.DeleteTextures(static_cast<GLsizei>(t.size()), t.data());
        if (!f.empty())
            gl.DeleteFramebuffers(static_cast<GLsizei>(f.size()), f.data());
    }

    static void GLAD_API_PTR debugMessage(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar *text, const void *)
    {
        if (severity != GL_DEBUG_SEVERITY_NOTIFICATION)
            std::fprintf(stderr, "[hires] OpenGL%s: %s\n", type == GL_DEBUG_TYPE_ERROR ? " error" : "", text);
    }

    bool setup()
    {
        if (const char *missing = gl.load())
        {
            fail(missing);
            return false;
        }
        GLint n = 0;
        bool interlock = false;
        gl.GetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i)
            interlock |= std::strcmp(reinterpret_cast<const char *>(gl.GetStringi(GL_EXTENSIONS, static_cast<GLuint>(i))), "GL_ARB_fragment_shader_interlock") == 0;
        if (!interlock)
        {
            fail("the graphics driver does not offer GL_ARB_fragment_shader_interlock");
            return false;
        }
        if (std::getenv("CREATURE_GL_DEBUG"))
        {
            gl.Enable(GL_DEBUG_OUTPUT);
            gl.Enable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
            gl.DebugMessageCallback(debugMessage, nullptr);
        }
        const GLsizeiptr bytes = static_cast<GLsizeiptr>(kRingSlots) * kSlotBytes;
        gl.CreateBuffers(1, &ringBuffer);
        gl.NamedBufferStorage(ringBuffer, bytes, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        ring = static_cast<uint8_t *>(gl.MapNamedBufferRange(ringBuffer, 0, bytes, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT));
        gl.CreateBuffers(1, &localBuffer);
        gl.NamedBufferStorage(localBuffer, bytes, nullptr, 0);
        gl.CreateVertexArrays(1, &vertexArray);
        gl.BindVertexArray(vertexArray);
        gl.CreateFramebuffers(1, &drawFramebuffer);
        for (int s = 0; s < 2; ++s)
            for (int t = 0; t < 2; ++t)
                for (int f = 0; f < 3; ++f)
                {
                    GLuint &id = samplers[s][t][f];
                    gl.CreateSamplers(1, &id);
                    gl.SamplerParameteri(id, GL_TEXTURE_WRAP_S, s ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                    gl.SamplerParameteri(id, GL_TEXTURE_WRAP_T, t ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                    gl.SamplerParameteri(id, GL_TEXTURE_MAG_FILTER, f ? GL_LINEAR : GL_NEAREST);
                    gl.SamplerParameteri(id, GL_TEXTURE_MIN_FILTER, f == 2 ? GL_LINEAR_MIPMAP_LINEAR : f == 1 ? GL_LINEAR : GL_NEAREST);
                    if (f == 2)
                        gl.SamplerParameterf(id, GL_TEXTURE_MAX_ANISOTROPY, 16.0f);
                }
        gl.CreateTextures(GL_TEXTURE_2D, 2, staging);
        gl.CreateFramebuffers(2, stagingFramebuffer);
        for (int i = 0; i < 2; ++i)
        {
            gl.TextureStorage2D(staging[i], 1, i ? GL_R32UI : GL_RGBA8, 4096, 64);
            gl.NamedFramebufferTexture(stagingFramebuffer[i], GL_COLOR_ATTACHMENT0, staging[i], 0);
        }
        gl.Enable(GL_SCISSOR_TEST);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        const GLenum error = gl.GetError();
        if (!ring || error != GL_NO_ERROR)
        {
            fail("setting up OpenGL failed");
            return false;
        }
        return program(std::max(1, wanted.load())) != 0u;
    }

    GLuint program(int atScale)
    {
        GLuint &id = programs[atScale];
        if (id)
            return id;
        const auto start = std::chrono::steady_clock::now();
        const std::string head = "#version 450 core\n#extension GL_ARB_fragment_shader_interlock : enable\n#define SCALE " + std::to_string(atScale) + "\n";
        const GLuint made = gl.CreateProgram();
        for (const auto &[type, body] : {std::pair<GLenum, const char *>{GL_VERTEX_SHADER, GSHiResShaders::kVertex}, {GL_FRAGMENT_SHADER, GSHiResShaders::kFragment}})
        {
            const GLuint shader = gl.CreateShader(type);
            const char *parts[3] = {head.c_str(), GSHiResShaders::kCommon, body};
            gl.ShaderSource(shader, 3, parts, nullptr);
            gl.CompileShader(shader);
            GLint ok = 0;
            gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            char log[4096]{};
            gl.GetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
            if (log[0])
                std::fprintf(stderr, "[hires] %s shader: %s\n", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
            if (!ok)
            {
                fail("a shader did not compile");
                return 0u;
            }
            gl.AttachShader(made, shader);
            gl.DeleteShader(shader);
        }
        gl.LinkProgram(made);
        GLint ok = 0;
        gl.GetProgramiv(made, GL_LINK_STATUS, &ok);
        char log[4096]{};
        gl.GetProgramInfoLog(made, sizeof(log) - 1, nullptr, log);
        if (log[0])
            std::fprintf(stderr, "[hires] program: %s\n", log);
        if (!ok)
        {
            fail("the shaders did not link");
            return 0u;
        }
        std::fprintf(stderr, "[hires] ready at %dx after %.0f ms\n", atScale, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        return id = made;
    }

    void prepareTarget(Target &t, int atScale)
    {
        if (t.texture)
            return;
        const bool depth = isDepth(t.format);
        gl.CreateTextures(GL_TEXTURE_2D, 1, &t.texture);
        gl.TextureStorage2D(t.texture, 1, depth ? GL_R32UI : GL_RGBA8, static_cast<GLsizei>(t.width) * 64 * atScale, kRows * atScale);
        if (depth)
        {
            gl.TextureParameteri(t.texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TextureParameteri(t.texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        gl.CreateFramebuffers(1, &t.framebuffer);
        gl.NamedFramebufferTexture(t.framebuffer, GL_COLOR_ATTACHMENT0, t.texture, 0);
        gl.ClearTexImage(t.texture, 0, depth ? GL_RED_INTEGER : GL_RGBA, depth ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, nullptr);
    }

    void execute(Packet &p)
    {
        if (p.colour)
            prepareTarget(*p.colour, p.scale);
        if (p.depth)
            prepareTarget(*p.depth, p.scale);
        switch (p.kind)
        {
        case Packet::Draw: executeDraw(p); break;
        case Packet::Capture: executeCapture(p); break;
        case Packet::Read: executeRead(p); break;
        }
    }

    GLuint textureOf(Packet &p, Source &s)
    {
        if (s.image)
        {
            if (!s.image->texture)
            {
                ++stats.uploads;
                int levels = 1;
                while ((std::max(s.w, s.h) >> levels) > 0)
                    ++levels;
                gl.CreateTextures(GL_TEXTURE_2D, 1, &s.image->texture);
                gl.TextureStorage2D(s.image->texture, levels, GL_RGBA8, s.w, s.h);
                gl.TextureSubImage2D(s.image->texture, 0, 0, 0, s.w, s.h, GL_RGBA, GL_UNSIGNED_BYTE, s.texels);
                if (levels > 1)
                    gl.GenerateTextureMipmap(s.image->texture);
            }
            return s.image->texture;
        }
        if (s.picture)
        {
            prepareTarget(*s.picture, p.scale);
            if (!s.copy)
                return s.picture->texture;
            // Read what was there before this batch.
            ++stats.copies;
            if (!copies || copies->width != s.picture->width || copies->base != static_cast<uint32_t>(p.scale))
            {
                copies = std::make_shared<Target>();
                copies->garbage = garbage;
                copies->width = s.picture->width;
                copies->base = static_cast<uint32_t>(p.scale);
                copies->format = Format::Colour32;
                prepareTarget(*copies, p.scale);
            }
            gl.CopyImageSubData(s.picture->texture, GL_TEXTURE_2D, 0, 0, 0, 0, copies->texture, GL_TEXTURE_2D, 0, 0, 0, 0, static_cast<GLsizei>(s.picture->width) * 64 * p.scale, kRows * p.scale, 1);
            return copies->texture;
        }
        ++stats.uploads;
        Upload *use = nullptr;
        size_t same = 0;
        for (Upload &u : uploads)
            if (u.w == s.w && u.h == s.h)
            {
                ++same;
                if (!use || u.use < use->use)
                    use = &u;
            }
        if (same < 4u)
        {
            if (uploads.size() >= 64u)
            {
                const auto oldest = std::min_element(uploads.begin(), uploads.end(), [](const Upload &a, const Upload &b) { return a.use < b.use; });
                gl.DeleteTextures(1, &oldest->texture);
                uploads.erase(oldest);
            }
            Upload u{s.w, s.h, 0u, 0u};
            gl.CreateTextures(GL_TEXTURE_2D, 1, &u.texture);
            gl.TextureStorage2D(u.texture, 1, GL_RGBA8, s.w, s.h);
            uploads.push_back(u);
            use = &uploads.back();
        }
        use->use = ++uploadClock;
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, ringBuffer);
        gl.TextureSubImage2D(use->texture, 0, 0, 0, s.w, s.h, GL_RGBA, GL_UNSIGNED_BYTE, reinterpret_cast<const void *>((s.data % kRingSlots) * kSlotBytes));
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        return use->texture;
    }

    void executeDraw(Packet &p)
    {
        const GLuint shader = program(p.scale);
        if (!shader)
            return;
        const bool timed = !freeQueries.empty() || timers.size() < 256u;
        if (timed)
        {
            GLuint q = 0;
            if (freeQueries.empty())
                gl.CreateQueries(GL_TIME_ELAPSED, 1, &q);
            else
            {
                q = freeQueries.back();
                freeQueries.pop_back();
            }
            gl.BeginQuery(GL_TIME_ELAPSED, q);
            timers.push_back({q, drawnVblank});
        }

        gl.Disable(GL_SCISSOR_TEST);
        for (const Refresh &r : p.refreshes)
        {
            const int depth = isDepth(r.target->format) ? 1 : 0, w = r.rect.x1 - r.rect.x0, h = r.rect.y1 - r.rect.y0;
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, ringBuffer);
            gl.TextureSubImage2D(staging[depth], 0, 0, 0, w, h, depth ? GL_RED_INTEGER : GL_RGBA, depth ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, reinterpret_cast<const void *>((r.data % kRingSlots) * kSlotBytes));
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            gl.BlitNamedFramebuffer(stagingFramebuffer[depth], r.target->framebuffer, 0, 0, w, h, r.rect.x0 * p.scale, r.rect.y0 * p.scale, r.rect.x1 * p.scale, r.rect.y1 * p.scale, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        std::vector<GLuint> &textures = textureScratch;
        textures.clear();
        for (Source &s : p.sources)
            textures.push_back(textureOf(p, s));

        // Reading the primitives over the bus for every pixel would be slow.
        const auto copyRing = [&](uint64_t from, uint64_t to)
        {
            const uint64_t a = from % kRingSlots, n = to - from;
            const uint64_t first = std::min<uint64_t>(n, kRingSlots - a);
            gl.CopyNamedBufferSubData(ringBuffer, localBuffer, static_cast<GLintptr>(a * kSlotBytes), static_cast<GLintptr>(a * kSlotBytes), static_cast<GLsizeiptr>(first * kSlotBytes));
            if (n > first)
                gl.CopyNamedBufferSubData(ringBuffer, localBuffer, 0, 0, static_cast<GLsizeiptr>((n - first) * kSlotBytes));
        };
        copyRing(p.begin, p.end);

        const GLsizei width = static_cast<GLsizei>(p.colour->width) * 64 * p.scale, height = kRows * p.scale;
        gl.NamedFramebufferParameteri(drawFramebuffer, GL_FRAMEBUFFER_DEFAULT_WIDTH, width);
        gl.NamedFramebufferParameteri(drawFramebuffer, GL_FRAMEBUFFER_DEFAULT_HEIGHT, height);
        gl.BindFramebuffer(GL_FRAMEBUFFER, drawFramebuffer);
        gl.Enable(GL_SCISSOR_TEST);
        gl.Viewport(0, 0, width, height);
        gl.UseProgram(shader);
        gl.BindVertexArray(vertexArray);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, localBuffer);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, localBuffer);
        gl.BindImageTexture(0, p.colour->texture, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
        gl.BindImageTexture(1, p.depth ? p.depth->texture : 0u, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
        gl.Uniform2f(1, 2.0f / static_cast<float>(width), 2.0f / static_cast<float>(height));
        gl.Barrier(GL_ALL_BARRIER_BITS);

        int32_t scissor[4] = {-1, -1, -1, -1};
        GLuint texture = 0, sampler = 0;
        for (const Run &r : p.runs)
        {
            if (std::memcmp(scissor, r.scissor, sizeof(scissor)) != 0)
            {
                std::memcpy(scissor, r.scissor, sizeof(scissor));
                gl.Scissor(scissor[0], scissor[1], std::max(0, scissor[2] - scissor[0]), std::max(0, scissor[3] - scissor[1]));
            }
            if (r.source >= 0)
            {
                if (const GLuint t = textures[static_cast<size_t>(r.source)]; t != texture)
                    gl.BindTextureUnit(0, texture = t);
                if (const GLuint s = samplers[r.sampler / 12u][(r.sampler / 3u) & 1u][r.sampler % 3u]; s != sampler)
                    gl.BindSampler(0, sampler = s);
            }
            if (r.barrier)
            {
                ++stats.barriers;
                gl.Barrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            }
            gl.Uniform1ui(0, r.state);
            gl.DrawArrays(GL_TRIANGLES, static_cast<GLint>(r.first * r.corners), static_cast<GLsizei>(r.count * r.corners));
        }
        gl.Barrier(GL_ALL_BARRIER_BITS);
        if (timed)
            gl.EndQuery(GL_TIME_ELAPSED);
    }
    std::vector<GLuint> textureScratch;

    void readTimers()
    {
        while (!timers.empty())
        {
            GLuint available = 0;
            gl.GetQueryObjectuiv(timers.front().query, GL_QUERY_RESULT_AVAILABLE, &available);
            if (!available)
                break;
            GLuint64 ns = 0;
            gl.GetQueryObjectui64v(timers.front().query, GL_QUERY_RESULT, &ns);
            if (timers.front().vblank != timedVblank)
            {
                gpuMs.store(gpuMs.load(std::memory_order_relaxed) * 0.95 + vblankMs * 0.05, std::memory_order_relaxed);
                vblankMs = 0.0;
                timedVblank = timers.front().vblank;
            }
            vblankMs += static_cast<double>(ns) * 1e-6;
            freeQueries.push_back(timers.front().query);
            timers.pop_front();
        }
    }

    // Notices when this thread or the graphics card falls behind the game for good.
    std::atomic<uint64_t> newest{0};
    std::atomic<int> strain{0};
    std::deque<GLsync> unfinished;
    int paceScale = 0, settling = 0;
    uint64_t paceWaits = 0;
    void watchPace(const Packet &p)
    {
        unfinished.push_back(gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0));
        while (!unfinished.empty())
        {
            const GLenum r = gl.ClientWaitSync(unfinished.front(), 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED)
                break;
            gl.DeleteSync(unfinished.front());
            unfinished.pop_front();
        }
        const uint64_t waits = stats.waits.load(std::memory_order_relaxed);
        const bool behind = unfinished.size() >= 4u || newest.load(std::memory_order_relaxed) >= p.number + 4u || waits != paceWaits;
        paceWaits = waits;
        if (p.scale != std::exchange(paceScale, p.scale))
            settling = 60; // the first pictures wait for the shaders
        if (settling > 0)
        {
            --settling;
            strain.store(0, std::memory_order_relaxed);
        }
        else
            strain.store(behind ? strain.load(std::memory_order_relaxed) + 3 : std::max(0, strain.load(std::memory_order_relaxed) - 1), std::memory_order_relaxed);
    }

    void executeCapture(Packet &p)
    {
        const int w = (p.rect.x1 - p.rect.x0) * p.scale, h = (p.rect.y1 - p.rect.y0) * p.scale;
        Slot *slot = nullptr;
        {
            std::lock_guard lock(pictureMutex);
            for (Slot &s : slots)
                if (!s.shown && (!slot || s.number < slot->number))
                    slot = &s;
            slot->number = 0; // nobody takes it from now on
        }
        if (slot->ready)
            gl.DeleteSync(std::exchange(slot->ready, nullptr));
        if (slot->released)
        {
            gl.WaitSync(slot->released, 0, GL_TIMEOUT_IGNORED);
            gl.DeleteSync(std::exchange(slot->released, nullptr));
        }
        if (slot->width != w || slot->height != h)
        {
            if (slot->texture)
                gl.DeleteTextures(1, &slot->texture);
            gl.CreateTextures(GL_TEXTURE_2D, 1, &slot->texture);
            gl.TextureStorage2D(slot->texture, 1, GL_RGBA8, w, h);
            gl.TextureParameteri(slot->texture, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl.TextureParameteri(slot->texture, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl.TextureParameteri(slot->texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.TextureParameteri(slot->texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            slot->width = w;
            slot->height = h;
        }
        gl.CopyImageSubData(p.colour->texture, GL_TEXTURE_2D, 0, p.rect.x0 * p.scale, p.rect.y0 * p.scale, 0, slot->texture, GL_TEXTURE_2D, 0, 0, 0, 0, w, h, 1);
        slot->ready = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.Flush();
        watchPace(p);
        ++stats.pictures;
        ++drawnVblank;
        readTimers();
        if (const GLenum e = gl.GetError(); e != GL_NO_ERROR)
        {
            char text[64];
            std::snprintf(text, sizeof(text), "OpenGL error %04x", e);
            fail(text);
            return;
        }
        std::lock_guard lock(pictureMutex);
        slot->number = p.number;
        pictureReady.notify_all();
    }

    void executeRead(Packet &p)
    {
        const bool depth = isDepth(p.colour->format);
        const size_t count = static_cast<size_t>(p.colour->width) * 64u * static_cast<size_t>(p.scale) * static_cast<size_t>(kRows * p.scale);
        p.pixels->resize(count);
        gl.GetTextureImage(p.colour->texture, 0, depth ? GL_RED_INTEGER : GL_RGBA, depth ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, static_cast<GLsizei>(count * 4u), p.pixels->data());
    }
};

// ==================================================================== interface

GSHiRes::GSHiRes(std::unique_ptr<Impl> impl) : m(std::move(impl)) {}

std::unique_ptr<GSHiRes> GSHiRes::create(int scale)
{
    GLFWwindow *share = glfwGetCurrentContext();
    if (!share)
        return nullptr;
    auto impl = std::make_unique<Impl>();
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_DEBUG_CONTEXT, std::getenv("CREATURE_GL_DEBUG") ? GLFW_TRUE : GLFW_FALSE);
    impl->window = glfwCreateWindow(16, 16, "high resolution", nullptr, share);
    glfwDefaultWindowHints();
    if (!impl->window)
    {
        std::fprintf(stderr, "[hires] off: no OpenGL 4.5\n");
        return nullptr;
    }
    // The window's thread needs a few of the functions itself.
    if (const char *missing = impl->gl.load())
    {
        std::fprintf(stderr, "[hires] off: no gl%s\n", missing);
        glfwDestroyWindow(impl->window);
        return nullptr;
    }
    impl->wanted = scale;
    impl->thread = std::thread([p = impl.get()] { p->run(); });
    return std::unique_ptr<GSHiRes>(new GSHiRes(std::move(impl)));
}

GSHiRes::~GSHiRes()
{
    {
        std::lock_guard lock(m->queueMutex);
        m->stop = true;
        m->queueReady.notify_all();
    }
    m->thread.join();
    glfwDestroyWindow(m->window);
}

bool GSHiRes::begin()
{
    const int want = m->wanted.load(std::memory_order_relaxed);
    const bool on = want > 0 && m->ready.load(std::memory_order_acquire) && !m->broken.load(std::memory_order_acquire);
    const int next = on ? want : 0;
    if (next != m->scale)
    {
        m->scale = next;
        m->owner.fill(nullptr);
        m->targets.clear();
    }
    return on;
}

int GSHiRes::scale() const { return m->scale; }
std::shared_ptr<GSHiResImage> GSHiRes::newImage() const { return std::make_shared<GSHiResImage>(m->garbage); }
void GSHiRes::setScale(int scale)
{
    m->wanted.store(scale, std::memory_order_relaxed);
    m->strain.store(0, std::memory_order_relaxed);
}
int GSHiRes::wantedScale() const { return m->wanted.load(std::memory_order_relaxed); }
bool GSHiRes::ready() const { return m->ready.load(std::memory_order_acquire); }
bool GSHiRes::failed() const { return m->broken.load(std::memory_order_acquire); }
bool GSHiRes::strained() const { return m->strain.load(std::memory_order_relaxed) >= 90; }
double GSHiRes::gpuMilliseconds() const { return m->gpuMs.load(std::memory_order_relaxed); }

void GSHiRes::draw(GSHiResBatch &batch, GSRaster &raster, const uint8_t *vram)
{
    if (m->scale > 0)
        m->draw(batch, raster, vram);
}

void GSHiRes::nativeWrite(const GSPageSet &pages, uint32_t psm)
{
    if (m->scale <= 0)
        return;
    // Pixels of another format are no part of a picture. The game keeps palettes and textures in the memory
    // of buffers it has no use for at the moment; one of them lands in the shadows it is about to copy.
    const Format format = psm == ~0u ? Format::None : formatOf(psm);
    Impl::eachPage(pages, [&](uint32_t page)
    {
        Target *&owner = m->owner[page];
        if (owner && (psm == ~0u || owner->format == format))
            owner = nullptr;
    });
}

bool GSHiRes::capture(const GSPresentationRequest &display, uint64_t number)
{
    const bool taken = m->scale > 0 && m->capture(display, number);
    if (!taken)
        ++m->stats.missed;
    return taken;
}

bool GSHiRes::acquire(uint64_t number, uint64_t after, std::chrono::milliseconds timeout, Picture &out)
{
    Impl &i = *m;
    std::unique_lock lock(i.pictureMutex);
    int found = -1;
    i.pictureReady.wait_for(lock, timeout, [&]
    {
        for (int s = 0; s < static_cast<int>(i.slots.size()); ++s)
            if (i.slots[static_cast<size_t>(s)].number == number)
                found = s;
        return found >= 0 || i.broken.load(std::memory_order_acquire);
    });
    if (i.broken.load(std::memory_order_acquire))
        return false;
    if (found < 0)
    {
        for (int s = 0; s < static_cast<int>(i.slots.size()); ++s)
            if (const uint64_t n = i.slots[static_cast<size_t>(s)].number; n > after && n < number)
                after = n, found = s;
        if (found < 0)
            return false;
    }
    if (i.shownSlot >= 0 && i.shownSlot != found)
    {
        // Everything that showed the last picture has been issued by now.
        Impl::Slot &last = i.slots[static_cast<size_t>(i.shownSlot)];
        last.released = i.gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        last.shown = false;
        i.gl.Flush();
    }
    Impl::Slot &slot = i.slots[static_cast<size_t>(found)];
    slot.shown = true;
    i.shownSlot = found;
    if (slot.ready)
    {
        i.gl.WaitSync(slot.ready, 0, GL_TIMEOUT_IGNORED);
        i.gl.DeleteSync(std::exchange(slot.ready, nullptr));
    }
    out = {slot.texture, slot.width, slot.height, slot.number};
    return true;
}

std::string GSHiRes::report()
{
    auto &s = m->stats;
    char text[400];
    std::snprintf(text, sizeof(text), "scale=%d gpu=%.2fms batches=%llu runs=%llu prims=%llu native=%llu refreshed_pages=%llu uploads=%llu copies=%llu barriers=%llu pictures=%llu missed=%llu ring_waits=%llu",
                  m->wanted.load(), gpuMilliseconds(), static_cast<unsigned long long>(s.batches.exchange(0)), static_cast<unsigned long long>(s.runs.exchange(0)), static_cast<unsigned long long>(s.primitives.exchange(0)),
                  static_cast<unsigned long long>(s.native.exchange(0)), static_cast<unsigned long long>(s.refreshed.exchange(0)), static_cast<unsigned long long>(s.uploads.exchange(0)), static_cast<unsigned long long>(s.copies.exchange(0)),
                  static_cast<unsigned long long>(s.barriers.exchange(0)), static_cast<unsigned long long>(s.pictures.exchange(0)), static_cast<unsigned long long>(s.missed.exchange(0)), static_cast<unsigned long long>(s.ringWaits.exchange(0)));
    return text;
}

bool GSHiRes::readBack(uint64_t number, std::vector<uint32_t> &rgba, int &width, int &height)
{
    Picture p;
    if (!acquire(number, number, std::chrono::milliseconds(3000), p))
        return false;
    width = p.width;
    height = p.height;
    rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    m->gl.GetTextureImage(p.texture, 0, GL_RGBA, GL_UNSIGNED_BYTE, static_cast<GLsizei>(rgba.size() * 4u), rgba.data());
    return true;
}

std::string GSHiRes::compare(GSRaster &raster, const uint8_t *vram, int tolerance, const char *dump)
{
    std::string text;
    if (m->scale <= 0)
        return "off";
    raster.finish();
    const int scale = m->scale;
    for (const auto &t : m->targets)
    {
        std::vector<uint32_t> pixels;
        std::atomic<bool> done{false};
        auto p = m->newPacket(Impl::Packet::Read);
        p->colour = t;
        p->pixels = &pixels;
        p->done = &done;
        m->send(std::move(p));
        done.wait(false, std::memory_order_acquire);
        if (pixels.empty())
            return "failed";
        const size_t stride = static_cast<size_t>(t->width) * 64u * static_cast<size_t>(scale);
        const bool depth = isDepth(t->format), sixteen = isSixteen(t->format);
        uint32_t pages = 0, seen = 0, wrong = 0, worst = 0;
        int at[2] = {-1, -1};
        uint32_t values[2]{};
        std::vector<uint32_t> difference(dump ? static_cast<size_t>(t->width) * 64u * kRows : 0u);
        uint32_t histogram[4][4]{};
        for (uint32_t page = 0; page < 512u; ++page)
        {
            const Rect r = t->pageRect(page);
            if (m->owner[page] != t.get() || r.y1 > kRows)
                continue;
            ++pages;
            for (int y = r.y0; y < r.y1; ++y)
                for (int x = r.x0; x < r.x1; x += 8)
                {
                    uint32_t row[8];
                    GSRaster::loadRow8(vram, psmOf(t->format), t->base * 32u, t->width, static_cast<uint32_t>(x), static_cast<uint32_t>(y), row);
                    for (int i = 0; i < 8; ++i)
                    {
                        uint32_t c = row[i], h = pixels[static_cast<size_t>(y * scale) * stride + static_cast<size_t>((x + i) * scale)], off = 0;
                        if (depth)
                            off = c > h ? c - h : h - c;
                        else
                        {
                            if (sixteen)
                            {
                                c = ((c & 0x1Fu) << 3u) | ((c & 0x3E0u) << 6u) | ((c & 0x7C00u) << 9u) | ((c & 0x8000u) << 16u);
                                h &= 0x80F8F8F8u;
                            }
                            for (int s = 0; s < 32; s += 8)
                                off = std::max<uint32_t>(off, static_cast<uint32_t>(std::abs(static_cast<int>((c >> s) & 255u) - static_cast<int>((h >> s) & 255u))));
                        }
                        ++seen;
                        if (!depth) for (int s = 0; s < 4; ++s) { const int d = std::abs(static_cast<int>((c >> (s * 8)) & 255u) - static_cast<int>((h >> (s * 8)) & 255u)); ++histogram[s][d == 0 ? 0 : d <= 1 ? 1 : d <= 8 ? 2 : 3]; if (dump) difference[static_cast<size_t>(y) * t->width * 64u + x + i] |= static_cast<uint32_t>(std::min(255, d ? 60 + d * 8 : 0)) << (s * 8); }
                        if (off > static_cast<uint32_t>(tolerance))
                        {
                            ++wrong;
                            if (off > worst)
                            {
                                worst = off;
                                at[0] = x + i;
                                at[1] = y;
                                values[0] = c;
                                values[1] = h;
                            }
                        }
                    }
                }
        }
        char line[256];
        std::snprintf(line, sizeof(line), "  buffer %03x width %u %s: %u pages, %u of %u pixels differ, most at %d,%d: %08x here %08x\n", t->base, t->width * 64u, depth ? "depth" : sixteen ? "16 bit" : "32 bit", pages, wrong, seen, at[0], at[1], values[0], values[1]);
        text += line;
        if (!depth) for (int s = 0; s < 4; ++s) { std::snprintf(line, sizeof(line), "     %c same %u, by 1 %u, to 8 %u, more %u\n", "rgba"[s], histogram[s][0], histogram[s][1], histogram[s][2], histogram[s][3]); text += line; }
        if (dump && !depth) { char name[512]; std::snprintf(name, sizeof(name), "%s_%03x_diff.bmp", dump, t->base); if (std::FILE *f = std::fopen(name, "wb")) { const uint32_t w = t->width * 64u, hh = 448u; uint8_t header[54] = {'B', 'M'}; const auto put = [&](int o, uint32_t v) { std::memcpy(header + o, &v, 4); }; put(2, 54u + w * hh * 4u), put(10, 54u), put(14, 40u), put(18, w), put(22, static_cast<uint32_t>(-static_cast<int32_t>(hh))), put(26, 1u | (32u << 16u)); std::fwrite(header, 1, 54, f); for (uint32_t &c : difference) c = ((c & 0xFFu) << 16u) | (c & 0xFF00u) | ((c >> 16u) & 0xFFu) | 0xFF000000u; std::fwrite(difference.data(), 4, w * hh, f); std::fclose(f); } }
        if (dump && !depth && pages != 0u)
        {
            char name[512];
            std::snprintf(name, sizeof(name), "%s_%03x.bmp", dump, t->base);
            if (std::FILE *f = std::fopen(name, "wb"))
            {
                const uint32_t w = static_cast<uint32_t>(stride), h = 448u * static_cast<uint32_t>(scale), bytes = w * h * 4u;
                uint8_t header[54] = {'B', 'M'};
                const auto put = [&](int o, uint32_t v) { std::memcpy(header + o, &v, 4); };
                put(2, 54u + bytes), put(10, 54u), put(14, 40u), put(18, w), put(22, static_cast<uint32_t>(-static_cast<int32_t>(h))), put(26, 1u | (32u << 16u)), put(34, bytes);
                std::fwrite(header, 1, 54, f);
                std::vector<uint32_t> line2(w);
                for (uint32_t y = 0; y < h; ++y)
                {
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        const uint32_t c = pixels[static_cast<size_t>(y) * stride + x];
                        line2[x] = 0xFF000000u | ((c & 0xFFu) << 16u) | (c & 0xFF00u) | ((c >> 16u) & 0xFFu);
                    }
                    std::fwrite(line2.data(), 4, w, f);
                }
                std::fclose(f);
            }
        }
    }
    return text;
}
