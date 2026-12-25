#include "creature_pace.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
    using Clock = CreaturePace::Clock;
    double toMs(Clock::time_point t) { return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count(); }

#if defined(_WIN32)
    // From d3dkmthk.h of the driver kit. gdi32.dll has these functions; the normal headers do not.
    struct OpenAdapter { HDC dc; UINT adapter; LUID luid; UINT source; };
    struct WaitForBlank { UINT adapter; UINT device; UINT source; };
    struct CloseAdapter { UINT adapter; };
    template <typename T>
    T entry(const char *name)
    {
        const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        return gdi ? reinterpret_cast<T>(GetProcAddress(gdi, name)) : nullptr;
    }
#endif
}

struct CreaturePace::Impl
{
    // The monitor's refreshes: when one of them began and how long each lasts, in ms. 0 while that is not known.
    std::mutex mutex;
    double anchor = 0.0, period = 0.0;

    double delay = 6.0;         // from the blank to the moment a picture should be ready
    int late = 0, counted = 0;  // pictures that were not, among the last ones
    double latest = 0.0;
    double lean = 0.0;          // keeps a picture that is due right at a refresh on the same side of it

#if defined(_WIN32)
    HMONITOR monitor = nullptr;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* high resolution */, TIMER_ALL_ACCESS);
    std::thread listener;
    std::atomic<bool> stop{false};

    void listen(const wchar_t *device)
    {
        const auto open = entry<LONG(WINAPI *)(OpenAdapter *)>("D3DKMTOpenAdapterFromHdc");
        const auto wait = entry<LONG(WINAPI *)(const WaitForBlank *)>("D3DKMTWaitForVerticalBlankEvent");
        const auto close = entry<LONG(WINAPI *)(const CloseAdapter *)>("D3DKMTCloseAdapter");
        const HDC dc = CreateDCW(device, device, nullptr, nullptr);
        OpenAdapter adapter{dc};
        const bool opened = dc && open && wait && close && open(&adapter) == 0;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        double length = 0.0;
        if (EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
            length = 1000.0 / mode.dmDisplayFrequency;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        double began = 0.0, error = 0.0;
        int seen = 0;
        while (opened && length > 0.0 && !stop.load(std::memory_order_relaxed))
        {
            const WaitForBlank blank{adapter.adapter, 0, adapter.source};
            if (wait(&blank) != 0)
            {
                { std::lock_guard lock(mutex); period = 0.0; }
                Sleep(100); // the monitor is off, for example
                seen = 0;
                continue;
            }
            const double now = toMs(Clock::now());
            const double passed = seen ? std::round((now - began) / length) : 0.0;
            const double off = seen ? now - (began + passed * length) : 0.0;
            if (seen && passed < 1.0)
                continue;
            if (!seen)
                began = now, error = 0.0;
            else
            {
                // Follows slowly: a single late answer says nothing about the monitor.
                const double part = seen < 100 ? 0.1 : 0.02;
                began += passed * length + part * off;
                if (passed <= 4.0)
                    length += part * part * 0.25 * off;
                error += 0.02 * (std::fabs(off) - error);
            }
            ++seen;
            // With a variable refresh rate the monitor waits for the pictures, and there is nothing to follow.
            std::lock_guard lock(mutex);
            anchor = began;
            period = seen > 200 && error < 0.12 * length ? length : 0.0;
        }
        if (opened)
        {
            const CloseAdapter done{adapter.adapter};
            close(&done);
        }
        if (dc)
            DeleteDC(dc);
        std::lock_guard lock(mutex);
        period = 0.0;
    }

    void end()
    {
        stop = true;
        if (listener.joinable())
            listener.join();
        stop = false;
    }

    void sleepUntil(double when)
    {
        // The timer wakes up within about half a millisecond. The rest is waited out.
        const double left = when - toMs(Clock::now());
        if (left > 0.8 && timer)
        {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>((left - 0.7) * 10000.0);
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 50);
        }
        while (toMs(Clock::now()) < when)
            YieldProcessor();
    }
#else
    void end() {}
    void sleepUntil(double when)
    {
        std::this_thread::sleep_until(Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(when))));
    }
#endif
};

CreaturePace::CreaturePace() : m(std::make_unique<Impl>()) {}

CreaturePace::~CreaturePace()
{
    m->end();
#if defined(_WIN32)
    if (m->timer)
        CloseHandle(m->timer);
#endif
}

void CreaturePace::follow(void *window)
{
#if defined(_WIN32)
    const HMONITOR here = MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST);
    if (!here || here == m->monitor)
        return;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(here, &info))
        return;
    m->end();
    m->monitor = here;
    m->listener = std::thread([impl = m.get(), info]() { impl->listen(info.szDevice); });
#else
    (void)window;
#endif
}

void CreaturePace::wait(Clock::time_point blank)
{
    Impl &i = *m;
    const double due = toMs(blank), took = toMs(Clock::now()) - due;
    // After a pause, or while loading, there is nothing to keep even.
    if (took < 0.0 || took > 16.0)
        return;
    // Slower computers need longer for a picture. One late picture is chance, several are not.
    i.latest = std::max(i.latest, took);
    i.late += took > i.delay;
    if (i.late >= 3 && i.delay < 12.0)
        i.delay += 1.0, i.late = i.counted = 0, i.latest = 0.0;
    else if (++i.counted >= 1800)
    {
        if (i.latest < i.delay - 2.5 && i.delay > 4.0)
            i.delay -= 1.0;
        i.late = i.counted = 0, i.latest = 0.0;
    }

    double when = due + i.delay, anchor, period;
    {
        std::lock_guard lock(i.mutex);
        anchor = i.anchor, period = i.period;
    }
    if (period > 0.0)
    {
        // The middle between two refreshes is the farthest from both.
        const double place = (when - anchor) / period + i.lean, refresh = std::floor(place);
        i.lean = place - refresh < 0.5 ? 0.15 : -0.15;
        // If that has passed, the picture still reaches the same refresh. On a slow monitor the middle can be so late
        // that waiting for it would take the next picture's time.
        when = std::min(anchor + (refresh + 0.5) * period, due + 12.0);
    }
    i.sleepUntil(when);
}

void creature_pace::hurry()
{
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
}
