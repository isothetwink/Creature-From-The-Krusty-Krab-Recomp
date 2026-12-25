#include "runtime/creature_input.h"
#include "raylib.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace
{
    using namespace creature_input;
    using Clock = std::chrono::steady_clock;

    constexpr const char *kButtonNames[kButtons] = {
        "Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
        "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square",
        "Stick up", "Stick right", "Stick down", "Stick left"};

    struct NamedKey
    {
        int key;
        const char *name;
    };
    constexpr NamedKey kNamedKeys[] = {
        {KEY_SPACE, "Space"}, {KEY_ENTER, "Enter"}, {KEY_TAB, "Tab"}, {KEY_BACKSPACE, "Backspace"},
        {KEY_INSERT, "Insert"}, {KEY_DELETE, "Delete"}, {KEY_HOME, "Home"}, {KEY_END, "End"},
        {KEY_PAGE_UP, "Page up"}, {KEY_PAGE_DOWN, "Page down"},
        {KEY_UP, "Up"}, {KEY_DOWN, "Down"}, {KEY_LEFT, "Left"}, {KEY_RIGHT, "Right"},
        {KEY_LEFT_SHIFT, "Left shift"}, {KEY_RIGHT_SHIFT, "Right shift"},
        {KEY_LEFT_CONTROL, "Left ctrl"}, {KEY_RIGHT_CONTROL, "Right ctrl"},
        {KEY_LEFT_ALT, "Left alt"}, {KEY_RIGHT_ALT, "Right alt"}, {KEY_CAPS_LOCK, "Caps lock"},
        {KEY_KP_0, "Num 0"}, {KEY_KP_1, "Num 1"}, {KEY_KP_2, "Num 2"}, {KEY_KP_3, "Num 3"}, {KEY_KP_4, "Num 4"},
        {KEY_KP_5, "Num 5"}, {KEY_KP_6, "Num 6"}, {KEY_KP_7, "Num 7"}, {KEY_KP_8, "Num 8"}, {KEY_KP_9, "Num 9"},
        {KEY_KP_DECIMAL, "Num ."}, {KEY_KP_DIVIDE, "Num /"}, {KEY_KP_MULTIPLY, "Num *"},
        {KEY_KP_SUBTRACT, "Num -"}, {KEY_KP_ADD, "Num +"}, {KEY_KP_ENTER, "Num enter"},
        {KEY_F2, "F2"}, {KEY_F3, "F3"}, {KEY_F4, "F4"}, {KEY_F5, "F5"}, {KEY_F6, "F6"}, {KEY_F7, "F7"},
        {KEY_F8, "F8"}, {KEY_F9, "F9"}, {KEY_COMMA, "Comma"}, {KEY_EQUAL, "Equals"}};

    struct PadButtonNames
    {
        const char *xbox, *playStation;
    };
    constexpr PadButtonNames kPadNames[] = {
        {"none", "none"}, {"D-pad up", "D-pad up"}, {"D-pad right", "D-pad right"}, {"D-pad down", "D-pad down"},
        {"D-pad left", "D-pad left"}, {"Y", "Triangle"}, {"B", "Circle"}, {"A", "Cross"}, {"X", "Square"},
        {"LB", "L1"}, {"LT", "L2"}, {"RB", "R1"}, {"RT", "R2"}, {"View", "Share"}, {"Guide", "PS"},
        {"Menu", "Options"}, {"Left stick", "L3"}, {"Right stick", "R3"}};
    constexpr int kPadButtonCount = static_cast<int>(std::size(kPadNames));

    // The game's thread reads what the window's thread sets.
    std::array<std::array<std::atomic<int>, 2>, kButtons> g_keys;
    std::array<std::atomic<int>, kPadButtons> g_pad;
    std::atomic<float> g_deadZone{0.0f};
    std::atomic<bool> g_menuOpen{false}, g_ignoreHeld{false};
    std::atomic<int64_t> g_startTapped{0};
    std::atomic<uint32_t> g_motors{0};

    const bool g_bound = [] { setBindings(defaultBindings()); return true; }();

    // Alt+Enter is the window's full screen key.
    bool keyDown(int key)
    {
        return key != 0 && IsKeyDown(key) && !(key == KEY_ENTER && (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT)));
    }
    bool held(int button, const Gamepad &pad)
    {
        for (const std::atomic<int> &key : g_keys[static_cast<size_t>(button)])
            if (keyDown(key.load(std::memory_order_relaxed)))
                return true;
        if (button >= kPadButtons)
            return false;
        const int number = g_pad[static_cast<size_t>(button)].load(std::memory_order_relaxed);
        return number > 0 && ((pad.down >> number) & 1u) != 0u;
    }
    void stick(float x, float y, uint8_t *out)
    {
        const float zone = g_deadZone.load(std::memory_order_relaxed), length = std::sqrt(x * x + y * y);
        if (zone > 0.0f)
        {
            const float scale = length <= zone ? 0.0f : std::min(1.0f, (length - zone) / (1.0f - zone)) / length;
            x *= scale;
            y *= scale;
        }
        out[0] = static_cast<uint8_t>(128 + std::clamp(x, -1.0f, 1.0f) * 127);
        out[1] = static_cast<uint8_t>(128 + std::clamp(y, -1.0f, 1.0f) * 127);
    }
}

