#pragma once

#include <cstdint>
#include <functional>
#include <memory>

class GSCpuBackend;

// The game's window: its size and shape, full screen, the resolution the game is drawn in, the menu for these
// and all other settings, and the file that remembers them. Everything here belongs to the window's thread.
class CreatureDisplay
{
public:
    enum class Shown
    {
        Sharp,  // the picture is there in high resolution
        Late,   // it is still being drawn: ask again
        Native, // it only exists as the console's own pixels
    };
    // What the window asks of the game.
    struct Game
    {
        std::function<void(bool)> standStill;
        std::function<void(bool)> silence;
        std::function<uint64_t()> blanks, pictures; // how many there have been
    };

    // Takes over raylib's window, which should still be hidden. `quiet` keeps it so, for tests.
    explicit CreatureDisplay(bool quiet);
    ~CreatureDisplay();
    CreatureDisplay(const CreatureDisplay &) = delete;
    CreatureDisplay &operator=(const CreatureDisplay &) = delete;

    void setGame(Game game);
    // From here on what the game draws is drawn in high resolution too, if the graphics card can.
    void attach(GSCpuBackend *pictures);
    void detach();

    // Whether the window has to be drawn although there is no new picture.
    bool needsDrawing() const;
    // Fetches picture `number`, or one before it that has not been shown yet if that takes too long. `number`
    // tells which it is.
    Shown fetch(uint64_t &number);
    // To be called between BeginDrawing and endDrawing: what was fetched, or else the console's pixels.
    void drawSharp();
    void drawNative(unsigned int texture, int textureWidth, int textureHeight, int width, int height);
    void endDrawing();
    // Reads keyboard and gamepad and does what the window's own keys ask for. endDrawing() includes it.
    void poll();
    bool closeRequested() const;
    // Whether the settings want the opening's films.
    bool playsIntro() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
