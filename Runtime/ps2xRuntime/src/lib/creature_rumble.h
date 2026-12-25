#pragma once

// The motors of an Xbox gamepad. raylib cannot work them under Windows, so this asks Windows itself.
namespace creature_rumble
{
    // To be called again and again from the window's thread: the motors run as the game wants them, or not at all.
    void work(bool allowed);
}
