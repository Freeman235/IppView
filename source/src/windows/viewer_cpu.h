#pragma once

#include "win_handle.h"
#include <algorithm>
#include <chrono>
#include <bit>
#include <vector>

namespace ippview::viewer {

// The sustained reference on the 24-thread test machine is 0.96 core.
// The job API uses hundredths of a percent of the entire machine.
constexpr DWORD viewerCpuRate(DWORD processors) {
    return std::max<DWORD>(1, 400 * 24 / std::max<DWORD>(1, processors));
}
static_assert(viewerCpuRate(24) == 400 && viewerCpuRate(8) == 1200 && viewerCpuRate(32) == 300);

inline JOBOBJECT_CPU_RATE_CONTROL_INFORMATION viewerQuota(DWORD processors, bool interacting) {
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cap{};
    cap.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
    const DWORD full = viewerCpuRate(processors);
    cap.CpuRate = interacting ? full : std::max<DWORD>(1, full * 2 / 3);
    return cap;
}

struct ViewerCpuBudget {
    WinHandle job;
    DWORD processors{}, rate{}, error{}, allowed{};

    // Reuse the existing job. Do not change affinity, wake a polling thread,
    // or reprogram the scheduler for every pointer message.
    void setInteractive(bool active) {
        if (!rate) return;
        auto cap = viewerQuota(processors, active);
        if (cap.CpuRate == rate) return;
        if (SetInformationJobObject(job.get(), JobObjectCpuRateControlInformation, &cap, sizeof(cap)))
            rate = cap.CpuRate;
        else error = GetLastError();
    }
};


// Select at most one thread per physical core when possible. The caller's
// existing processor mask is an upper bound even inside another job.
inline DWORD_PTR viewerProcessor(DWORD_PTR exclude = 0) {
    DWORD_PTR allowed{}, system{};
    const DWORD_PTR current = DWORD_PTR{1} << GetCurrentProcessorNumber();
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) || !allowed) return current;
    if (exclude) allowed &= ~exclude;
    if (!allowed) return 0;
    const DWORD_PTR fallback = (allowed & current) ? current : allowed & (~allowed + 1);
    if (std::has_single_bit(allowed) || GetActiveProcessorGroupCount() != 1) return fallback;
    DWORD bytes{};
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (!bytes || bytes > 1024 * 1024) return fallback;
    std::vector<BYTE> data(bytes);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
        reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &bytes)) return fallback;
    DWORD_PTR preferred{};
    BYTE best = 0;
    for (DWORD offset = 0; offset < bytes;) {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.data() + offset);
        if (!info->Size || info->Size > bytes - offset) break;
        offset += info->Size;
        const auto& core = info->Processor;
        if (!core.GroupCount || core.EfficiencyClass < best || !(core.GroupMask[0].Mask & allowed) ||
            (core.GroupMask[0].Mask & exclude)) continue;
        if (core.EfficiencyClass > best) preferred = 0;
        best = core.EfficiencyClass;
        const DWORD_PTR usable = core.GroupMask[0].Mask & allowed;
        preferred |= usable & (~usable + 1);
        if (usable & current) preferred |= current;
    }
    if (!preferred || (preferred & current)) return fallback;
    // Spread independent viewer instances across eligible cores.
    for (auto skip = (GetCurrentProcessId() >> 2) % std::popcount(preferred); skip; --skip)
        preferred &= preferred - 1;
    return preferred & (~preferred + 1);
}

// Initialized once on the main thread before any viewer workers are started.
// Command-line utilities (including offline probes) retain their normal policy.
inline bool viewerCpuLimited{};
inline bool viewerDualCore{};
inline bool viewerParallelPreview() noexcept { return viewerDualCore; }

inline ViewerCpuBudget limitViewerCpu() {
    ViewerCpuBudget budget;
    budget.processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!budget.processors) {
        budget.error = GetLastError();
        return budget;
    }
    const DWORD_PTR cpu = viewerProcessor();
    const DWORD_PTR peer = budget.processors >= 4 ? viewerProcessor(cpu) : 0;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    auto& basic = limits.BasicLimitInformation;
    basic.LimitFlags = JOB_OBJECT_LIMIT_AFFINITY | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
    basic.Affinity = cpu | peer;

    // Keep background work below the interactive budget.
    auto cap = viewerQuota(budget.processors, false);
    budget.job.reset(CreateJobObjectW(nullptr, nullptr));
    if (budget.job &&
        SetInformationJobObject(budget.job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
        SetInformationJobObject(budget.job.get(), JobObjectCpuRateControlInformation, &cap, sizeof(cap)) &&
        AssignProcessToJobObject(budget.job.get(), GetCurrentProcess())) {
        budget.rate = cap.CpuRate;
    } else {
        // A parent job can forbid nesting. Never widen affinity without a quota.
        budget.error = GetLastError();
        budget.job.reset();
        SetProcessAffinityMask(GetCurrentProcess(), cpu);
    }
    DWORD_PTR active{}, system{};
    if (GetProcessAffinityMask(GetCurrentProcess(), &active, &system))
        budget.allowed = static_cast<DWORD>(std::popcount(active));
    viewerCpuLimited = true;
    viewerDualCore = budget.rate && budget.allowed == 2;
    return budget;
}

// At decode checkpoints keep the worker below the kernel cap so pointer input
// can run throughout a long scan. No polling loop or permanent timer thread.
inline void yieldDecodeSlice() {
    if (!viewerCpuLimited) return;
    using namespace std::chrono;
    const auto now = steady_clock::now();
    thread_local auto next = now + milliseconds(10);
    if (now < next) return;
    // A preempted or I/O-bound worker has already yielded its slice.
    if (now - next < milliseconds(4)) {
        thread_local WinHandle timer(CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE));
        LARGE_INTEGER due{};
        due.QuadPart = -25000;
        if (timer && SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer.get(), 10);
        else Sleep(2);
    }
    next = steady_clock::now() + milliseconds(10);
}

} // namespace ippview::viewer
