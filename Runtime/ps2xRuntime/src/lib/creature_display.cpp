#include "runtime/creature_display.h"
#include "creature_menu.h"
#include "creature_pace.h"
#include "creature_rumble.h"
#include "creature_settings.h"
#include "gs/gs_hires.h"
#include "raylib.h"
#include "rlgl.h"
#include "runtime/creature_input.h"
#include "runtime/creature_options.h"
#include "runtime/gs/gs_cpu_backend.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#define GLFW_INCLUDE_NONE
#include "external/glfw/include/GLFW/glfw3.h"

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall SetThreadExecutionState(unsigned long); // windows.h clashes with raylib.h
#endif

namespace
{
    using Clock = std::chrono::steady_clock;

    constexpr int kLines = 448, kColumns = 640; // the console's picture, which a television shows as 4:3
    constexpr int kFinest = CreatureSettings::kFinest;
    constexpr double kShape = 4.0 / 3.0, kWidest = 64.0 / 27.0; // 21:9, as such monitors are called

    // Brings the picture to the size of the window. A finer one is averaged down, which also smooths its
    // edges, and that in linear light, as an eye would; a coarser one gets smooth transitions.
    constexpr const char *kFilter = R"(#version 330
in vec2 fragTexCoord;
out vec4 finalColor;
uniform sampler2D texture0;
uniform vec4 area;  // the part of the texture to show, in its pixels: left, top, width, height
uniform vec2 ratio; // its pixels per pixel of the window
uniform vec4 curve; // the filter's form (two numbers) and width, and how much stronger details get; 0.1, 0.45, 1, 0 is neutral
uniform vec4 tone;  // exponent for the brightness, contrast, colour, television lines

float cubic(float d) // Mitchell and Netravali's filter
{
    float B = curve.x, C = curve.y;
    d = abs(d);
    if (d < 1.0)
        return ((12.0 - 9.0 * B - 6.0 * C) * d * d * d + (-18.0 + 12.0 * B + 6.0 * C) * d * d + 6.0 - 2.0 * B) / 6.0;
    if (d < 2.0)
        return ((-B - 6.0 * C) * d * d * d + (6.0 * B + 30.0 * C) * d * d - (12.0 * B + 48.0 * C) * d + 8.0 * B + 24.0 * C) / 6.0;
    return 0.0;
}

void main()
{
    vec2 wide = max(ratio, vec2(1.0)) * curve.z;
    ivec2 stride = curve.z > 1.0 ? max(ivec2(wide * 0.5), ivec2(1)) : ivec2(1); // a wide one gets along with fewer points
    vec2 at = fragTexCoord * area.zw - 0.5;
    ivec2 first = ivec2(ceil(at - 2.0 * wide)), last = ivec2(floor(at + 2.0 * wide));
    ivec2 end = ivec2(area.zw) - 1, corner = ivec2(area.xy);
    vec3 sum = vec3(0.0), around = vec3(0.0);
    float total = 0.0, circle = 0.0;
    for (int y = first.y; y <= last.y; y += stride.y)
    {
        float dy = (float(y) - at.y) / wide.y, wy = cubic(dy);
        for (int x = first.x; x <= last.x; x += stride.x)
        {
            float dx = (float(x) - at.x) / wide.x, w = wy * cubic(dx), v = (2.0 - abs(dx)) * (2.0 - abs(dy));
            vec3 c = texelFetch(texture0, corner + clamp(ivec2(x, y), ivec2(0), end), 0).rgb;
            sum += w * c * c;
            total += w;
            around += v * c * c;
            circle += v;
        }
    }
    vec3 c = sqrt(clamp(sum / total, 0.0, 1.0));
    if (curve.w > 0.0) // what is different from its surroundings becomes more so
        c = clamp(c + curve.w * (c - sqrt(around / circle)), 0.0, 1.0);
    if (tone.xyz != vec3(1.0))
    {
        c = (pow(c, vec3(tone.x)) - 0.5) * tone.y + 0.5;
        c = clamp(mix(vec3(dot(c, vec3(0.299, 0.587, 0.114))), c, tone.z), 0.0, 1.0);
    }
    if (tone.w > 0.0) // one dark line for every two of the picture's, and the rest a little brighter for it
        c *= (1.0 - tone.w * (0.5 + 0.5 * cos(6.2831853 * 224.0 * fragTexCoord.y))) / (1.0 - 0.35 * tone.w);
    finalColor = vec4(min(c, 1.0), 1.0);
}
)";

}

struct CreatureDisplay::Impl
{
    bool quiet = false;
    std::string file;
    CreatureSettings settings, saved;
    CreatureMenu menu;
    Game game;
    GLFWwindow *window = nullptr;
    GSCpuBackend *pictures = nullptr;
    std::unique_ptr<GSHiRes> hires;
    Shader filter{};
    int areaAt = -1, ratioAt = -1, curveAt = -1, toneAt = -1;

