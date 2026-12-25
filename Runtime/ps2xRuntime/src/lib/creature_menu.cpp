#include "creature_menu.h"
#include "raylib.h"
#include "rlgl.h"
#include "runtime/creature_input.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace
{
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;

    constexpr Color kPanel{10, 24, 52, 226}, kEdge{255, 217, 72, 255}, kText{238, 243, 250, 255}, kFaint{152, 172, 204, 255};
    constexpr Color kDark{16, 26, 48, 255}, kChosen{255, 255, 255, 30}, kGroove{255, 255, 255, 46}, kNote{0, 0, 0, 176};

    // Signs in UTF-8, whatever the compiler takes the source for.
    constexpr const char *kBefore = "\xE2\x80\xB9", *kNext = "\xE2\x80\xBA", *kArrowLeft = "\xE2\x86\x90", *kArrowRight = "\xE2\x86\x92";
    constexpr const char *kCross = "\xE2\x9C\x95", *kCircle = "\xE2\x97\x8B";

    // Sizes are for a picture of 720 lines and grow with it.
    constexpr float kLines = 720.0f, kWidth = 560.0f, kMargin = 26.0f, kRow = 40.0f, kRowsTop = 128.0f, kRowsBottom = 146.0f;

    // A rectangle with round corners and smooth edges. raylib's own shapes have jagged ones.
    constexpr const char *kRound = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;
uniform vec3 shape; // half its width and height, and the radius of its corners, in pixels
void main()
{
    vec2 p = abs((fragTexCoord - 0.5) * 2.0 * (shape.xy + 1.0)) - shape.xy + shape.z; // drawn a pixel larger all around
    float d = length(max(p, 0.0)) + min(max(p.x, p.y), 0.0) - shape.z;
    finalColor = vec4(fragColor.rgb, fragColor.a * clamp(0.5 - d, 0.0, 1.0));
}
)";

    // Windows' own letters, each size drawn from the outlines so that they are sharp.
    class Letters
    {
    public:
        enum Style { Plain, Strong, Signs, kStyles };

        ~Letters() { drop(); }
        void setScale(float scale)
        {
            if (scale == m_scale)
                return;
            drop();
            m_scale = scale;
        }
        float width(const std::string &text, Style style, float size)
        {
            float wide = 0.0f;
            each(text, style, size, [&](int, float advance) { wide += advance; });
            return wide;
        }
        void draw(const std::string &text, Style style, float size, float x, float y, Color color)
        {
            each(text, style, size, [&](int letter, float advance)
            {
                if (letter != ' ')
                    DrawTextCodepoint(font(style, size), letter, Vector2{std::round(x), std::round(y)}, pixels(size), color);
                x += advance;
            });
        }

    private:
        struct Entry
        {
            Style style;
            float size;
            Font font;
        };
        float pixels(float size) const { return std::max(8.0f, std::round(size * m_scale)); }
        // raylib cuts the letters' widths down to whole pixels, which crowds small ones, so they are kept apart from it.
        template <typename Act>
        void each(const std::string &text, Style style, float size, const Act &act)
        {
            const Font &made = font(style, size);
            for (size_t at = 0; at < text.size();)
            {
                int bytes = 0;
                const int letter = GetCodepointNext(text.c_str() + at, &bytes), index = GetGlyphIndex(made, letter);
                at += static_cast<size_t>(std::max(1, bytes));
                const auto &widths = m_widths[style];
                act(letter, static_cast<size_t>(index) < widths.size() ? widths[static_cast<size_t>(index)] * pixels(size) : static_cast<float>(made.glyphs[index].advanceX));
            }
        }
        void measure(const std::string &path, Style style, std::vector<int> &letters)
        {
            constexpr int kLarge = 128;
            m_widths[style].clear();
            int bytes = 0;
            unsigned char *file = LoadFileData(path.c_str(), &bytes);
            const int count = static_cast<int>(letters.size());
            if (GlyphInfo *glyphs = file ? LoadFontData(file, bytes, kLarge, letters.data(), count, FONT_DEFAULT) : nullptr)
            {
                for (int i = 0; i < count; ++i)
                    m_widths[style].push_back((static_cast<float>(glyphs[i].advanceX) + 0.5f) / kLarge);
                UnloadFontData(glyphs, count);
            }
            UnloadFileData(file);
        }
        const Font &font(Style style, float size)
        {
            for (const Entry &entry : m_fonts)
                if (entry.style == style && entry.size == size)
                    return entry.font;
            std::vector<int> letters;
            if (style == Signs)
                letters = {0x2715, 0x25CB, 0x25A1, 0x25B3};
            else
            {
                for (int c = 32; c < 127; ++c)
                    letters.push_back(c);
                for (int c = 0xA0; c < 0x100; ++c)
                    letters.push_back(c);
                for (int c : {0x2013, 0x2026, 0x2039, 0x203A, 0x2190, 0x2191, 0x2192, 0x2193})
                    letters.push_back(c);
            }
            constexpr const char *kFiles[kStyles][2] = {{"segoeui.ttf", "arial.ttf"}, {"seguisb.ttf", "arialbd.ttf"}, {"seguisym.ttf", "arial.ttf"}};
            const char *windows = std::getenv("WINDIR");
            Font made = GetFontDefault();
            for (const char *file : kFiles[style])
            {
                const std::string path = std::string(windows ? windows : "C:\\Windows") + "\\Fonts\\" + file;
                if (!FileExists(path.c_str()))
                    continue;
                Font loaded = LoadFontEx(path.c_str(), static_cast<int>(pixels(size)), letters.data(), static_cast<int>(letters.size()));
                if (loaded.texture.id != 0 && loaded.texture.id != made.texture.id)
                {
                    made = loaded;
                    if (m_widths[style].empty())
                        measure(path, style, letters);
                    break;
                }
            }
            m_fonts.push_back({style, size, made});
            return m_fonts.back().font;
        }
        void drop()
        {
            for (Entry &entry : m_fonts)
                if (entry.font.texture.id != GetFontDefault().texture.id)
                    UnloadFont(entry.font);
            m_fonts.clear();
        }

        float m_scale = 1.0f;
        std::vector<Entry> m_fonts;
        std::array<std::vector<float>, kStyles> m_widths; // for letters of size 1
    };

    // A direction counts when it is pressed, and again and again while it is held.
    struct Direction
    {
        bool down = false;
        Clock::time_point next{};
        bool operator()(bool now, Clock::time_point time)
        {
            const bool first = now && !down;
            down = now;
            if (!now || (!first && time < next))
                return false;
            next = time + milliseconds(first ? 380 : 75);
            return true;
        }
    };
}

