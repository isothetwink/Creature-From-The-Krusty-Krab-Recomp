#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The settings menu at the left of the picture. It knows how to show and work pages of lines; what they are
// about is up to the window, which fills them. Everything here belongs to the window's thread.
class CreatureMenu
{
public:
    // A line shows its name and, if it has one, its value. Left and right change it. Without `press`, Enter does
    // the same as right.
    struct Line
    {
        std::string name, help;
        std::function<std::string()> value;
        std::function<void(int)> change;                 // by -1 or 1
        std::function<float()> part;                     // shown as a bar, 0 to 1
        std::function<void(float)> setPart;              // for the mouse on the bar
        std::function<void()> press;
        std::function<void(int key, int padButton)> bind; // Enter waits for a key or a button, the other one is 0
        std::function<bool()> usable;                    // a line that is not stays grey
    };
    struct Page
    {
        std::string name;
        std::vector<Line> lines;
    };

    CreatureMenu();
    ~CreatureMenu();
    CreatureMenu(const CreatureMenu &) = delete;
    CreatureMenu &operator=(const CreatureMenu &) = delete;

    void setPages(std::vector<Page> pages);
    bool isOpen() const;
    void open();
    void close();
    // To be called once after every look at keyboard, gamepad and mouse. False: the player wants to leave.
    bool work();
    void draw();
    // Some words in a corner, menu or not.
    void drawNote(const std::string &text, bool right);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
