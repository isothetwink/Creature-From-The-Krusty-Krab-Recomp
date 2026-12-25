#pragma once

#include <chrono>
#include <memory>

// Decides when the window shows a picture. A picture is ready a few milliseconds after its vertical blank, sometimes a
// little sooner or later. Shown at once, it stays on the monitor for one refresh too many or too few now and then.
class CreaturePace
{
public:
    using Clock = std::chrono::steady_clock;

    CreaturePace();
    ~CreaturePace();
    // The window's thread asks for the refreshes of the monitor its window (an HWND) is on.
    void follow(void *window);
    // Waits until the picture whose vertical blank was due at `blank` should be shown.
    void wait(Clock::time_point blank);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

namespace creature_pace
{
    // For the threads that must not be late: other programs come after them.
    void hurry();
}
