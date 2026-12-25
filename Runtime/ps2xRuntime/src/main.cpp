#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif
#include "runtime/creature_options.h"
#include "lib/creature_start.h"
#include "runtime/ee_scheduler.h"

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    // In a race the game starts a picture every 1/30 s by the processor's clock, works on it for about 5 ms and
    // shows it at the next vertical blank. Two blanks last as long as a picture, so the work keeps ending at the
    // same place between two blanks, and chance decides where. When that is right at a blank, one picture just
    // misses it and the next one does not, and they stay on screen for three blanks and one instead of two each.
    // So the start of the pictures is moved, a little at a time, until the work ends shortly after a blank. That
    // leaves pictures that take longer the most time to reach the next one.
    namespace SteadyPictures
    {
        using Clock = std::chrono::steady_clock;
        using Milliseconds = std::chrono::duration<double, std::milli>;

        constexpr double kPicture = 1000.0 / 30.0;
        constexpr double kBlank = kPicture / 2.0;
        constexpr double kAfterBlank = 3.0;             // where the shortest work should end
        constexpr double kStart = 0.5;                  // the same for the start of pictures at 60
        constexpr double kMaxShift = 0.5;               // for one picture
        constexpr double kGameClockTick = 256.0 / 294912.0;

        PS2Runtime::RecompiledFunction g_update, g_waitForBlank, g_limiter;
        Clock::time_point g_started{};
        double g_shortestWork = kBlank;
        bool g_sixty = false;                           // what the limiter was last set to
        uint64_t g_shownAt = 0;                         // the blank from which on the last picture was shown

        // The main loop's first step. The limiter has just ended.
        void update(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_started = Clock::now();
            g_update(ram, ctx, runtime);
        }

        void waitForBlank(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const double work = Milliseconds(Clock::now() - g_started).count();
            g_shortestWork = std::min(work, g_shortestWork + 0.02);
            // At 60 a picture that comes a little after a blank would wait for the next one, and the picture before it
            // would stay twice as long. On the console it has to: changing pictures halfway down the screen tears them.
            // The window only ever takes whole pictures, at each blank. So one wait is enough for each blank.
            const uint64_t blank = runtime->eeScheduler().currentVSyncTick();
            if (g_sixty && ctx->pc == 0x00427F28u && GPR_U32(ctx, 31) == 0x00428B84u && blank > g_shownAt)
            {
                g_shownAt = blank;
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_shownAt = blank + 1u;
            g_waitForBlank(ram, ctx, runtime);
        }

        // $a0 points to the limiter's data: when the last picture ended at 0x0C, the pictures per second at 0x18,
        // how many such rates there are at 0x38 and whether the limiter is on at 0x3C.
        void limiter(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t data = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
            const double spent = Milliseconds(Clock::now() - g_started).count();
            if (data < PS2_RAM_SIZE - 0x40u && spent < kPicture - 1.0)
            {
                uint32_t lastEnd = 0;
                int32_t rates = 0, on = 0;
                float rate = 0.0f;
                std::memcpy(&lastEnd, ram + data + 0x0C, 4);
                std::memcpy(&rate, ram + data + 0x18, 4);
                std::memcpy(&rates, ram + data + 0x38, 4);
                std::memcpy(&on, ram + data + 0x3C, 4);
                g_sixty = on != 0 && rates > 0 && rate == 60.0f;
                if (on != 0 && rates > 0 && (rate == 30.0f || rate == 60.0f))
                {
                    // At 60 there is only one blank for each picture, so it starts right after one.
                    const double begin = Milliseconds(g_started - runtime->eeScheduler().lastVBlankTime()).count();
                    const double wanted = rate == 60.0f ? kStart : kAfterBlank - g_shortestWork;
                    const double shift = std::remainder(wanted - begin, kBlank);
                    lastEnd += static_cast<uint32_t>(std::lround(std::clamp(shift, -kMaxShift, kMaxShift) / kGameClockTick));
                    std::memcpy(ram + data + 0x0C, &lastEnd, 4);
                }
            }
            g_limiter(ram, ctx, runtime);
        }

        void install()
        {
            // replaceFunction is for host functions. Those return in another way than translated ones, which can
            // be interrupted and entered again.
            const auto wrap = [](uint32_t address, PS2Runtime::RecompiledFunction with)
            { return std::exchange(g_ps2RecompiledFunctionTable[(address - g_ps2RecompiledFunctionTableBase) >> 2], with); };
            g_update = wrap(0x003A8888u, update);
            g_waitForBlank = wrap(0x00427F28u, waitForBlank);
            g_limiter = wrap(0x003B1A30u, limiter);
        }
    }

    // The settings for the camera's shape and for the pictures per second.
    namespace Picture
    {
        PS2Runtime::RecompiledFunction g_setAngles, g_show, g_draw30, g_draw60, g_drawPage, g_drawPoints, g_copyMatrix, g_toScreen;

        // A picture is a scene if the camera was set for it and something was drawn with it. The camera already runs
        // while a loading picture is still up, but then everything is flat. Scenes are shown wide, the rest 4:3.
        bool g_camera = false, g_solid = false;             // for the picture being drawn
        bool g_sceneSent = false, g_scene = false;          // for the one sent last and for the one on the screen

        // Writing, displays, menus and overlays are drawn flat, with places counted from the middle of the picture: 320
        // to each side. All of it goes through sub_0042B680, and the matrix for it is at 0x5CB670.
        constexpr uint32_t kFlatMatrix = 0x005CB670u;
        constexpr uint32_t kPacketMatrix = 0x005CADC0u;     // the copy that is sent with a drawing
        constexpr float kHalfWidth = 320.0f;

        uint32_t g_page = 0, g_pageCaller = 0, g_pageStack = 0;
        uint32_t g_points = 0, g_pointCount = 0;

        // How much narrower flat drawings have to be in the picture being drawn: 1 for a picture that is shown 4:3. The
        // game draws the world first, so by then it is known whether this is a scene.
        float narrow()
        {
            const float wideness = creature_options::wideness.load(std::memory_order_relaxed);
            return g_camera && g_solid && wideness > 1.0f ? 1.0f / wideness : 1.0f;
        }

        // Sets how far the camera sees: $f12 from side to side and $f13 from top to bottom, both as angles. What is
        // drawn and what is left out because nobody can see it follow from them. Only the two calls for the camera
        // that shows the scene count; others draw shadows and the like into textures.
        void setAngles(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t from = GPR_U32(ctx, 31);
            if (ctx->pc == 0x0041A408u && (from == 0x003BCEA8u || from == 0x003BD810u))
            {
                g_camera = true;
                const float wideness = creature_options::wideness.load(std::memory_order_relaxed);
                if (wideness > 1.0f && ctx->f[12] > 0.0f && ctx->f[12] < 3.0f && ctx->f[13] != 0.0f)
                    ctx->f[12] = 2.0f * std::atan(std::tan(ctx->f[12] / 2.0f) * wideness);
            }
            g_setAngles(ram, ctx, runtime);
        }

        // A page is a display or a menu with its items. This routine can be interrupted anywhere and is then entered
        // again where it was, so it is hooked at every address.
        void drawPage(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x003E3CD0u)
            {
                g_page = GPR_U32(ctx, 4);
                g_pageCaller = GPR_U32(ctx, 31);
                g_pageStack = GPR_U32(ctx, 29);
            }
            g_drawPage(ram, ctx, runtime);
            if (ctx->pc == g_pageCaller && GPR_U32(ctx, 29) == g_pageStack)
                g_page = 0;
        }

        // $a1 points to the points, 48 bytes each, and $a2 is how many there are.
        void drawPoints(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x0042B680u)
            {
                g_points = GPR_U32(ctx, 5);
                g_pointCount = GPR_U32(ctx, 6);
            }
            g_drawPoints(ram, ctx, runtime);
        }

        // How far a page moves to the side when it gets narrower: displays at the left or right edge stay there, the
        // rest gathers around the middle.
        float shift(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t page, float scale)
        {
            // The first item carries the others, which form a ring with it. Each has its matrix at 0xB0. If the first
            // one was left in the middle and carries a single item, that one was put in place instead.
            const uint32_t first = page != 0 ? READ32(page + 0x254u) : 0u;
            if (first == 0)
                return 0.0f;
            float x = std::bit_cast<float>(READ32(first + 0xE0u));
            if (x == 0.0f)
            {
                uint32_t only = 0, count = 0;
                for (uint32_t item = READ32(first + 0x164u); item != 0 && item != first && count < 2; item = READ32(item + 0x164u))
                    if (READ32(item + 0x168u) == first)
                        only = item, ++count;
                if (count == 1)
                    x = std::bit_cast<float>(READ32(only + 0xE0u));
            }
            // The counters of the bonus games share a strip around the middle. The last one is 175 away from it, while
            // the counters at the edges begin at 209.
            const bool counter = READ32(page + 0xA8u) == 0x00543DF8u;
            const float from = counter ? 180.0f : 60.0f, to = counter ? 200.0f : 160.0f;
            return std::copysign(std::clamp((std::fabs(x) - from) / (to - from), 0.0f, 1.0f), x) * kHalfWidth * (1.0f - scale);
        }

        // Makes the drawings of a page narrower by as much as the picture is wider than 4:3, so that they keep their
        // shape. What reaches from one side of the picture to the other stays as it is, and so do drawings without a
        // page: they are effects over the whole picture.
        void keepShape(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const float scale = narrow();
            if (scale == 1.0f || g_page == 0)
                return;
            float matrix[16];
            std::memcpy(matrix, rdram + kPacketMatrix, sizeof(matrix));
            float left = kHalfWidth, right = -kHalfWidth;
            for (uint32_t i = 0, point = g_points + 0x10u; i < g_pointCount; ++i, point += 0x30u)
            {
                const float x = std::bit_cast<float>(READ32(point)), y = std::bit_cast<float>(READ32(point + 4u)),
                            z = std::bit_cast<float>(READ32(point + 8u));
                const float place = matrix[0] * x + matrix[4] * y + matrix[8] * z + matrix[12] - 2048.0f;
                left = std::min(left, place);
                right = std::max(right, place);
            }
            if (left <= -kHalfWidth + 1.0f && right >= kHalfWidth - 1.0f)
                return;
            const float move = 2048.0f * (1.0f - scale) + shift(rdram, ctx, runtime, g_page, scale);
            for (size_t row = 0; row < 16; row += 4)
                matrix[row] = matrix[row] * scale + matrix[row + 3] * move;
            std::memcpy(rdram + kPacketMatrix, matrix, sizeof(matrix));
        }

        // Works out where places in the world are in the picture, counted from its middle, and writes them to $a0. SB 6_1
        // and SB 6_2 let texts rise from such a place. $s0 is the text, and its page, which gets narrower, is at 0x174.
        void toScreen(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t place = GPR_U32(ctx, 4), from = GPR_U32(ctx, 31);
            const bool text = ctx->pc == 0x004381E8u && from == 0x00280BB4u;
            g_toScreen(ram, ctx, runtime);
            const float wideness = creature_options::wideness.load(std::memory_order_relaxed);
            if (!text || ctx->pc != from || wideness <= 1.0f)
                return;
            uint8_t *const rdram = ram;
            const float scale = 1.0f / wideness;
            const float move = shift(ram, ctx, runtime, READ32(GPR_U32(ctx, 16) + 0x174u), scale);
            WRITE32(place, std::bit_cast<uint32_t>((std::bit_cast<float>(READ32(place)) - move) / scale));
        }

        // Copies the matrix at $a0 for the next drawing.
        void copyMatrix(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t from = GPR_U32(ctx, 4);
            g_copyMatrix(ram, ctx, runtime);
            if (from == kFlatMatrix)
                keepShape(ram, ctx, runtime);
            else
                g_solid = true;
        }

        // The last step of the main loop, and of the film player: it waits for the next blank, shows the picture sent
        // before and sends the new one.
        void show(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x00428AE8u)
            {
                const uint64_t blank = runtime->eeScheduler().currentVSyncTick() + 1u;
                const bool scene = std::exchange(g_sceneSent, g_camera && g_solid);
                g_camera = g_solid = false;
                if (scene && !std::exchange(g_scene, true))
                {
                    creature_options::sceneFrom.store(blank, std::memory_order_relaxed);
                    creature_options::sceneUntil.store(UINT64_MAX, std::memory_order_release);
                }
                else if (!scene && std::exchange(g_scene, false))
                    creature_options::sceneUntil.store(blank, std::memory_order_release);
            }
            g_show(ram, ctx, runtime);
        }

        // Every level says whether it is drawn 30 or 60 times a second, and the main loop calls one of these.
        void draw30(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x0030F9F0u && creature_options::sixty.load(std::memory_order_relaxed))
            {
                ctx->pc = 0x0030FA38u;
                g_draw60(ram, ctx, runtime);
                return;
            }
            g_draw30(ram, ctx, runtime);
        }

        void install()
        {
            const auto entry = [](uint32_t address) -> PS2Runtime::RecompiledFunction &
            { return g_ps2RecompiledFunctionTable[(address - g_ps2RecompiledFunctionTableBase) >> 2]; };
            g_setAngles = std::exchange(entry(0x0041A408u), setAngles);
            g_show = std::exchange(entry(0x00428AE8u), show);
            g_draw30 = std::exchange(entry(0x0030F9F0u), draw30);
            g_draw60 = entry(0x0030FA38u);
            g_drawPoints = std::exchange(entry(0x0042B680u), drawPoints);
            g_copyMatrix = std::exchange(entry(0x00429AA0u), copyMatrix);
            g_toScreen = std::exchange(entry(0x004381E8u), toScreen);
            g_drawPage = entry(0x003E3CD0u);
            for (uint32_t address = 0x003E3CD0u; address < 0x003E3F38u; address += 4u)
                entry(address) = drawPage;
        }
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        return creature_start::findGame();
#endif
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    creature_start::openLog();
    setupTerminateLogger();

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            creature_start::tell("The game could not open its window. The graphics driver may be too old.");
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            creature_start::tell("The game's program could not be read: " + filePathStr);
            return 1;
        }

        // US 1.01 only. Route the game's SIF RPC client to the runtime IOP bridge.
        if (elfName != "SLUS_213.91") return 1;
        // A call to an address without a translated function is logged and left out. Waiting there would freeze the game.
        // Functions that only pointers lead to belong into entry_points of Creature.toml.
        runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::SkipCallDebug);
        runtime.replaceFunction(0x004EA778u, ps2_stubs::sceSifInitRpc);
        runtime.replaceFunction(0x004EAD60u, ps2_stubs::sceSifBindRpc);
        // An RPC can suspend the EE and invoke an asynchronous callback.
        // Save the caller's continuation before the scheduler snapshots it.
        runtime.replaceFunction(0x004EAF30u, [](uint8_t* ram, R5900Context* ctx, PS2Runtime* rt) {
            ctx->pc = GPR_U32(ctx,31);
            ps2_syscalls::sceSifCallRpc(ram,ctx,rt);
        });
        runtime.replaceFunction(0x004E80C8u, ps2_stubs::sceCdInit);
        runtime.replaceFunction(0x004E87A8u, ps2_stubs::sceCdGetDiskType);
        runtime.replaceFunction(0x004E8840u, ps2_stubs::sceCdMmode);
        runtime.replaceFunction(0x004E8910u, ps2_stubs::sceCdReadClock);
        runtime.replaceFunction(0x004E83A8u, ps2_stubs::sceCdDiskReady);
        runtime.replaceFunction(0x004E85A0u, ps2_stubs::sceCdDiskReady);
        runtime.replaceFunction(0x004ECF30u, ps2_stubs::sceSifResetIop);
        runtime.replaceFunction(0x004ED070u, ps2_stubs::sceSifSyncIop);
        runtime.replaceFunction(0x004ED0A8u, ps2_stubs::sceSifRebootIop);
        // Redirect the EE debug terminal write to the host console.
        runtime.replaceFunction(0x004EDEC8u, [](uint8_t* ram, R5900Context* ctx, PS2Runtime*) {
            uint32_t ptr = GPR_U32(ctx,4) & 0x1fffffffu;
            uint32_t size = GPR_U32(ctx,5);
            if (ptr >= 0x2000000u || size > 0x2000000u - ptr) {
                SET_GPR_S32(ctx,2,-1);
                return;
            }
            std::fwrite(ram+ptr,1,size,stderr);
            SET_GPR_U32(ctx,2,size);
        });
        runtime.replaceFunction(0x004ECEE8u, ps2_stubs::sceSifLoadModule);
        runtime.replaceFunction(0x004EC980u, ps2_stubs::sceSifInitIopHeap);
        runtime.replaceFunction(0x004ECA08u, ps2_stubs::sceSifAllocIopHeap);
        runtime.replaceFunction(0x004ECA78u, ps2_stubs::sceSifFreeIopHeap);
        runtime.replaceFunction(0x004EBDC0u, ps2_stubs::sceOpen);
        runtime.replaceFunction(0x004EC048u, ps2_stubs::sceClose);
        runtime.replaceFunction(0x004EC1C8u, ps2_stubs::sceLseek);
        runtime.replaceFunction(0x004EC400u, ps2_stubs::sceRead);
        runtime.replaceFunction(0x004EC660u, ps2_stubs::sceWrite);
        runtime.replaceFunction(0x004EB160u, ps2_stubs::sceSifSetRpcQueue);
        runtime.replaceFunction(0x004EB1F8u, ps2_stubs::sceSifRegisterRpc);
        runtime.replaceFunction(0x004EB120u, ps2_stubs::sceSifCheckStatRpc);
        runtime.replaceFunction(0x004F1508u, ps2_stubs::scePadInit);
        runtime.replaceFunction(0x004F16E8u, ps2_stubs::scePadPortOpen);
        runtime.replaceFunction(0x004F1930u, ps2_stubs::scePadRead);
        runtime.replaceFunction(0x004F1A98u, ps2_stubs::scePadGetState);
        runtime.replaceFunction(0x004F1B18u, ps2_stubs::scePadSetReqState);
        runtime.replaceFunction(0x004F1B80u, ps2_stubs::scePadGetReqState);
        runtime.replaceFunction(0x004F1BD8u, ps2_stubs::scePadInfoAct);
        runtime.replaceFunction(0x004F1D00u, ps2_stubs::scePadInfoMode);
        runtime.replaceFunction(0x004F1E38u, ps2_stubs::scePadSetMainMode);
        runtime.replaceFunction(0x004F1EF0u, ps2_stubs::scePadSetActDirect);
        runtime.replaceFunction(0x004F1FB0u, ps2_stubs::scePadSetActAlign);
        runtime.replaceFunction(0x004F2088u, ps2_stubs::scePadGetButtonMask);
        runtime.replaceFunction(0x004F2140u, ps2_stubs::scePadSetButtonInfo);
        runtime.replaceFunction(0x004F21F0u, ps2_stubs::scePadInfoPressMode);
        runtime.replaceFunction(0x004F2250u, ps2_stubs::scePadEnterPressMode);
        runtime.replaceFunction(0x004F22C0u, ps2_stubs::scePadGetModVersion);
        SteadyPictures::install();
        Picture::install();
        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
        creature_start::tell(std::string(dynamic_cast<const std::bad_alloc *>(&e) ? "Windows has no memory left for the game. Close other programs and try again." : e.what()));
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}