struct CreatureMenu::Impl
{
    std::vector<Page> pages;
    size_t page = 0;
    std::vector<size_t> chosen; // the line, for each page
    std::vector<size_t> first;  // the first line that is to be seen
    bool open = false;
    bool waiting = false; // for a key or a button, for the chosen line
    Clock::time_point openedAt{}, waitingUntil{};

    Direction up, down, left, right;
    uint32_t padBefore = 0;
    bool padUsed = false; // what was used last decides which buttons the hints name
    Vector2 mouse{};
    bool dragging = false;

    Letters letters;
    Shader round{};
    int shapeAt = -1;

    // ---- where everything is, in pixels ----
    float scale = 1.0f;
    struct Row
    {
        Rectangle all{}, value{}, bar{};
        size_t line = 0;
    };
    std::vector<Row> rows;
    std::vector<Rectangle> tabs;

    Page &here() { return pages[page]; }
    Line &line() { return here().lines[chosen[page]]; }
    static bool usable(const Line &line) { return !line.usable || line.usable(); }

    // In a small window fewer lines are to be seen at once, so that they can still be read.
    static float fitting()
    {
        const float w = static_cast<float>(GetScreenWidth()), h = static_cast<float>(GetScreenHeight());
        return std::max(0.45f, std::min(std::max(h / kLines, 0.62f), w / (kWidth + 60.0f)));
    }
    void layout()
    {
        const float h = static_cast<float>(GetScreenHeight());
        scale = fitting();
        letters.setScale(scale);
        tabs.clear();
        const float inside = kWidth - 2.0f * kMargin, each = inside / static_cast<float>(pages.size());
        for (size_t i = 0; i < pages.size(); ++i)
            tabs.push_back(box(kMargin + each * static_cast<float>(i), 74.0f, each, 34.0f));
        const size_t fits = std::max<size_t>(1, static_cast<size_t>((h / scale - kRowsTop - kRowsBottom) / kRow));
        const size_t count = here().lines.size();
        size_t &top = first[page];
        const size_t at = chosen[page];
        top = std::min({top, at, count > fits ? count - fits : 0});
        if (at >= top + fits)
            top = at - fits + 1;
        rows.clear();
        for (size_t i = top; i < std::min(count, top + fits); ++i)
        {
            const float y = kRowsTop + kRow * static_cast<float>(i - top);
            Row row;
            row.line = i;
            row.all = box(kMargin - 10.0f, y, inside + 20.0f, kRow - 4.0f);
            row.value = box(kMargin + inside * 0.44f, y, inside * 0.56f + 10.0f, kRow - 4.0f);
            row.bar = box(kMargin + inside * 0.5f, y + (kRow - 4.0f) / 2.0f - 3.0f, inside * 0.5f - 74.0f, 6.0f);
            rows.push_back(row);
        }
    }
    Rectangle box(float x, float y, float w, float h) const { return {std::round(x * scale), std::round(y * scale), std::round(w * scale), std::round(h * scale)}; }

