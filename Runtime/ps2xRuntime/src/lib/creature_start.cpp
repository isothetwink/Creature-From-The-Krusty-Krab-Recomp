#include "creature_start.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
    std::filesystem::path folder()
    {
#if defined(_WIN32)
        wchar_t name[32768];
        const DWORD length = GetModuleFileNameW(nullptr, name, static_cast<DWORD>(std::size(name)));
        if (length > 0 && length < std::size(name))
            return std::filesystem::path(name).parent_path();
#endif
        return std::filesystem::current_path();
    }
}

void creature_start::openLog()
{
#if defined(_WIN32)
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out != nullptr && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN)
        return;
    const std::wstring file = (folder() / L"Creature.log").wstring();
    // "w" empties the file. Then both write at its end. _wfreopen_s would not let two streams share it.
#pragma warning(suppress : 4996)
    std::FILE *const emptied = _wfreopen(file.c_str(), L"w", stdout);
    // Unbuffered, so that the last words before a crash are in it.
#pragma warning(suppress : 4996)
    if (emptied && _wfreopen(file.c_str(), L"a", stdout))
        std::setvbuf(stdout, nullptr, _IONBF, 0);
#pragma warning(suppress : 4996)
    if (emptied && _wfreopen(file.c_str(), L"a", stderr))
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::cout.clear();
    std::cerr.clear();
#endif
}

std::filesystem::path creature_start::findGame()
{
    const std::filesystem::path game = folder() / "Game", program = game / "SLUS_213.91";
    if (!std::filesystem::exists(program))
        throw std::runtime_error("The game's files are missing. Put the files of your disc into the folder Game beside Creature.exe, so that Game\\SLUS_213.91 is there.");
    std::filesystem::current_path(game);
    return program;
}

void creature_start::tell(const std::string &reason)
{
#if defined(_WIN32)
    if (std::getenv("CREATURE_TEST_QUIET") == nullptr)
        MessageBoxA(nullptr, reason.c_str(), "Creature from the Krusty Krab", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
#else
    (void)reason;
#endif
}