    GSHiRes::Picture picture;
    uint64_t shown = 0;
    Clock::time_point lateSince{};
    bool late = false;
    CreaturePace pace;
    uint64_t fetched = 0, paced = 0; // the picture being drawn and the last one that was shown in time

    int finest = kFinest; // what the graphics card has proved to be too slow for is out
    int height = 0;       // the picture's in the window
    Clock::time_point heightSince{};
    int lastWidth = 0, lastHeight = 0;
    bool full = false, redraw = true, screenshot = false;
    bool scene = false; // the picture in the window is one of the game's camera
    std::string notice;
    Clock::time_point noticeUntil{}, pointerUntil{};
    Vector2 pointer{};
    bool pointerHidden = false;

    bool still = false, silent = false; // what the game was told last
    // After a change that only a new picture can show, the game goes on behind the menu until there is one.
    bool previewing = false;
    uint64_t newest = 0, previewFrom = 0;
    Clock::time_point previewUntil{};

    bool startDown = false, startUsed = false;
    Clock::time_point startSince{};
    Clock::time_point quitUntil{}, resetUntil{}; // so long a second press does it

    float volume = 1.0f; // as the sound device has it
    std::string speed;
    uint64_t speedBlanks = 0, speedPictures = 0;
    Clock::time_point speedSince{};

    // ---- the settings ----
    void load()
    {
        const char *other = std::getenv("CREATURE_SETTINGS"); // for tests
        file = other ? other : std::string(GetApplicationDirectory()) + "Creature.ini";
        settings.load(file);
        saved = settings;
        applyControls();
    }
    void save()
    {
        if (quiet && !std::getenv("CREATURE_SETTINGS"))
            return;
        if (!(settings == saved) && settings.save(file))
            saved = settings;
    }
    void applyControls()
    {
        creature_input::setBindings(settings.bindings);
        creature_input::setDeadZone(static_cast<float>(settings.deadZone) / 100.0f);
    }

    // ---- the window ----
    void place()
    {
        int monitors = 0;
        GLFWmonitor **list = glfwGetMonitors(&monitors);
        // A remembered place counts only while there is a monitor there.
        bool visible = false;
        for (int i = 0; i < monitors && settings.placed; ++i)
        {
            int x, y, w, h;
            glfwGetMonitorWorkarea(list[i], &x, &y, &w, &h);
            const int inside = std::min(settings.x + settings.width, x + w) - std::max(settings.x, x);
            visible |= inside >= 100 && settings.y >= y + 8 && settings.y < y + h - 60; // with the title bar above it
        }
        const bool sized = settings.width >= 320 && settings.height >= 224;
        if (!sized || !visible)
        {
            int x = 0, y = 0, w = 1280, h = 960;
            if (GLFWmonitor *monitor = glfwGetPrimaryMonitor())
                glfwGetMonitorWorkarea(monitor, &x, &y, &w, &h);
            if (!sized)
            {
                settings.height = std::max(kLines, std::min(h * 8 / 10, w * 8 / 10 * 3 / 4)) / 3 * 3;
                settings.width = settings.height / 3 * 4;
            }
            settings.x = x + (w - settings.width) / 2;
            settings.y = y + (h - settings.height) / 2;
        }
        glfwSetWindowSize(window, settings.width, settings.height);
        glfwSetWindowPos(window, settings.x, settings.y);
    }
    GLFWmonitor *monitorHere() const
    {
        int count = 0, x, y, w, h, best = 0;
        GLFWmonitor **list = glfwGetMonitors(&count), *found = glfwGetPrimaryMonitor();
        glfwGetWindowPos(window, &x, &y);
        glfwGetWindowSize(window, &w, &h);
        for (int i = 0; i < count; ++i)
        {
            int mx, my;
            glfwGetMonitorPos(list[i], &mx, &my);
            const GLFWvidmode *mode = glfwGetVideoMode(list[i]);
            if (!mode)
                continue;
            const int across = std::min(x + w, mx + mode->width) - std::max(x, mx), down = std::min(y + h, my + mode->height) - std::max(y, my);
            if (across > 0 && down > 0 && across * down > best)
                best = across * down, found = list[i];
        }
        return found;
    }
    // Full screen is a window without a frame that covers the monitor: the desktop keeps its resolution and
    // Alt+Tab works as usual.
    void setFull(bool on)
    {
        if (on == full)
            return;
        if (on)
        {
            GLFWmonitor *monitor = monitorHere();
            const GLFWvidmode *mode = monitor ? glfwGetVideoMode(monitor) : nullptr;
            if (!mode)
                return;
            remember();
            int x, y;
            glfwGetMonitorPos(monitor, &x, &y);
            if (glfwGetWindowAttrib(window, GLFW_MAXIMIZED))
                glfwRestoreWindow(window);
            glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_FALSE);
            glfwSetWindowPos(window, x, y);
            glfwSetWindowSize(window, mode->width, mode->height);
        }
        else
        {
            glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_TRUE);
            place();
        }
        full = on;
        settings.fullscreen = on ? 1 : 0;
        applyVsync();