    // ---- working it ----
    void turn(int by)
    {
        const size_t count = pages.size();
        page = (page + count + static_cast<size_t>(by + static_cast<int>(count))) % count;
        waiting = false;
    }
    void move(int by)
    {
        const size_t count = here().lines.size();
        chosen[page] = (chosen[page] + count + static_cast<size_t>(by + static_cast<int>(count))) % count;
    }
    void change(int by)
    {
        if (line().change && usable(line()))
            line().change(by);
    }
    void press()
    {
        Line &at = line();
        if (!usable(at))
            return;
        if (at.bind)
        {
            waiting = true;
            waitingUntil = Clock::now() + std::chrono::seconds(6);
        }
        else if (at.press)
            at.press();
        else if (at.change)
            at.change(1);
    }
    // The next key or button is the answer.
    void waitForBinding(uint32_t pressed)
    {
        if (IsKeyPressed(KEY_ESCAPE) || Clock::now() > waitingUntil)
        {
            waiting = false;
            return;
        }
        for (int button = 1; button < 32; ++button)
            if ((pressed >> button) & 1u)
            {
                line().bind(0, button);
                waiting = false;
                return;
            }
        while (const int key = GetKeyPressed())
            if (!creature_input::keyName(key).empty())
            {
                line().bind(key, 0);
                waiting = false;
                return;
            }
    }
    void useMouse()
    {
        const Vector2 at = GetMousePosition();
        const bool moved = std::abs(at.x - mouse.x) + std::abs(at.y - mouse.y) > 1.0f, click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
        mouse = at;
        if (const float wheel = GetMouseWheelMove(); wheel != 0.0f)
        {
            const size_t count = here().lines.size(), now = chosen[page];
            chosen[page] = wheel > 0.0f ? now - std::min<size_t>(now, 1) : std::min(count - 1, now + 1);
        }
        if (moved || click)
            padUsed = false;
        if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT))
            dragging = false;
        if (dragging)
        {
            for (const Row &row : rows)
                if (row.line == chosen[page] && line().setPart)
                    line().setPart(std::clamp((at.x - row.bar.x) / row.bar.width, 0.0f, 1.0f));
            return;
        }
        if (click)
            for (size_t i = 0; i < tabs.size(); ++i)
                if (CheckCollisionPointRec(at, tabs[i]))
                {
                    page = i;
                    return;
                }
        for (const Row &row : rows)
        {
            if (!(moved || click) || !CheckCollisionPointRec(at, row.all))
                continue;
            chosen[page] = row.line;
            if (!click || !usable(line()))
                return;
            const float reach = 10.0f * scale;
            if (line().setPart && at.x >= row.bar.x - reach && at.x <= row.bar.x + row.bar.width + reach)
            {
                dragging = true;
                line().setPart(std::clamp((at.x - row.bar.x) / row.bar.width, 0.0f, 1.0f));
            }
            else if (line().change && !line().press && at.x >= row.value.x)
                change(at.x < row.value.x + row.value.width / 2.0f ? -1 : 1);
            else if (!line().change)
                press();
            return;
        }
    }
    bool work()
    {
        const Clock::time_point now = Clock::now();
        const creature_input::Gamepad pad = creature_input::gamepad();
        const uint32_t pressed = pad.down & ~std::exchange(padBefore, pad.down);
        const auto button = [](uint32_t bits, int number) { return ((bits >> number) & 1u) != 0u; };
        layout();
        if (waiting)
        {
            waitForBinding(pressed);
            // What was just pressed as an answer is no command.
            const auto held = [&](Direction &direction) { direction.down = true; direction.next = now + milliseconds(500); };
            held(up), held(down), held(left), held(right);
            return true;
        }

        constexpr float kFar = 0.55f;
        const bool alt = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
        const bool padUp = button(pad.down, GAMEPAD_BUTTON_LEFT_FACE_UP) || pad.leftY < -kFar, padDown = button(pad.down, GAMEPAD_BUTTON_LEFT_FACE_DOWN) || pad.leftY > kFar;
        const bool padLeft = button(pad.down, GAMEPAD_BUTTON_LEFT_FACE_LEFT) || pad.leftX < -kFar, padRight = button(pad.down, GAMEPAD_BUTTON_LEFT_FACE_RIGHT) || pad.leftX > kFar;
        const bool keyUp = IsKeyDown(KEY_UP) || IsKeyDown(KEY_W), keyDown = IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S);
        const bool keyLeft = IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A), keyRight = IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D);
        const bool keyOk = (IsKeyPressed(KEY_ENTER) && !alt) || IsKeyPressed(KEY_SPACE) || IsKeyPressed(KEY_X);
        const bool keyBack = IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE) || IsKeyPressed(KEY_C);
        const bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
        const bool keyNext = IsKeyPressed(KEY_E) || IsKeyPressed(KEY_PAGE_DOWN) || (IsKeyPressed(KEY_TAB) && !shift);
        const bool keyBefore = IsKeyPressed(KEY_Q) || IsKeyPressed(KEY_PAGE_UP) || (IsKeyPressed(KEY_TAB) && shift);
        if (pressed != 0u || padUp || padDown || padLeft || padRight)
            padUsed = true;
        else if (keyUp || keyDown || keyLeft || keyRight || keyOk || keyNext || keyBefore)
            padUsed = false;

        if (keyBack || button(pressed, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT) || button(pressed, GAMEPAD_BUTTON_RIGHT_FACE_UP) || button(pressed, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            return false;
        if (keyBefore || button(pressed, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            turn(-1);
        if (keyNext || button(pressed, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            turn(1);
        if (up(keyUp || padUp, now))
            move(-1);
        if (down(keyDown || padDown, now))
            move(1);
        if (left(keyLeft || padLeft, now))
            change(-1);
        if (right(keyRight || padRight, now))
            change(1);
        if (keyOk || button(pressed, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            press();
        layout();
        useMouse();
        return true;
    }

    // ---- drawing it ----
    static Color faded(Color color, float part) { return Color{color.r, color.g, color.b, static_cast<unsigned char>(std::lround(color.a * part))}; }
    void fill(Rectangle area, float radius, Color color)
    {
        if (!round.id)
        {
            DrawRectangleRec(area, color);
            return;
        }
        const float shape[3] = {area.width / 2.0f, area.height / 2.0f, std::min({radius, area.width / 2.0f, area.height / 2.0f})};
        SetShaderValue(round, shapeAt, shape, SHADER_UNIFORM_VEC3);
        BeginShaderMode(round);
        const Texture2D white{rlGetTextureIdDefault(), 1, 1, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        DrawTexturePro(white, Rectangle{0.0f, 0.0f, 1.0f, 1.0f}, Rectangle{area.x - 1.0f, area.y - 1.0f, area.width + 2.0f, area.height + 2.0f}, Vector2{0.0f, 0.0f}, 0.0f, color);
        EndShaderMode();
    }
    // Text in the middle of a height.
    void write(const std::string &text, Letters::Style style, float size, float x, const Rectangle &row, Color color)
    {
        letters.draw(text, style, size, x, row.y + (row.height - size * scale) / 2.0f, color);
    }
    // A button's or a key's picture; returns where it ends.
    float drawKey(const std::string &name, Letters::Style style, float x, const Rectangle &row, float alpha, Color color)
    {
        const float size = 15.0f, high = 22.0f * scale, wide = std::max(high, letters.width(name, style, size) + 12.0f * scale);
        fill(Rectangle{std::round(x), std::round(row.y + (row.height - high) / 2.0f), wide, high}, name.size() > 1 && style != Letters::Signs ? 5.0f * scale : high / 2.0f, faded(color, alpha));
        letters.draw(name, style, size, x + (wide - letters.width(name, style, size)) / 2.0f, row.y + (row.height - size * scale) / 2.0f, faded(kDark, alpha));
        return x + wide;
    }
    void drawHints(float alpha)
    {
        const creature_input::Maker maker = padUsed ? creature_input::gamepadMaker() : creature_input::Maker::Other;
        const Rectangle row = box(kMargin, static_cast<float>(GetScreenHeight()) / scale - 44.0f, kWidth - 2.0f * kMargin, 26.0f);
        float x = row.x;
        const auto hint = [&](std::initializer_list<const char *> keys, const char *words, Letters::Style style = Letters::Strong)
        {
            for (const char *key : keys)
                x = drawKey(key, style, x, row, alpha, kFaint) + 4.0f * scale;
            x += 2.0f * scale;
            letters.draw(words, Letters::Plain, 15.0f, x, row.y + (row.height - 15.0f * scale) / 2.0f, faded(kFaint, alpha));
            x += letters.width(words, Letters::Plain, 15.0f) + 16.0f * scale;
        };
        if (waiting)
        {
            hint({"Esc"}, "Leave it as it is");
            return;
        }
        const Line &at = line();
        const char *ok = at.bind ? "New key or button" : at.press ? "Do it" : nullptr;
        if (!padUsed)
        {
            if (at.change)
                hint({kArrowLeft, kArrowRight}, "Change");
            if (ok)
                hint({"Enter"}, ok);
            hint({"Q", "E"}, "Page");
            hint({"Esc"}, "Back to the game");
        }
        else
        {
            const bool sony = maker == creature_input::Maker::PlayStation;
            if (at.change)
                hint({kArrowLeft, kArrowRight}, "Change");
            if (ok)
                sony ? hint({kCross}, ok, Letters::Signs) : hint({"A"}, ok);
            hint({sony ? "L1" : "LB", sony ? "R1" : "RB"}, "Page");
            sony ? hint({kCircle}, "Back to the game", Letters::Signs) : hint({"B"}, "Back to the game");
        }
    }
    void drawHelp(const std::string &text, float alpha)
    {
        // At most three lines, broken between words.
        const float size = 16.0f, wide = (kWidth - 2.0f * kMargin) * scale;
        float y = (static_cast<float>(GetScreenHeight()) / scale - kRowsBottom + 18.0f) * scale;
        std::string row;
        const auto flush = [&]
        {
            letters.draw(row, Letters::Plain, size, kMargin * scale, y, faded(kFaint, alpha));
            y += size * 1.3f * scale;
            row.clear();
        };
        for (size_t at = 0; at < text.size();)
        {
            const size_t end = std::min(text.find(' ', at), text.size());
            const std::string word = text.substr(at, end - at);
            if (!row.empty() && letters.width(row + " " + word, Letters::Plain, size) > wide)
                flush();
            row += (row.empty() ? "" : " ") + word;
            at = end + 1;
        }
        if (!row.empty())
            flush();
    }
    void drawRow(const Row &row, float alpha)
    {
        const Line &line = here().lines[row.line];
        const bool now = row.line == chosen[page], can = usable(line);
        const float dim = alpha * (can ? 1.0f : 0.45f), right = (kWidth - kMargin) * scale;
        if (now)
        {
            fill(row.all, 7.0f * scale, faded(kChosen, alpha));
            fill(Rectangle{row.all.x, row.all.y + 7.0f * scale, 3.0f * scale, row.all.height - 14.0f * scale}, 2.0f * scale, faded(kEdge, alpha));
        }
        write(line.name, Letters::Strong, 19.0f, kMargin * scale + 2.0f * scale, row.all, faded(kText, dim));
        if (now && waiting)
        {
            const std::string words = "Press a key or a button\xE2\x80\xA6";
            write(words, Letters::Plain, 18.0f, right - letters.width(words, Letters::Plain, 18.0f), row.all, faded(kEdge, alpha));
            return;
        }
        const std::string value = line.value ? line.value() : "";
        if (line.part)
        {
            const float part = std::clamp(line.part(), 0.0f, 1.0f), knob = 8.0f * scale, middle = row.bar.y + row.bar.height / 2.0f;
            fill(row.bar, row.bar.height, faded(kGroove, dim));
            fill(Rectangle{row.bar.x, row.bar.y, std::max(row.bar.height, row.bar.width * part), row.bar.height}, row.bar.height, faded(kEdge, dim));
            fill(Rectangle{row.bar.x + row.bar.width * part - knob, middle - knob, 2.0f * knob, 2.0f * knob}, knob, faded(now ? kEdge : kText, dim));
            write(value, Letters::Plain, 18.0f, right - letters.width(value, Letters::Plain, 18.0f), row.all, faded(kText, dim));
            return;
        }
        float end = right;
        const bool arrows = now && can && line.change;
        if (arrows)
        {
            end -= letters.width(kNext, Letters::Strong, 22.0f);
            write(kNext, Letters::Strong, 22.0f, end, row.all, faded(kEdge, alpha));
            end -= 9.0f * scale;
        }
        const float start = end - letters.width(value, Letters::Plain, 18.0f);
        write(value, Letters::Plain, 18.0f, start, row.all, faded(kText, dim));
        if (arrows)
            write(kBefore, Letters::Strong, 22.0f, start - 9.0f * scale - letters.width(kBefore, Letters::Strong, 22.0f), row.all, faded(kEdge, alpha));
    }
    void draw()
    {
        layout();
        const float alpha = std::clamp(std::chrono::duration<float>(Clock::now() - openedAt).count() / 0.12f, 0.0f, 1.0f);
        const float h = static_cast<float>(GetScreenHeight()), w = std::round(kWidth * scale), slide = std::round((1.0f - alpha) * -24.0f * scale);
        rlPushMatrix();
        rlTranslatef(slide, 0.0f, 0.0f);
        DrawRectangleRec(Rectangle{slide - 24.0f * scale, 0.0f, w + 24.0f * scale - slide, h}, faded(kPanel, alpha));
        DrawRectangleRec(Rectangle{w, 0.0f, std::max(1.0f, std::round(2.0f * scale)), h}, faded(kEdge, alpha));
        const Rectangle title = box(kMargin, 20.0f, kWidth - 2.0f * kMargin, 40.0f);
        write("Settings", Letters::Strong, 30.0f, title.x, title, faded(kText, alpha));
        const std::string paused = "The game is paused";
        write(paused, Letters::Plain, 15.0f, title.x + title.width - letters.width(paused, Letters::Plain, 15.0f), title, faded(kFaint, alpha));
        for (size_t i = 0; i < tabs.size(); ++i)
        {
            const Rectangle &tab = tabs[i];
            if (i == page)
                fill(Rectangle{tab.x + 2.0f * scale, tab.y, tab.width - 4.0f * scale, tab.height}, 8.0f * scale, faded(kEdge, alpha));
            const std::string &name = pages[i].name;
            write(name, Letters::Strong, 18.0f, tab.x + (tab.width - letters.width(name, Letters::Strong, 18.0f)) / 2.0f, tab, faded(i == page ? kDark : kFaint, alpha));
        }
        for (const Row &row : rows)
            drawRow(row, alpha);
        const size_t count = here().lines.size();
        if (rows.size() < count)
        {
            // How far down the page this is.
            const float top = rows.front().all.y, high = rows.back().all.y + rows.back().all.height - top, x = (kWidth - 10.0f) * scale, wide = 4.0f * scale;
            const float each = high / static_cast<float>(count);
            fill(Rectangle{x, top, wide, high}, wide, faded(kChosen, alpha));
            fill(Rectangle{x, top + each * static_cast<float>(first[page]), wide, each * static_cast<float>(rows.size())}, wide, faded(kFaint, alpha));
        }
        drawHelp(line().help, alpha);
        drawHints(alpha);
        rlPopMatrix();
    }
};

CreatureMenu::CreatureMenu() : m(std::make_unique<Impl>())
{
    m->round = LoadShaderFromMemory(nullptr, kRound);
    m->shapeAt = GetShaderLocation(m->round, "shape");
    if (m->shapeAt < 0)
        m->round = {};
}

CreatureMenu::~CreatureMenu()
{
    if (m->round.id)
        UnloadShader(m->round);
}

void CreatureMenu::setPages(std::vector<Page> pages)
{
    m->pages = std::move(pages);
    m->page = 0;
    m->chosen.assign(m->pages.size(), 0);
    m->first.assign(m->pages.size(), 0);
}

bool CreatureMenu::isOpen() const { return m->open; }

void CreatureMenu::open()
{
    const creature_input::Gamepad pad = creature_input::gamepad();
    m->open = true;
    m->waiting = m->dragging = false;
    m->openedAt = Clock::now();
    m->mouse = GetMousePosition();
    m->padBefore = pad.down; // the button that opened it is no command
    m->padUsed = pad.down != 0u;
    m->up = m->down = m->left = m->right = {};
}

void CreatureMenu::close() { m->open = m->waiting = false; }

bool CreatureMenu::work() { return m->work(); }

void CreatureMenu::draw() { m->draw(); }

void CreatureMenu::drawNote(const std::string &text, bool right)
{
    Impl &i = *m;
    if (!i.open)
    {
        i.scale = Impl::fitting();
        i.letters.setScale(i.scale);
    }
    const float size = 19.0f, pad = 12.0f * i.scale, wide = i.letters.width(text, Letters::Plain, size) + 2.0f * pad, high = size * i.scale + 2.0f * pad * 0.7f, gap = 16.0f * i.scale;
    // The menu covers the left.
    const Rectangle area{std::round(right || i.open ? static_cast<float>(GetScreenWidth()) - wide - gap : gap), std::round(gap), std::round(wide), std::round(high)};
    i.fill(area, 7.0f * i.scale, kNote);
    i.write(text, Letters::Plain, size, area.x + pad, area, kText);
}
