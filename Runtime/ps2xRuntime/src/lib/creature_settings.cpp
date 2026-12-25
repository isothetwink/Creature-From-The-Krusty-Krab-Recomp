#include "creature_settings.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>

namespace
{
    using namespace creature_input;

    struct Entry
    {
        const char *name;
        int CreatureSettings::*value;
        int low, high;
        const char *comment; // null: belongs to the entry before it
    };
    constexpr int kAny = 1 << 20;
    constexpr Entry kEntries[] = {
        {"resolution", &CreatureSettings::resolution, 0, CreatureSettings::kFinest,
         "How finely the game is drawn. auto fits the window; 1 is the console's own picture\n"
         "; (640 x 448); 2 to 8 draw it that many times finer. Higher needs a faster graphics card."},
        {"fullscreen", &CreatureSettings::fullscreen, 0, 1, "1 for full screen, 0 for a window"},
        {"wide", &CreatureSettings::wide, 0, 1, "1 fills a wide window and shows more to the sides, 0 is 4:3 as on the console"},
        {"sixty", &CreatureSettings::sixty, 0, 1, "1 draws 60 pictures per second in the levels too, 0 draws 30 as on the console"},
        {"sharpness", &CreatureSettings::sharpness, -5, 5, "-5 (soft) to 5 (sharp)"},
        {"brightness", &CreatureSettings::brightness, 50, 150, "percent"},
        {"contrast", &CreatureSettings::contrast, 50, 150, nullptr},
        {"colour", &CreatureSettings::colour, 0, 200, nullptr},
        {"lines", &CreatureSettings::lines, 0, 3, "The lines of an old television, 0 (none) to 3 (strong)"},
        {"vsync", &CreatureSettings::vsync, 0, 1, "1 waits for the monitor in full screen, so that no picture is torn"},
        {"volume", &CreatureSettings::volume, 0, 100, "percent"},
        {"quiet_in_background", &CreatureSettings::quietBehind, 0, 1, "1: no sound while another window is in front"},
        {"vibration", &CreatureSettings::vibration, 0, 1, "1: the gamepad vibrates"},
        {"dead_zone", &CreatureSettings::deadZone, 0, 50, "How far a stick has to be moved before it counts, in percent"},
        {"intro", &CreatureSettings::intro, 0, 1, "1 plays the films of the opening (X skips each), 0 leaves them out"},
        {"pause_in_background", &CreatureSettings::pauseBehind, 0, 1, "1: the game stands still while another window is in front"},
        {"show_speed", &CreatureSettings::showSpeed, 0, 1, "1 shows the speed in a corner of the picture"},
        {"menu_seen", &CreatureSettings::menuSeen, 0, 1, "0 shows at the start how to get to the settings"},
        {"width", &CreatureSettings::width, 0, kAny, "the window's size and place"},
        {"height", &CreatureSettings::height, 0, kAny, nullptr},
        {"x", &CreatureSettings::x, -kAny, kAny, nullptr},
        {"y", &CreatureSettings::y, -kAny, kAny, nullptr}};

    std::string trimmed(const std::string &text)
    {
        const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
        const auto first = std::find_if_not(text.begin(), text.end(), space);
        const auto last = std::find_if_not(text.rbegin(), std::make_reverse_iterator(first), space).base();
        return {first, last};
    }
    // "Page up" is page_up in the file.
    std::string plain(std::string name)
    {
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return c == ' ' ? '_' : static_cast<char>(std::tolower(c)); });
        return name;
    }
    std::string spaced(std::string name)
    {
        if (name.size() > 1)
            std::replace(name.begin(), name.end(), '_', ' ');
        return name;
    }
}

void CreatureSettings::load(const std::string &file)
{
    std::ifstream in(file);
    std::string line;
    bool haveX = false, haveY = false;
    while (std::getline(in, line))
    {
        line = trimmed(line);
        const size_t equals = line.find('=');
        if (line.empty() || line[0] == ';' || equals == std::string::npos)
            continue;
        const std::string name = trimmed(line.substr(0, equals)), text = trimmed(line.substr(equals + 1));
        for (const Entry &entry : kEntries)
            if (name == entry.name)
                this->*entry.value = std::clamp(std::atoi(text.c_str()), entry.low, entry.high); // "auto" gives 0
        haveX |= name == "x";
        haveY |= name == "y";
        for (int b = 0; b < kButtons; ++b)
        {
            const std::string button = plain(buttonName(b));
            const auto at = static_cast<size_t>(b);
            if (name == "key_" + button)
            {
                const size_t blank = text.find(' ');
                bindings.keys[at] = {keyNumber(spaced(text.substr(0, blank))),
                                     blank == std::string::npos ? 0 : keyNumber(spaced(trimmed(text.substr(blank))))};
            }
            else if (b < kPadButtons && name == "pad_" + button)
                bindings.pad[at] = std::clamp(std::atoi(text.c_str()), 0, 17);
        }
    }
    placed = haveX && haveY;
}

bool CreatureSettings::save(const std::string &file) const
{
    std::ofstream out(file, std::ios::trunc);
    out << "; Settings of Creature.exe. The game writes this file itself; delete it to start over.\n"
           "; In the game: F1 or a long press of Start opens the settings, F11 or Alt+Enter is full\n"
           "; screen, F10 the resolution.\n";
    for (const Entry &entry : kEntries)
    {
        if (entry.comment)
            out << "\n; " << entry.comment << "\n";
        out << entry.name << "=";
        if (entry.value == &CreatureSettings::resolution && resolution == 0)
            out << "auto\n";
        else
            out << this->*entry.value << "\n";
    }
    out << "\n; The keys for the controller's buttons, one or two each. The menu sets them.\n";
    for (int b = 0; b < kButtons; ++b)
    {
        out << "key_" << plain(buttonName(b)) << "=";
        const auto &keys = bindings.keys[static_cast<size_t>(b)];
        out << (keys[0] ? plain(keyName(keys[0])) : "none");
        if (keys[1])
            out << " " << plain(keyName(keys[1]));
        out << "\n";
    }
    out << "\n; The gamepad's buttons for them, by number: 1 to 4 d-pad up, right, down, left; 5 to 8 the buttons\n"
           "; Y, B, A, X; 9 LB, 10 LT, 11 RB, 12 RT, 13 View, 15 Menu, 16 and 17 the sticks pressed; 0 none\n";
    for (int b = 0; b < kPadButtons; ++b)
        out << "pad_" << plain(buttonName(b)) << "=" << bindings.pad[static_cast<size_t>(b)] << "\n";
    out.flush();
    return static_cast<bool>(out);
}