#if defined(_WIN32)
        // Whoever plays with a gamepad touches neither mouse nor keyboard, and the monitor would go dark.
        constexpr unsigned long kContinuous = 0x80000000u, kDisplayRequired = 2u;
        SetThreadExecutionState(full ? kContinuous | kDisplayRequired : kContinuous);
#endif
        redraw = true;
    }
    // In a window Windows itself keeps pictures whole.
    void applyVsync() { glfwSwapInterval(full && settings.vsync ? 1 : 0); }
    void remember()
    {
        if (full || glfwGetWindowAttrib(window, GLFW_ICONIFIED) || glfwGetWindowAttrib(window, GLFW_MAXIMIZED))
            return;
        glfwGetWindowSize(window, &settings.width, &settings.height);
        glfwGetWindowPos(window, &settings.x, &settings.y);
        settings.placed = 1;
    }
    // A window that has the shape of the one picture takes the shape of the other.
    void reshape()
    {
        if (glfwGetWindowAttrib(window, GLFW_MAXIMIZED))
            return;
        remember();
        constexpr double kWide = 16.0 / 9.0;
        const double shape = static_cast<double>(settings.width) / std::max(1, settings.height);
        if (settings.wide ? shape > 1.6 : std::abs(shape - kWide) > 0.05)
            return;
        const double next = settings.wide ? kWide : kShape;
        int x = 0, y = 0, w = 1 << 20, h = 1 << 20;
        if (GLFWmonitor *monitor = monitorHere())
            glfwGetMonitorWorkarea(monitor, &x, &y, &w, &h);
        const int middle = settings.x + settings.width / 2;
        settings.width = std::min(static_cast<int>(std::lround(settings.height * next)), w);
        settings.height = static_cast<int>(std::lround(settings.width / next));
        settings.x = std::clamp(middle - settings.width / 2, x, x + w - settings.width);
        if (full)
            return;
        glfwSetWindowSize(window, settings.width, settings.height);
        glfwSetWindowPos(window, settings.x, settings.y);
    }
    // Picture `number` is shown from now on. If it is not what the game's camera sees it is a film or a page, which is 4:3.
    void showing(uint64_t number)
    {
        const uint64_t blank = creature_options::blankOfPicture[number % creature_options::blankOfPicture.size()].load(std::memory_order_relaxed);
        scene = blank < creature_options::sceneUntil.load(std::memory_order_acquire) && blank >= creature_options::sceneFrom.load(std::memory_order_relaxed);
    }
    double windowShape() const { return std::clamp(static_cast<double>(GetScreenWidth()) / std::max(1, GetScreenHeight()), kShape, kWidest); }
    Rectangle pictureArea()
    {
        const int w = GetScreenWidth(), h = GetScreenHeight();
        if (settings.wide && scene)
        {
            const double shape = windowShape();
            const int height = std::min(h, static_cast<int>(std::lround(w / shape))), width = std::min(w, static_cast<int>(std::lround(h * shape)));
            return {static_cast<float>((w - width) / 2), static_cast<float>((h - height) / 2), static_cast<float>(width), static_cast<float>(height)};
        }
        const int height = std::min(h, w * 3 / 4), width = std::min(w, height * 4 / 3 + (height * 4 % 3 != 0));
        return {static_cast<float>((w - width) / 2), static_cast<float>((h - height) / 2), static_cast<float>(width), static_cast<float>(height)};
    }

    // ---- the resolution ----
    int resolution() const
    {
        if (settings.resolution)
            return std::min(settings.resolution, finest);
        // Half again as fine as the window shows, for smooth edges.
        return std::min(std::max(static_cast<int>(std::ceil(static_cast<double>(height) / kLines * 1.5 - 0.05)), 2), finest);
    }
    void applyResolution()
    {
        if (!hires || !height)
            return;
        const int next = resolution() > 1 ? resolution() : 0;
        if (next != hires->wantedScale())
            hires->setScale(next);
    }
    std::string describe() const
    {
        const int n = resolution();
        char text[160];
        if (!hires || hires->failed())
            return "Resolution: 640 x 448 (this graphics card or its driver allows no more)";
        std::snprintf(text, sizeof(text), "Resolution: %s%d x %d%s", settings.resolution ? "" : "automatic, ", kColumns * n, kLines * n, n == 1 ? " (as on the PlayStation 2)" : "");
        return text;
    }
    void say(std::string text, int milliseconds = 2500)
    {
        notice = std::move(text);
        noticeUntil = Clock::now() + std::chrono::milliseconds(milliseconds);
        redraw = true;
    }

    void changeResolution(int by)
    {
        constexpr int steps[] = {0, 1, 2, 3, 4, 5, 6, 8}, count = static_cast<int>(std::size(steps));
        int at = 0;
        while (at < count - 1 && steps[at] != settings.resolution)
            ++at;
        settings.resolution = steps[(at + count + by) % count];
        finest = kFinest; // the player may try again
        applyResolution();
        preview();
    }
    void toggleFull()
    {
        setFull(!full);
        save();
    }

    // ---- the menu ----
    void preview()
    {
        previewing = menu.isOpen();
        previewFrom = newest;
        previewUntil = Clock::now() + std::chrono::milliseconds(900);
    }
    // Picture `number` is about to be shown, `width` wide.
    void previewed(uint64_t number, int width)
    {
        const int scale = hires ? std::max(1, hires->wantedScale()) : 1;
        // Three pictures of a level, so that the one shown is new from the start.
        if (number >= previewFrom + 6 && width == kColumns * scale)
            previewing = false;
    }
    bool behind() const { return !quiet && glfwGetWindowAttrib(window, GLFW_FOCUSED) == 0; }
    void updateStill()
    {
        if (previewing && Clock::now() > previewUntil)
            previewing = false;
        const bool pause = menu.isOpen() || (settings.pauseBehind && behind()), wait = pause && !previewing;
        if (pause != silent)
        {
            silent = pause;
            if (game.silence)
                game.silence(pause);
            redraw = true;
        }
        if (wait != still)
        {
            still = wait;
            if (game.standStill)
                game.standStill(wait);
        }
    }
    void openMenu()
    {
        if (menu.isOpen())
            return;
        settings.menuSeen = 1;
        notice.clear();
        startUsed = true;
        quitUntil = resetUntil = {};
        menu.open();
        creature_input::setMenuOpen(true);
    }
    void closeMenu()
    {
        menu.close();
        creature_input::setMenuOpen(false);
        redraw = true;
        save();
    }
    // A short press of Start is the game's, a long one opens the menu. Which of the two it is shows when it has
    // lasted long enough or is over, so the game gets it only then.
    void startButton()
    {
        const auto now = Clock::now();
        const bool down = creature_input::startHeld();
        if (down && !startDown)
        {
            startSince = now;
            startUsed = menu.isOpen();
        }
        if (down && !startUsed && now - startSince > std::chrono::milliseconds(600))
            openMenu();
        if (!down && startDown && !startUsed)
            creature_input::startTapped();
        startDown = down;
    }
    void keys()
    {
        const bool alt = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
        if (IsKeyPressed(KEY_F11) || (alt && IsKeyPressed(KEY_ENTER)))
            toggleFull();
        if (IsKeyPressed(KEY_F10))
        {
            changeResolution(IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT) ? -1 : 1);
            save();
            if (!menu.isOpen())
                say(describe());
        }
        if (IsKeyPressed(KEY_F12))
            screenshot = redraw = true;
        startButton();
        if (IsKeyPressed(KEY_F1))
            menu.isOpen() ? closeMenu() : openMenu();
        else if (menu.isOpen())
        {
            if (!menu.work())
                closeMenu();
        }
        else if (IsKeyPressed(KEY_ESCAPE))
        {
            if (full)
                toggleFull();
            else
                glfwSetWindowShouldClose(window, GLFW_TRUE);
        }
    }

    using Line = CreatureMenu::Line;
    Line onOff(std::string name, std::string help, int CreatureSettings::*value, std::function<void()> apply = {})
    {
        Line line;
        line.name = std::move(name);
        line.help = std::move(help);
        line.value = [this, value] { return std::string(settings.*value ? "On" : "Off"); };
        line.change = [this, value, apply = std::move(apply)](int)
        {
            settings.*value = settings.*value ? 0 : 1;
            if (apply)
                apply();
        };
        return line;
    }
    Line bar(std::string name, std::string help, int CreatureSettings::*value, int low, int high, int step, const char *unit, std::function<void()> apply = {})
    {
        Line line;
        line.name = std::move(name);
        line.help = std::move(help);
        line.value = [this, value, unit] { return std::to_string(settings.*value) + unit; };
        const auto set = [this, value, low, high, apply = std::move(apply)](int next)
        {
            settings.*value = std::clamp(next, low, high);
            if (apply)
                apply();
        };
        line.change = [this, value, step, set](int by) { set(settings.*value + by * step); };
        line.part = [this, value, low, high] { return static_cast<float>(settings.*value - low) / static_cast<float>(high - low); };
        line.setPart = [low, high, step, set](float part) { set(low + static_cast<int>(std::lround(part * static_cast<float>(high - low) / static_cast<float>(step))) * step); };
        return line;
    }
    // Something that cannot be taken back, so it asks once more.
    Line twice(std::string name, std::string help, Clock::time_point Impl::*until, std::function<void()> act)
    {
        Line line;
        line.name = std::move(name);
        line.help = std::move(help);
        line.value = [this, until] { return std::string(Clock::now() < this->*until ? "Press again to do it" : ""); };
        line.press = [this, until, act = std::move(act)]
        {
            const bool sure = Clock::now() < this->*until;
            this->*until = sure ? Clock::time_point{} : Clock::now() + std::chrono::seconds(4);
            if (sure)
                act();
        };
        return line;
    }
    CreatureMenu::Page picturePage()
    {
        CreatureMenu::Page page{"Picture", {}};
        Line line;
        line.name = "Resolution";
        line.help = "How finely the game is drawn. Automatic fits the window and smooths the edges; the first step is the PlayStation 2's own picture. F10 changes it as well.";
        line.value = [this]
        {
            const int n = hires && !hires->failed() ? resolution() : 1;
            const std::string size = std::to_string(kColumns * n) + " \xC3\x97 " + std::to_string(kLines * n);
            return settings.resolution ? size : "Automatic, " + size;
        };
        line.change = [this](int by) { changeResolution(by); };
        line.usable = [this] { return hires && !hires->failed(); };
        page.lines.push_back(std::move(line));

        line = {};
        line.name = "Full screen";
        line.help = "The picture fills the monitor. F11 and Alt+Enter do the same.";
        line.value = [this] { return std::string(full ? "On" : "Off"); };
        line.change = [this](int) { setFull(!full); };
        page.lines.push_back(std::move(line));

        line = onOff("Wide picture", "Off is 4:3, as on the console. On fills a wide monitor or window and shows more to the left and right. Writing and displays keep their shape; films stay 4:3.", &CreatureSettings::wide,
                     [this]
                     {
                         reshape();
                         updateShape();
                         preview();
                     });
        line.value = [this] { return std::string(settings.wide ? "On, 16:9 and wider" : "Off, 4:3"); };
        page.lines.push_back(std::move(line));

        line = onOff("Pictures per second", "The PlayStation 2 draws levels 30 times per second and the game's menus 60 times. 60 makes everything move more smoothly and needs about twice the computing power.", &CreatureSettings::sixty,
                     [this] { creature_options::sixty.store(settings.sixty != 0, std::memory_order_relaxed); });
        line.value = [this] { return std::string(settings.sixty ? "60" : "30, as on the console"); };
        page.lines.push_back(std::move(line));

        page.lines.push_back(bar("Sharpness", "From soft, like an old television, to very sharp.", &CreatureSettings::sharpness, -5, 5, 1, ""));
        page.lines.push_back(bar("Brightness", "Lightens or darkens the picture; black and white stay as they are.", &CreatureSettings::brightness, 50, 150, 5, " %"));
        page.lines.push_back(bar("Contrast", "The difference between light and dark.", &CreatureSettings::contrast, 50, 150, 5, " %"));
        page.lines.push_back(bar("Colour", "From black and white to very colourful.", &CreatureSettings::colour, 0, 200, 10, " %"));

        line = {};
        line.name = "Television lines";
        line.help = "Dark lines across the picture, as on a television of that time. They need a window that is at least 700 pixels high.";
        line.value = [this] { constexpr const char *names[] = {"Off", "Light", "Medium", "Strong"}; return std::string(names[settings.lines]); };
        line.change = [this](int by) { settings.lines = (settings.lines + 4 + by) % 4; };
        page.lines.push_back(std::move(line));

        line = onOff("Wait for the monitor", "Shows only whole pictures (vertical sync). Only full screen needs it; in a window Windows takes care of that.", &CreatureSettings::vsync, [this] { applyVsync(); });
        line.usable = [this] { return full; };
        page.lines.push_back(std::move(line));
        return page;
    }
    CreatureMenu::Page controlsPage()
    {
        CreatureMenu::Page page{"Controls", {}};
        page.lines.push_back(onOff("Vibration", "The motors of an Xbox controller run whenever the game wants them to.", &CreatureSettings::vibration));
        page.lines.push_back(bar("Dead zone", "How far a stick has to be moved before it counts. Helps if the car or SpongeBob moves although nobody touches the stick.", &CreatureSettings::deadZone, 0, 50, 5, " %", [this] { applyControls(); }));
        using namespace creature_input;
        for (const int button : {Cross, Circle, Square, Triangle, L1, R1, L2, R2, Up, Down, Left, Right, StickUp, StickDown, StickLeft, StickRight, Start, Select, L3, R3})
        {
            Line line;
            line.name = buttonName(button);
            line.help = button >= kPadButtons ? "The left stick, for steering and walking, on the keyboard. The gamepad's own stick always works."
                        : button == Start     ? "Held down for a moment it opens these settings; F1 always does."
                                              : "The PlayStation 2's button, its keys and its button on the gamepad. A key or button that is taken changes places.";
            line.value = [this, button]
            {
                const auto &keys = settings.bindings.keys[static_cast<size_t>(button)];
                std::string text = keys[0] ? keyName(keys[0]) : "no key";
                if (keys[1])
                    text += ", " + keyName(keys[1]);
                if (button < kPadButtons)
                    text += "  \xC2\xB7  " + padName(settings.bindings.pad[static_cast<size_t>(button)], gamepadMaker());
                return text;
            };
            line.bind = [this, button](int key, int padButton) { bind(button, key, padButton); };
            page.lines.push_back(std::move(line));
        }
        Line line;
        line.name = "Keys and buttons back";
        line.help = "All keys and buttons as they were in the beginning.";
        line.press = [this]
        {
            settings.bindings = defaultBindings();
            applyControls();
        };
        page.lines.push_back(std::move(line));
        return page;
    }
    // Whoever had the key or the button before gets the one that is given up for it.
    void bind(int button, int key, int padButton)
    {
        const auto at = static_cast<size_t>(button);
        auto &bindings = settings.bindings;
        if (key)
        {
            const int given = bindings.keys[at][0];
            for (size_t other = 0; other < bindings.keys.size(); ++other)
                for (int &theirs : bindings.keys[other])
                    if (theirs == key)
                        theirs = other == at ? 0 : given;
            for (auto &keys : bindings.keys)
                if (!keys[0] || keys[0] == keys[1])
                    keys = {keys[1], 0};
            bindings.keys[at] = {key, 0};
        }
        else if (button < creature_input::kPadButtons)
        {
            for (int &theirs : bindings.pad)
                if (theirs == padButton)
                    theirs = bindings.pad[at];
            bindings.pad[at] = padButton;
        }
        applyControls();
    }
    void fillMenu()
    {
        std::vector<CreatureMenu::Page> pages;
        pages.push_back(picturePage());

        CreatureMenu::Page sound{"Sound", {}};
        sound.lines.push_back(bar("Volume", "Of everything together. The game's own options set music, effects and voices apart.", &CreatureSettings::volume, 0, 100, 5, " %"));
        sound.lines.push_back(onOff("Quiet in the background", "No sound while another window is in front.", &CreatureSettings::quietBehind));
        pages.push_back(std::move(sound));

        pages.push_back(controlsPage());

        CreatureMenu::Page other{"Game", {}};
        other.lines.push_back(onOff("Opening films", "The films before the title. X skips them one by one. Counts from the next start on.", &CreatureSettings::intro));
        other.lines.push_back(onOff("Pause in the background", "The game stands still while another window is in front.", &CreatureSettings::pauseBehind));
        other.lines.push_back(onOff("Show the speed", "Pictures per second and the game's speed in the corner of the picture. 100 % is right.", &CreatureSettings::showSpeed));
        Line line;
        line.name = "Take a screenshot";
        line.help = "Saves the picture without this menu in the folder Game, as F12 does.";
        line.press = [this]
        {
            screenshot = true;
            say("Saved in the folder Game");
        };
        other.lines.push_back(std::move(line));
        other.lines.push_back(twice("All settings back", "Everything on all pages as it was in the beginning. The window stays as it is.", &Impl::resetUntil, [this] { resetAll(); }));
        other.lines.push_back(twice("Quit the game", "Closes the window. What the game has not saved is lost.", &Impl::quitUntil, [this] { glfwSetWindowShouldClose(window, GLFW_TRUE); }));
        pages.push_back(std::move(other));
        menu.setPages(std::move(pages));
    }
    void resetAll()
    {
        const CreatureSettings old = std::exchange(settings, CreatureSettings{});
        settings.fullscreen = old.fullscreen;
        settings.width = old.width, settings.height = old.height, settings.x = old.x, settings.y = old.y, settings.placed = old.placed;
        settings.menuSeen = 1;
        finest = kFinest;
        creature_options::sixty.store(false, std::memory_order_relaxed);
        applyControls();
        applyVsync();
        applyResolution();
        if (old.wide)
            reshape();
        updateShape();
        preview();
    }
    void updateShape() { creature_options::wideness.store(settings.wide ? static_cast<float>(windowShape() / kShape) : 1.0f, std::memory_order_relaxed); }
    void updateSound()
    {
        const float part = static_cast<float>(settings.volume) / 100.0f, next = settings.quietBehind && behind() ? 0.0f : part * part; // as loud as it sounds
        if (quiet || next == volume || !IsAudioDeviceReady())
            return;
        SetMasterVolume(next);
        volume = next;
    }
    void updateSpeed(Clock::time_point now)
    {
        if (!settings.showSpeed || !game.blanks || !game.pictures)
        {
            speed.clear();
            return;
        }
        const double seconds = std::chrono::duration<double>(now - speedSince).count();
        if (seconds < 1.0 && !silent)
            return;
        const uint64_t blanks = game.blanks(), drawn = game.pictures();
        if (seconds < 3.0 && !silent) // the time it stood still does not count
        {
            // In a second it can only be counted to one blank more or less.
            const double percent = static_cast<double>(blanks - speedBlanks) / seconds / 0.5994, shown = std::abs(percent - 100.0) < 2.5 ? 100.0 : percent;
            char text[64];
            std::snprintf(text, sizeof(text), "%.0f fps  \xC2\xB7  %.0f %%", static_cast<double>(drawn - speedPictures) / seconds, shown);
            speed = text;
            redraw = true;
        }
        speedSince = now;
        speedBlanks = blanks;
        speedPictures = drawn;
    }

    void watch()
    {
        pace.follow(GetWindowHandle());
        const auto now = Clock::now();
        const int w = GetScreenWidth(), h = GetScreenHeight();
        if (w != lastWidth || h != lastHeight)
        {
            lastWidth = w;
            lastHeight = h;
            redraw = true;
            heightSince = now;
            updateShape();
        }
        const int next = static_cast<int>(pictureArea().height);
        // While someone is pulling at the window's edge the resolution stays.
        if (next >= 64 && next != height && (height == 0 || now - heightSince > std::chrono::milliseconds(400)))
        {
            height = next;
            applyResolution();
        }
        if (hires && hires->strained() && hires->wantedScale() > 1)
        {
            finest = hires->wantedScale() - 1;
            applyResolution();
            std::fprintf(stderr, "[display] the graphics card is too slow for %dx, going on at %dx\n", finest + 1, finest);
            if (settings.resolution)
                say("This resolution is too much for the graphics card. Now " + std::to_string(kColumns * finest) + " x " + std::to_string(kLines * finest), 5000);
        }
        if (!notice.empty() && now > noticeUntil)
        {
            notice.clear();
            redraw = true;
        }
        updateStill();
        creature_rumble::work(settings.vibration && !silent && !quiet && creature_input::gamepad().present);
        updateSound();
        updateSpeed(now);
        // The mouse pointer is only in the way while playing.
        const Vector2 mouse = GetMousePosition();
        if (std::abs(mouse.x - pointer.x) + std::abs(mouse.y - pointer.y) > 2.0f)
        {
            pointer = mouse;
            pointerUntil = now + std::chrono::seconds(2);
        }
        const bool hide = now > pointerUntil && glfwGetWindowAttrib(window, GLFW_FOCUSED) != 0;
        if (hide != pointerHidden)
        {
            pointerHidden = hide;
            glfwSetInputMode(window, GLFW_CURSOR, hide ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL);
        }
    }

    void drawTexture(unsigned int id, int textureWidth, int textureHeight, float x, float y, float w, float h)
    {
        const Texture2D texture{id, textureWidth, textureHeight, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        const Rectangle to = pictureArea();
        if (to.width < 1.0f || to.height < 1.0f)
            return;
        const float area[4] = {x, y, w, h}, ratio[2] = {w / to.width, h / to.height};
        // The whole texture is stretched over the target, so that the shader sees 0 to 1 there.
        const Rectangle all{0.0f, 0.0f, static_cast<float>(textureWidth), static_cast<float>(textureHeight)};
        if (filter.id)
        {
            SetShaderValue(filter, areaAt, area, SHADER_UNIFORM_VEC4);
            SetShaderValue(filter, ratioAt, ratio, SHADER_UNIFORM_VEC2);
            const float soft = static_cast<float>(std::max(0, -settings.sharpness)) / 5.0f, sharp = static_cast<float>(std::max(0, settings.sharpness)) / 5.0f;
            const float curve[4] = {0.1f + 0.9f * soft, 0.45f - 0.45f * soft, 1.0f + soft, 1.8f * sharp};
            const float tone[4] = {std::exp2(static_cast<float>(100 - settings.brightness) / 50.0f * 0.8f), static_cast<float>(settings.contrast) / 100.0f, static_cast<float>(settings.colour) / 100.0f,
                                   to.height >= 672.0f ? static_cast<float>(settings.lines) * 0.22f : 0.0f};
            SetShaderValue(filter, curveAt, curve, SHADER_UNIFORM_VEC4);
            SetShaderValue(filter, toneAt, tone, SHADER_UNIFORM_VEC4);
            BeginShaderMode(filter);
            rlDisableColorBlend();
            DrawTexturePro(texture, all, to, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            EndShaderMode();
            rlEnableColorBlend();
        }
        else
            DrawTexturePro(texture, Rectangle{x, y, w, h}, to, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    }
    void takeScreenshot()
    {
        rlDrawRenderBatchActive();
        for (int i = 0; i < 100000; ++i)
        {
            const char *name = TextFormat("screenshot%03i.png", i);
            if (FileExists(name))
                continue;
            TakeScreenshot(name);
            break;
        }
    }
};

CreatureDisplay::CreatureDisplay(bool quiet) : m(std::make_unique<Impl>())
{
    Impl &i = *m;
    i.quiet = quiet;
    i.window = glfwGetCurrentContext();
    i.load();
    i.fillMenu();
    creature_options::sixty.store(i.settings.sixty != 0, std::memory_order_relaxed);
    creature_pace::hurry();
    SetExitKey(KEY_NULL); // Esc leaves full screen first
    SetWindowMinSize(320, 240);
    const int full = i.settings.fullscreen;
    i.place();
    glfwSwapInterval(0);
    i.setFull(full != 0);
    i.settings.fullscreen = full;
    if (!quiet)
        ClearWindowState(FLAG_WINDOW_HIDDEN);
    i.filter = LoadShaderFromMemory(nullptr, kFilter);
    i.areaAt = GetShaderLocation(i.filter, "area");
    i.ratioAt = GetShaderLocation(i.filter, "ratio");
    i.curveAt = GetShaderLocation(i.filter, "curve");
    i.toneAt = GetShaderLocation(i.filter, "tone");
    if (i.areaAt < 0 || i.ratioAt < 0)
        i.filter = {};
    PollInputEvents();
    i.watch();
    if (!i.settings.menuSeen)
        i.say("Settings: F1 or hold Start", 9000);
}

CreatureDisplay::~CreatureDisplay()
{
    detach();
    creature_rumble::work(false);
    m->remember();
    m->save();
    if (m->filter.id)
        UnloadShader(m->filter);
}

void CreatureDisplay::setGame(Game game)
{
    m->game = std::move(game);
    m->still = m->silent = false; // as it starts
}

void CreatureDisplay::attach(GSCpuBackend *pictures)
{
    Impl &i = *m;
    const char *off = std::getenv("CREATURE_HIRES"); // CREATURE_HIRES=0: only the console's own picture
    if (!pictures || i.hires || (off && off[0] == '0'))
        return;
    i.hires = GSHiRes::create(i.resolution() > 1 ? i.resolution() : 0);
    if (!i.hires)
        return;
    i.pictures = pictures;
    pictures->SetHiRes(i.hires.get());
}

void CreatureDisplay::detach()
{
    Impl &i = *m;
    if (i.pictures)
        i.pictures->SetHiRes(nullptr);
    i.pictures = nullptr;
    i.picture = {};
    i.hires.reset();
}

bool CreatureDisplay::needsDrawing() const { return m->redraw || m->menu.isOpen(); }

CreatureDisplay::Shown CreatureDisplay::fetch(uint64_t &number)
{
    Impl &i = *m;
    i.newest = std::max(i.newest, number);
    i.fetched = number;
    if (!i.hires || i.hires->failed() || !i.pictures->CapturedInHiRes(number))
    {
        i.late = false;
        i.showing(number);
        i.previewed(number, kColumns);
        return Shown::Native;
    }
    const auto now = Clock::now();
    if (number != i.shown || !i.picture.texture)
    {
        GSHiRes::Picture next;
        if (i.hires->acquire(number, i.shown, std::chrono::milliseconds(6), next))
        {
            i.picture = next;
            i.shown = number = i.fetched = next.number;
            i.late = false;
            i.showing(number);
            i.previewed(number, next.width);
        }
        else
        {
            if (!i.late)
                i.lateSince = now;
            i.late = true;
            // Right after a change of the resolution it can take a moment.
            if (now - i.lateSince < std::chrono::milliseconds(1500))
                return Shown::Late;
            i.showing(number);
            return Shown::Native;
        }
    }
    return Shown::Sharp;
}

void CreatureDisplay::drawSharp()
{
    const GSHiRes::Picture &p = m->picture;
    m->drawTexture(p.texture, p.width, p.height, 0.0f, 0.0f, static_cast<float>(p.width), static_cast<float>(p.height));
}

void CreatureDisplay::drawNative(unsigned int texture, int textureWidth, int textureHeight, int width, int height)
{
    m->shown = 0;
    m->drawTexture(texture, textureWidth, textureHeight, 0.0f, 0.0f, static_cast<float>(std::min(width, textureWidth)), static_cast<float>(std::min(height, textureHeight)));
}

void CreatureDisplay::endDrawing()
{
    Impl &i = *m;
    if (i.screenshot)
        i.takeScreenshot();
    i.screenshot = false;
    if (!i.speed.empty())
        i.menu.drawNote(i.speed, true);
    if (i.menu.isOpen())
        i.menu.draw();
    if (!i.notice.empty())
        i.menu.drawNote(i.notice, false);
    else if (i.silent && !i.menu.isOpen())
        i.menu.drawNote("Paused while another window is in front", false);
    i.redraw = false;
    // EndDrawing() without its frame timer and its F12, which starts over with screenshot000 every time.
    rlDrawRenderBatchActive();
    if (i.fetched != std::exchange(i.paced, i.fetched) && !i.menu.isOpen())
    {
        const uint64_t blank = creature_options::blankOfPicture[i.fetched % creature_options::blankOfPicture.size()].load(std::memory_order_relaxed);
        i.pace.wait(Clock::time_point(Clock::duration(creature_options::timeOfBlank[blank % creature_options::timeOfBlank.size()].load(std::memory_order_relaxed))));
    }
    SwapScreenBuffer();
    poll();
}

void CreatureDisplay::poll()
{
    PollInputEvents();
    m->keys();
    m->watch();
}

bool CreatureDisplay::closeRequested() const { return WindowShouldClose() || glfwWindowShouldClose(m->window); }

bool CreatureDisplay::playsIntro() const
{
    return m->settings.intro != 0;
}