const creature_input::Bindings &creature_input::defaultBindings()
{
    static const Bindings bindings = []
    {
        Bindings b{};
        const auto set = [&b](int button, int key, int second, int pad)
        {
            b.keys[static_cast<size_t>(button)] = {key, second};
            if (button < kPadButtons)
                b.pad[static_cast<size_t>(button)] = pad;
        };
        set(Up, KEY_UP, 0, GAMEPAD_BUTTON_LEFT_FACE_UP);
        set(Down, KEY_DOWN, 0, GAMEPAD_BUTTON_LEFT_FACE_DOWN);
        set(Left, KEY_LEFT, 0, GAMEPAD_BUTTON_LEFT_FACE_LEFT);
        set(Right, KEY_RIGHT, 0, GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
        set(Cross, KEY_X, KEY_SPACE, GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
        set(Circle, KEY_C, 0, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT); // Esc belongs to the window
        set(Square, KEY_Z, KEY_KP_0, GAMEPAD_BUTTON_RIGHT_FACE_LEFT);
        set(Triangle, KEY_V, KEY_KP_1, GAMEPAD_BUTTON_RIGHT_FACE_UP);
        set(L1, KEY_Q, 0, GAMEPAD_BUTTON_LEFT_TRIGGER_1);
        set(R1, KEY_E, 0, GAMEPAD_BUTTON_RIGHT_TRIGGER_1);
        set(L2, KEY_LEFT_SHIFT, KEY_ONE, GAMEPAD_BUTTON_LEFT_TRIGGER_2);
        set(R2, KEY_RIGHT_SHIFT, KEY_THREE, GAMEPAD_BUTTON_RIGHT_TRIGGER_2);
        set(L3, 0, 0, GAMEPAD_BUTTON_LEFT_THUMB);
        set(R3, 0, 0, GAMEPAD_BUTTON_RIGHT_THUMB);
        set(Start, KEY_ENTER, 0, GAMEPAD_BUTTON_MIDDLE_RIGHT);
        set(Select, KEY_TAB, 0, GAMEPAD_BUTTON_MIDDLE_LEFT);
        // WASD is the left stick, which the game uses for steering and walking.
        set(StickUp, KEY_W, 0, 0);
        set(StickLeft, KEY_A, 0, 0);
        set(StickDown, KEY_S, 0, 0);
        set(StickRight, KEY_D, 0, 0);
        return b;
    }();
    return bindings;
}

creature_input::Gamepad creature_input::gamepad()
{
    static const bool quiet = std::getenv("CREATURE_TEST_QUIET") != nullptr;
    constexpr int kFirst = 0;
    Gamepad pad;
    if (quiet || !IsGamepadAvailable(kFirst))
        return pad;
    pad.present = true;
    for (int button = 1; button < kPadButtonCount; ++button)
        if (IsGamepadButtonDown(kFirst, button))
            pad.down |= 1u << button;
    pad.leftX = GetGamepadAxisMovement(kFirst, GAMEPAD_AXIS_LEFT_X);
    pad.leftY = GetGamepadAxisMovement(kFirst, GAMEPAD_AXIS_LEFT_Y);
    pad.rightX = GetGamepadAxisMovement(kFirst, GAMEPAD_AXIS_RIGHT_X);
    pad.rightY = GetGamepadAxisMovement(kFirst, GAMEPAD_AXIS_RIGHT_Y);
    return pad;
}

creature_input::Maker creature_input::gamepadMaker()
{
    const char *text = gamepad().present ? GetGamepadName(0) : nullptr;
    std::string name = text ? text : "";
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto has = [&name](const char *part) { return name.find(part) != std::string::npos; };
    if (has("xbox") || has("xinput") || has("x-box"))
        return Maker::Xbox;
    if (has("playstation") || has("dualshock") || has("dualsense") || has("ps3") || has("ps4") || has("ps5") || name == "wireless controller")
        return Maker::PlayStation;
    return Maker::Other;
}

std::string creature_input::buttonName(int button)
{
    return button >= 0 && button < kButtons ? kButtonNames[button] : "";
}

std::string creature_input::keyName(int key)
{
    for (const NamedKey &named : kNamedKeys)
        if (named.key == key)
            return named.name;
    return key > 32 && key < 127 ? std::string(1, static_cast<char>(key)) : std::string(); // raylib's numbers are ASCII there
}

int creature_input::keyNumber(const std::string &name)
{
    const auto same = [&name](const char *other)
    {
        return name.size() == std::strlen(other) &&
               std::equal(name.begin(), name.end(), other, [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    };
    for (const NamedKey &named : kNamedKeys)
        if (same(named.name))
            return named.key;
    if (name.size() != 1)
        return 0;
    const int key = std::toupper(static_cast<unsigned char>(name[0]));
    return key > 32 && key < 127 ? key : 0;
}

std::string creature_input::padName(int button, Maker maker)
{
    if (button < 0 || button >= kPadButtonCount)
        button = 0;
    return maker == Maker::PlayStation ? kPadNames[button].playStation : kPadNames[button].xbox;
}

void creature_input::setBindings(const Bindings &bindings)
{
    for (size_t b = 0; b < kButtons; ++b)
        for (size_t k = 0; k < 2; ++k)
            g_keys[b][k].store(bindings.keys[b][k], std::memory_order_relaxed);
    for (size_t b = 0; b < kPadButtons; ++b)
        g_pad[b].store(bindings.pad[b], std::memory_order_relaxed);
}

void creature_input::setDeadZone(float part) { g_deadZone.store(std::clamp(part, 0.0f, 0.9f), std::memory_order_relaxed); }

bool creature_input::startHeld() { return held(Start, gamepad()); }

void creature_input::startTapped() { g_startTapped.store(Clock::now().time_since_epoch().count(), std::memory_order_release); }

void creature_input::setMenuOpen(bool open)
{
    g_ignoreHeld.store(true, std::memory_order_relaxed);
    g_menuOpen.store(open, std::memory_order_release);
}

creature_input::Motors creature_input::motors()
{
    const uint32_t both = g_motors.load(std::memory_order_relaxed);
    return {(both >> 8) != 0u, static_cast<uint8_t>(both)};
}

void creature_input::setMotors(Motors motors) { g_motors.store((motors.small ? 0x100u : 0u) | motors.large, std::memory_order_relaxed); }

void creature_input::readController(uint8_t (&data)[32])
{
    std::memset(data, 0, sizeof(data));
    data[0] = 0x01;
    data[1] = 0x73; // a DualShock 2 with its sticks on
    data[2] = data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = 0x80;
    if (g_menuOpen.load(std::memory_order_acquire))
        return;

    const Gamepad pad = gamepad();
    uint32_t down = 0;
    for (int button = 0; button < kButtons; ++button)
        if (held(button, pad))
            down |= 1u << button;
    static uint32_t ignored = 0; // buttons that are down since the menu was open
    if (g_ignoreHeld.exchange(false, std::memory_order_relaxed))
        ignored = down;
    ignored &= down;
    down &= ~ignored;

    // Start comes from startTapped() alone. The game looks at the controller once per picture, so it stays
    // pressed for some of them, and from the first look on: while the game loads it does not look at all.
    static Clock::time_point startUntil{};
    const Clock::time_point now = Clock::now();
    if (const int64_t at = g_startTapped.exchange(0, std::memory_order_acquire))
        if (now - Clock::time_point(Clock::duration(at)) < std::chrono::seconds(1))
            startUntil = now + std::chrono::milliseconds(110);
    down &= ~(1u << Start);
    if (now < startUntil)
        down |= 1u << Start;

    if (pad.present)
    {
        stick(pad.rightX, pad.rightY, data + 4);
        stick(pad.leftX, pad.leftY, data + 6);
    }
    // The keyboard always works, next to a gamepad if there is one. A controller that is only plugged in
    // would otherwise switch the keyboard off.
    const auto pressed = [down](int button) { return static_cast<int>((down >> button) & 1u); };
    if (const int x = pressed(StickRight) - pressed(StickLeft))
        data[6] = x > 0 ? 0xFF : 0x00;
    if (const int y = pressed(StickDown) - pressed(StickUp))
        data[7] = y > 0 ? 0xFF : 0x00;
    data[2] = static_cast<uint8_t>(~down);
    data[3] = static_cast<uint8_t>(~down >> 8);
}
