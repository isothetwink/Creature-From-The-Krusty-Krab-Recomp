#pragma once

#include "runtime/creature_input.h"
#include <string>

// What the player can set, and the file that keeps it. Switches are 0 or 1.
struct CreatureSettings
{
    static constexpr int kFinest = 8;

    int resolution = 0; // 0: automatic, else so many times the console's
    int fullscreen = 0;
    int wide = 0;
    int sixty = 0;
    int sharpness = 0; // -5 to 5
    int brightness = 100, contrast = 100, colour = 100; // percent
    int lines = 0; // how much of a television's lines is to be seen, 0 to 3
    int vsync = 1;

    int volume = 100; // percent
    int quietBehind = 0;

    int vibration = 1;
    int deadZone = 0; // percent
    creature_input::Bindings bindings = creature_input::defaultBindings();

    int intro = 1;
    int pauseBehind = 0;
    int showSpeed = 0;
    int menuSeen = 0; // the menu has been open, so nobody has to be told about it

    // The window. Without a size or a place it gets one.
    int width = 0, height = 0, x = 0, y = 0;
    int placed = 0;

    bool operator==(const CreatureSettings &) const = default;

    void load(const std::string &file);
    bool save(const std::string &file) const;
};
