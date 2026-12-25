#pragma once

#include "iop_cpu.h"

#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Suspended,
        Dead,
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        int wakeupCount = 0;
        // The emulator ended this thread's slice although the thread could still run. The IOP kernel does
        // not time-slice: such a thread keeps the CPU until it blocks or a higher-priority thread becomes
        // ready, and with interrupts suspended (CpuSuspendIntr) not even that can preempt it.
        bool sliceEnded = false;
        bool sliceEndedWithInterruptsOff = false;
    };

    // A handler that a module wants called at a given time (SetAlarm).
    struct IopAlarm
    {
        uint64_t cycle = 0;
        uint32_t handler = 0;
        uint32_t argument = 0;
        uint32_t gp = 0;
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        void reset();

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        // A thread that runs one function for the emulator, standing in for a module's own server thread.
        // Returns its id, or 0 without memory for a stack; endCall removes it.
        [[nodiscard]] int startCall(uint32_t function, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t gp, uint32_t priority);
        void endCall(int id);

        void sleepCurrent(IopCpuState &cpu);
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextWakeCycle(uint64_t fallback) const;
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);

        // The caller runs the handler of each alarm that is due. A handler returns the number of cycles until
        // it wants to be called again, or 0.
        [[nodiscard]] uint64_t nextAlarmCycle() const noexcept { return m_alarms.empty() ? UINT64_MAX : m_alarms.front().cycle; }
        [[nodiscard]] std::optional<IopAlarm> takeDueAlarm(uint64_t currentCycle);
        void repeatAlarm(IopAlarm alarm, uint32_t cycles);

        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }
        [[nodiscard]] bool inThread() const noexcept { return m_currentThread != nullptr; }
        // Priority of the thread now running, or -1 outside any thread.
        [[nodiscard]] int currentPriority() const noexcept
        {
            return m_currentThread != nullptr ? static_cast<int>(m_currentThread->priority) : -1;
        }
        // Whether a thread that would run before one of `priority` is ready (lower value = more urgent;
        // without time-slicing an equal-priority thread that already runs keeps the CPU).
        [[nodiscard]] bool hasReadyAtOrAbove(int priority) const noexcept;
        // Whether the emulator stopped a thread mid-run while it held interrupts off (CpuSuspendIntr).
        [[nodiscard]] bool hasCriticalSectionInProgress() const noexcept;
        // Whether a WaitEventFlag / WaitSema issued now could return without blocking (unknown IDs count as
        // ready so the regular import reports the error).
        [[nodiscard]] bool eventFlagReady(int id, uint32_t bits, uint32_t mode) const;
        [[nodiscard]] bool semaphoreReady(int id) const;

    private:
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        void wakeOneSemaphore(int id);
        void insertAlarm(const IopAlarm &alarm);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);

        IopMemory &m_memory;
        std::map<int, IopThread> m_threads;
        // Set whenever a thread may have become Dead; endTimeslice runs every slice and must not walk all threads.
        bool m_maybeDeadThreads = false;
        std::map<int, Semaphore> m_semaphores;
        std::map<int, EventFlag> m_eventFlags;
        std::vector<IopAlarm> m_alarms; // the earliest first
        uint32_t m_nextThreadId = 1;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        IopThread *m_currentThread = nullptr;
    };
}
