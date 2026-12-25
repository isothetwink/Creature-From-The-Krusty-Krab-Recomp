#include "creature_rumble.h"
#include "runtime/creature_input.h"
#include <chrono>
#include <cstdint>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace
{
    struct Vibration // XINPUT_VIBRATION
    {
        WORD large, small;
    };
    using SetState = DWORD(WINAPI *)(DWORD, Vibration *);

    SetState loadSetState()
    {
        for (const char *name : {"xinput1_4.dll", "xinput9_1_0.dll"})
            if (const HMODULE library = LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
                if (const FARPROC found = GetProcAddress(library, "XInputSetState"))
                    return reinterpret_cast<SetState>(reinterpret_cast<void *>(found));
        return nullptr;
    }
}

void creature_rumble::work(bool allowed)
{
    using Clock = std::chrono::steady_clock;
    static creature_input::Motors sent;
    static Clock::time_point retryAt{};
    const creature_input::Motors wanted = allowed ? creature_input::motors() : creature_input::Motors{};
    if (wanted == sent || Clock::now() < retryAt)
        return;
    static const SetState set = loadSetState();
    if (!set)
        return;
    Vibration vibration{static_cast<WORD>(wanted.large * 257), static_cast<WORD>(wanted.small ? 0xFFFF : 0)};
    // Of the four there can be, the first that is there is the one that is played with.
    for (DWORD gamepad = 0; gamepad < 4; ++gamepad)
        if (set(gamepad, &vibration) == ERROR_SUCCESS)
        {
            sent = wanted;
            return;
        }
    retryAt = Clock::now() + std::chrono::seconds(2); // none; to ask for one that is not there takes long
}
#else
void creature_rumble::work(bool) {}
#endif
