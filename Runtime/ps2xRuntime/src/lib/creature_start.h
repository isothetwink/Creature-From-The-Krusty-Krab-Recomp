#pragma once

#include <filesystem>
#include <string>

// Starting by a double click, without a console window.
namespace creature_start
{
    // Sends what would go to a console into Creature.log beside the program, unless somebody reads the output.
    void openLog();
    // The game's program in the folder Game beside this program. Makes that folder the current one, because the runtime
    // looks for the disc's files and the memory card there. Throws if it is missing.
    std::filesystem::path findGame();
    // Shows why the game cannot go on.
    void tell(const std::string &reason);
}
