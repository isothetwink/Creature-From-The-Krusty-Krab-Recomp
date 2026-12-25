#pragma once

#include <array>
#include <atomic>
#include <cstdint>

// What the settings decide for the threads of the game. The window's thread writes it.
namespace creature_options
{
    // How much more than the console's 4:3 the camera shows from side to side: 1 is 4:3, 4/3 is 16:9.
    inline std::atomic<float> wideness{1.0f};
    // The game draws its levels 60 times a second, as it does its own menus, instead of 30 times.
    inline std::atomic<bool> sixty{false};

    // The other way round: from which vertical blank on and until which one the game shows what its camera sees.
    // Films, loading pictures and pages fill the screen and keep the shape they were made for.
    inline std::atomic<uint64_t> sceneFrom{0}, sceneUntil{0};
    // The vertical blank a picture belongs to, by its number. For the last few pictures.
    inline std::array<std::atomic<uint64_t>, 64> blankOfPicture{};
    // When a vertical blank was due, by its number, in ticks of std::chrono::steady_clock.
    inline std::array<std::atomic<int64_t>, 64> timeOfBlank{};
}
