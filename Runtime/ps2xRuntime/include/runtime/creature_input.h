#pragma once

#include <array>
#include <cstdint>
#include <string>

// Keyboard and gamepad, and what they are on the PlayStation's controller.
namespace creature_input
{
    // The controller's buttons in the order of the bits it reports, then the left stick's directions, which
    // only the keyboard needs a key for.
    enum Button
    {
        Select, L3, R3, Start, Up, Right, Down, Left,
        L2, R2, L1, R1, Triangle, Circle, Cross, Square,
        kPadButtons,
        StickUp = kPadButtons, StickRight, StickDown, StickLeft,
        kButtons
    };

    // Which keys (raylib's KEY_ numbers, 0: none) and which gamepad button (GAMEPAD_BUTTON_) stand for them.
    struct Bindings
    {
        std::array<std::array<int, 2>, kButtons> keys;
        std::array<int, kPadButtons> pad;
        bool operator==(const Bindings &) const = default;
    };
    const Bindings &defaultBindings();

    struct Gamepad
    {
        bool present = false;
        uint32_t down = 0; // a bit for each of raylib's buttons
        float leftX = 0.0f, leftY = 0.0f, rightX = 0.0f, rightY = 0.0f;
    };
    // The first gamepad. Tests next to someone who plays do not see any.
    Gamepad gamepad();
    enum class Maker { Xbox, PlayStation, Other };
    Maker gamepadMaker();

    std::string buttonName(int button);           // of the controller, "Cross"
    std::string keyName(int key);                 // "Space"
    int keyNumber(const std::string &name);       // 0 if there is no such key
    std::string padName(int button, Maker maker); // "A" or "Cross"

    // ---- for the window's thread ----
    void setBindings(const Bindings &bindings);
    // How far from its middle a stick has to be before it counts, 0 to 0.9.
    void setDeadZone(float part);
    bool startHeld();
    // Start is let go after a short press: only now the game gets it, because a long one opens the menu.
    void startTapped();
    // While the menu is open the game gets nothing, and afterwards none of the buttons that are still down.
    void setMenuOpen(bool open);
    // The controller's two motors, as the game wants them: the small one is on or off, the large one has steps.
    struct Motors
    {
        bool small = false;
        uint8_t large = 0;
        bool operator==(const Motors &) const = default;
    };
    Motors motors();

    // ---- for the game's thread ----
    // The controller's data as libpad delivers it: buttons in bytes 2 and 3 (0: pressed), sticks in 4 to 7.
    void readController(uint8_t (&data)[32]);
    void setMotors(Motors motors);
}
