#include "cpu_tweaks.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "logger.h"

namespace aco
{
namespace
{
// Dynamic Win32/NT/MMCSS API signatures (zero static imports from avrt.dll / winmm.dll / ntdll.dll).
using GetSystemCpuSetInformationFn = BOOL(WINAPI*)(
    PSYSTEM_CPU_SET_INFORMATION Information,
    ULONG BufferLength,
    PULONG ReturnedLength,
    HANDLE Process,
    ULONG Flags);
using SetThreadSelectedCpuSetsFn = BOOL(WINAPI*)(
    HANDLE Thread,
    const ULONG* CpuSetIds,
    ULONG CpuSetIdCount);
using SetProcessDefaultCpuSetsFn = BOOL(WINAPI*)(
    HANDLE Process,
    const ULONG* CpuSetIds,
    ULONG CpuSetIdCount);
using SetProcessInformationFn = BOOL(WINAPI*)(
    HANDLE hProcess,
    PROCESS_INFORMATION_CLASS ProcessInformationClass,
    LPVOID ProcessInformation,
    DWORD ProcessInformationSize);
using SetThreadInformationFn = BOOL(WINAPI*)(
    HANDLE hThread,
    THREAD_INFORMATION_CLASS ThreadInformationClass,
    LPVOID ThreadInformation,
    DWORD ThreadInformationSize);
using SetProcessWorkingSetSizeExFn = BOOL(WINAPI*)(
    HANDLE hProcess,
    SIZE_T dwMinimumWorkingSetSize,
    SIZE_T dwMaximumWorkingSetSize,
    DWORD Flags);

using NtSetTimerResolutionFn = LONG(NTAPI*)(
    ULONG DesiredResolution,
    BOOLEAN SetResolution,
    PULONG CurrentResolution);

using TimeBeginPeriodFn = UINT(WINAPI*)(UINT uPeriod);
using TimeEndPeriodFn = UINT(WINAPI*)(UINT uPeriod);

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR TaskName, LPDWORD TaskIndex);
using AvSetMmThreadPriorityFn = BOOL(WINAPI*)(HANDLE AvrtHandle, int Priority);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE AvrtHandle);

constexpr ULONG kPowerThrottlingVersion = 1u;
constexpr ULONG kProcPowerThrottlingExecSpeed = 0x1u;
constexpr ULONG kProcPowerThrottlingIgnoreTimer = 0x4u;
constexpr ULONG kThreadPowerThrottlingExecSpeed = 0x1u;
constexpr int kAvrtPriorityHigh = 1; // AVRT_PRIORITY_HIGH

struct PowerThrottlingStateAbi
{
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};

template <typename Fn>
Fn ResolveOptional(HMODULE mod, const char* name)
{
    if (!mod)
        return nullptr;
    return reinterpret_cast<Fn>(GetProcAddress(mod, name));
}

struct MmcssRegistry
{
    struct Entry
    {
        HANDLE handle{};
        DWORD ownerTid{};
    };

    std::mutex mutex;
    AvRevertMmThreadCharacteristicsFn pfnRevert{};
    std::vector<Entry> activeHandles;
    uint32_t revertedCount{0};

    void Register(HANDLE handle, DWORD ownerTid)
    {
        if (!handle)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        activeHandles.push_back(Entry{handle, ownerTid});
    }

    void RevertOne(HANDLE handle)
    {
        if (!handle)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        auto it = std::find_if(activeHandles.begin(), activeHandles.end(), [&](const Entry& e) {
            return e.handle == handle;
        });
        if (it == activeHandles.end())
            return;
        const DWORD ownerTid = it->ownerTid;
        activeHandles.erase(it);
        // AvRevertMmThreadCharacteristics must only be called from the thread that registered the handle.
        if (pfnRevert && ownerTid == GetCurrentThreadId())
        {
            if (pfnRevert(handle))
                ++revertedCount;
        }
    }

    uint32_t RevertAllAndDisable()
    {
        std::lock_guard<std::mutex> lock(mutex);
        const DWORD currentTid = GetCurrentThreadId();
        uint32_t count = 0;
        if (pfnRevert)
        {
            for (const Entry& entry : activeHandles)
            {
                // Only revert handles owned by this thread; handles from other threads (e.g. during
                // ExitProcess called from a non-Present thread) are cleaned up safely by the OS on exit.
                if (entry.handle && entry.ownerTid == currentTid)
                {
                    if (pfnRevert(entry.handle))
                        ++count;
                }
            }
        }
        activeHandles.clear();
        pfnRevert = nullptr;
        revertedCount += count;
        return count;
    }
};

struct MmcssThreadGuard
{
    std::weak_ptr<MmcssRegistry> registry;
    HANDLE handle{};

    void Reset()
    {
        if (handle)
        {
            if (auto reg = registry.lock())
                reg->RevertOne(handle);
            handle = nullptr;
        }
        registry.reset();
    }

    ~MmcssThreadGuard()
    {
        Reset();
    }
};

std::atomic<uint64_t> g_nextCpuTweaksGen{1};
} // namespace

struct CpuTweaks::Impl
{
    std::mutex mutex;
    std::atomic<uint64_t> activeGen{0};
    std::atomic<bool> firstFrameLogged{false};

    ModConfig config{};
    CpuTweaksStatus status{};

    std::vector<ULONG> pCoreCpuSetIds;

    // Dynamically resolved kernel32 / ntdll / winmm / avrt symbols.
    GetSystemCpuSetInformationFn pfnGetSystemCpuSetInformation{};
    SetThreadSelectedCpuSetsFn pfnSetThreadSelectedCpuSets{};
    SetProcessDefaultCpuSetsFn pfnSetProcessDefaultCpuSets{};
    SetProcessInformationFn pfnSetProcessInformation{};
    SetThreadInformationFn pfnSetThreadInformation{};
    SetProcessWorkingSetSizeExFn pfnSetProcessWorkingSetSizeEx{};

    NtSetTimerResolutionFn pfnNtSetTimerResolution{};
    bool ntTimerActive{false};
    ULONG ntTimerDesired100ns{0};

    HMODULE winmmModule{};
    TimeBeginPeriodFn pfnTimeBeginPeriod{};
    TimeEndPeriodFn pfnTimeEndPeriod{};
    bool winmmTimerActive{false};

    DWORD originalPriorityClass{0};
    bool priorityChanged{false};

    HMODULE avrtModule{};
    AvSetMmThreadCharacteristicsWFn pfnAvSetMmThreadCharacteristicsW{};
    AvSetMmThreadPriorityFn pfnAvSetMmThreadPriority{};
    std::shared_ptr<MmcssRegistry> mmcssRegistry;

    void ResolveOsApis()
    {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        pfnGetSystemCpuSetInformation =
            ResolveOptional<GetSystemCpuSetInformationFn>(kernel32, "GetSystemCpuSetInformation");
        pfnSetThreadSelectedCpuSets =
            ResolveOptional<SetThreadSelectedCpuSetsFn>(kernel32, "SetThreadSelectedCpuSets");
        pfnSetProcessDefaultCpuSets =
            ResolveOptional<SetProcessDefaultCpuSetsFn>(kernel32, "SetProcessDefaultCpuSets");
        pfnSetProcessInformation =
            ResolveOptional<SetProcessInformationFn>(kernel32, "SetProcessInformation");
        pfnSetThreadInformation =
            ResolveOptional<SetThreadInformationFn>(kernel32, "SetThreadInformation");
        pfnSetProcessWorkingSetSizeEx =
            ResolveOptional<SetProcessWorkingSetSizeExFn>(kernel32, "SetProcessWorkingSetSizeEx");

        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        pfnNtSetTimerResolution =
            ResolveOptional<NtSetTimerResolutionFn>(ntdll, "NtSetTimerResolution");
    }

    void DetectTopology()
    {
        pCoreCpuSetIds.clear();
        status.hybridCpu = false;
        status.pCoreLogicalCount = 0;
        status.eCoreLogicalCount = 0;
        status.totalLogicalCount = 0;
        status.minEfficiencyClass = 0;
        status.maxEfficiencyClass = 0;

        if (!pfnGetSystemCpuSetInformation)
            return;

        ULONG needed = 0;
        pfnGetSystemCpuSetInformation(nullptr, 0, &needed, GetCurrentProcess(), 0);
        if (needed == 0)
            return;

        std::vector<uint8_t> buffer(needed);
        if (!pfnGetSystemCpuSetInformation(
                reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
                needed, &needed, GetCurrentProcess(), 0))
        {
            return;
        }

        struct CpuSetEntry
        {
            ULONG id;
            uint8_t effClass;
        };
        std::vector<CpuSetEntry> entries;
        uint8_t minEff = 255;
        uint8_t maxEff = 0;

        ULONG offset = 0;
        while (offset + sizeof(ULONG) * 2 <= needed)
        {
            const auto* info =
                reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
            if (info->Size == 0 || offset + info->Size > needed)
                break;
            if (info->Type == CpuSetInformation)
            {
                const uint8_t eff = info->CpuSet.EfficiencyClass;
                entries.push_back(CpuSetEntry{info->CpuSet.Id, eff});
                minEff = std::min(minEff, eff);
                maxEff = std::max(maxEff, eff);
            }
            offset += info->Size;
        }

        if (entries.empty())
            return;

        status.totalLogicalCount = static_cast<uint32_t>(entries.size());
        status.minEfficiencyClass = minEff;
        status.maxEfficiencyClass = maxEff;

        if (maxEff > minEff)
        {
            status.hybridCpu = true;
            for (const CpuSetEntry& entry : entries)
            {
                if (entry.effClass == maxEff)
                    pCoreCpuSetIds.push_back(entry.id);
                else
                    ++status.eCoreLogicalCount;
            }
            status.pCoreLogicalCount = static_cast<uint32_t>(pCoreCpuSetIds.size());
        }
        else
        {
            status.hybridCpu = false;
            status.pCoreLogicalCount = status.totalLogicalCount;
            status.eCoreLogicalCount = 0;
        }
    }

    void ApplyProcessPowerThrottling()
    {
        if (!config.cpuDisablePowerThrottling || !pfnSetProcessInformation)
            return;

        PowerThrottlingStateAbi state{};
        state.Version = kPowerThrottlingVersion;
        state.ControlMask = kProcPowerThrottlingExecSpeed | kProcPowerThrottlingIgnoreTimer;
        state.StateMask = 0;

        if (pfnSetProcessInformation(
                GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)))
        {
            status.processPowerThrottlingDisabled = true;
            status.processPowerThrottlingIgnoreTimer = true;
            return;
        }

        // Fallback for older Windows 10 builds that do not accept IGNORE_TIMER_RESOLUTION (0x4).
        state.ControlMask = kProcPowerThrottlingExecSpeed;
        state.StateMask = 0;
        if (pfnSetProcessInformation(
                GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)))
        {
            status.processPowerThrottlingDisabled = true;
            status.processPowerThrottlingIgnoreTimer = false;
        }
    }

    void ApplyTimerResolution()
    {
        if (config.cpuTimerResolutionUs == 0)
            return;

        const uint32_t clampedUs = std::clamp<uint32_t>(config.cpuTimerResolutionUs, 500u, 1000u);
        status.requestedTimerResolutionUs = clampedUs;

        if (pfnNtSetTimerResolution)
        {
            const ULONG desired100ns = clampedUs * 10u;
            ULONG actual100ns = 0;
            const LONG ntStatus = pfnNtSetTimerResolution(desired100ns, TRUE, &actual100ns);
            if (ntStatus >= 0)
            {
                ntTimerActive = true;
                ntTimerDesired100ns = desired100ns;
                status.timerResolutionActive = true;
                status.timerBackend = "ntdll";
                status.actualTimerResolutionUs = static_cast<double>(actual100ns) / 10.0;
                return;
            }
        }

        // Fallback to winmm.dll timeBeginPeriod(1) loaded dynamically.
        winmmModule = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (winmmModule)
        {
            pfnTimeBeginPeriod = ResolveOptional<TimeBeginPeriodFn>(winmmModule, "timeBeginPeriod");
            pfnTimeEndPeriod = ResolveOptional<TimeEndPeriodFn>(winmmModule, "timeEndPeriod");
            if (pfnTimeBeginPeriod && pfnTimeBeginPeriod(1u) == 0u)
            {
                winmmTimerActive = true;
                status.timerResolutionActive = true;
                status.timerBackend = "winmm";
                status.actualTimerResolutionUs = 1000.0;
            }
        }
    }

    void ApplyProcessPriority()
    {
        status.requestedPriority = config.cpuProcessPriority;
        if (config.cpuProcessPriority == ProcessPriorityMode::Normal)
            return;

        const DWORD targetClass =
            (config.cpuProcessPriority == ProcessPriorityMode::High)
                ? HIGH_PRIORITY_CLASS
                : ABOVE_NORMAL_PRIORITY_CLASS;

        originalPriorityClass = GetPriorityClass(GetCurrentProcess());
        if (SetPriorityClass(GetCurrentProcess(), targetClass))
        {
            priorityChanged = true;
            status.priorityApplied = true;
        }
    }

    void ApplyWorkingSetHint()
    {
        status.requestedMinWorkingSetMb = config.cpuMinWorkingSetMb;
        status.workingSetApplied = false;
        status.appliedMinWorkingSetMb = 0;
        status.workingSetError = 0;
        status.workingSetState = "off";

        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem))
            status.totalPhysicalRamMb = mem.ullTotalPhys / (1024ull * 1024ull);

        if (config.cpuMinWorkingSetMb == 0)
            return;

        constexpr uint64_t kMinRamBytesForHint = 32ull * 1024ull * 1024ull * 1024ull;
        if (mem.ullTotalPhys < kMinRamBytesForHint)
        {
            status.workingSetState = "skipped_low_ram";
            return;
        }
        if (!pfnSetProcessWorkingSetSizeEx)
        {
            status.workingSetState = "api_unavailable";
            return;
        }

        const uint64_t reqBytes = static_cast<uint64_t>(config.cpuMinWorkingSetMb) * 1024ull * 1024ull;
        // Soft safety clamp to <= 25% of physical RAM (on 64 GB -> 16 GB cap, so 8192 MB passes untouched).
        const uint64_t minBytes = std::min<uint64_t>(reqBytes, mem.ullTotalPhys / 4ull);
        const uint64_t maxBytes = std::max<uint64_t>(minBytes * 2ull, mem.ullTotalPhys / 2ull);

        // QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE keeps both limits soft:
        // Windows prefers keeping pages resident in RAM without hard-capping max or risking OOM/startup failure.
        constexpr DWORD kSoftFlags =
            QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE;
        if (pfnSetProcessWorkingSetSizeEx(
                GetCurrentProcess(),
                static_cast<SIZE_T>(minBytes),
                static_cast<SIZE_T>(maxBytes),
                kSoftFlags))
        {
            status.workingSetApplied = true;
            status.appliedMinWorkingSetMb = minBytes / (1024ull * 1024ull);
            status.workingSetState = "soft";
        }
        else
        {
            status.workingSetError = GetLastError();
            status.workingSetState = "denied";
        }
    }

    void PrepareMmcss()
    {
        status.mmcssRequested = config.cpuEnableMmcss;
        if (!config.cpuEnableMmcss)
            return;

        avrtModule = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!avrtModule)
            return;

        pfnAvSetMmThreadCharacteristicsW =
            ResolveOptional<AvSetMmThreadCharacteristicsWFn>(avrtModule, "AvSetMmThreadCharacteristicsW");
        pfnAvSetMmThreadPriority =
            ResolveOptional<AvSetMmThreadPriorityFn>(avrtModule, "AvSetMmThreadPriority");
        auto pfnRevert =
            ResolveOptional<AvRevertMmThreadCharacteristicsFn>(avrtModule, "AvRevertMmThreadCharacteristics");

        if (pfnAvSetMmThreadCharacteristicsW && pfnRevert)
        {
            mmcssRegistry = std::make_shared<MmcssRegistry>();
            mmcssRegistry->pfnRevert = pfnRevert;
            status.mmcssAvailable = true;
        }
    }

    std::string FormatStatusLine(const char* stage, DWORD presentTid = 0) const
    {
        std::ostringstream out;
        out << "CPU_TWEAKS_APPLIED stage=" << stage
            << " enabled=" << (status.enabled ? 1 : 0);
        if (!status.enabled)
            return out.str();

        out << " hybrid=" << (status.hybridCpu ? 1 : 0)
            << " pCores=" << status.pCoreLogicalCount
            << " eCores=" << status.eCoreLogicalCount
            << " totalLogical=" << status.totalLogicalCount
            << " effClass=[" << static_cast<unsigned>(status.minEfficiencyClass)
            << ".." << static_cast<unsigned>(status.maxEfficiencyClass) << ']'
            << " affinity=" << CpuAffinityModeName(status.affinityMode);
        if (status.affinityMode == CpuAffinityMode::Off)
            out << "(off)";
        else if (!status.hybridCpu)
            out << "(skipped_non_hybrid)";
        else if (status.affinityMode == CpuAffinityMode::ProcessPCores)
            out << "(procApplied=" << (status.processAffinityApplied ? 1 : 0) << ')';
        else
            out << "(pinnedThreads=" << status.renderThreadsPinned << ')';

        out << " powerThrottling=";
        if (!status.powerThrottlingRequested)
        {
            out << "untouched";
        }
        else
        {
            out << "proc:"
                << (status.processPowerThrottlingDisabled
                        ? (status.processPowerThrottlingIgnoreTimer ? "off+timer" : "off")
                        : "failed")
                << ",thread:" << (status.renderThreadsPowerThrottlingDisabled > 0 ? "off" : "pending")
                << "(n=" << status.renderThreadsPowerThrottlingDisabled << ')';
        }

        out << " timerUs=";
        if (status.timerResolutionActive)
            out << std::fixed << std::setprecision(1) << status.actualTimerResolutionUs
                << '(' << status.timerBackend << ",req=" << status.requestedTimerResolutionUs << ')';
        else if (status.requestedTimerResolutionUs == 0)
            out << "untouched";
        else
            out << "failed(req=" << status.requestedTimerResolutionUs << ')';

        out << " priority=" << ProcessPriorityModeName(status.requestedPriority)
            << "(applied=" << (status.priorityApplied ? 1 : 0) << ')';

        out << " mmcss=";
        if (!status.mmcssRequested)
            out << "off";
        else if (status.mmcssActive)
            out << "Games:HIGH(threads=" << status.mmcssRegisteredThreads
                << (presentTid ? (",tid=" + std::to_string(presentTid)) : std::string{}) << ')';
        else if (status.mmcssAvailable)
            out << "ready(Games:HIGH)";
        else
            out << "unavailable";

        out << " workingSet=";
        if (status.requestedMinWorkingSetMb == 0)
            out << "off";
        else if (status.workingSetApplied)
            out << status.appliedMinWorkingSetMb << "MB(soft,ram=" << status.totalPhysicalRamMb << "MB)";
        else
            out << status.workingSetState << "(req=" << status.requestedMinWorkingSetMb
                << "MB,ram=" << status.totalPhysicalRamMb << "MB"
                << (status.workingSetError ? (",err=" + std::to_string(status.workingSetError)) : std::string{})
                << ')';

        return out.str();
    }
};

CpuTweaks::CpuTweaks()
    : impl_(std::make_unique<Impl>())
{
}

CpuTweaks::~CpuTweaks()
{
    if (impl_)
        Shutdown(false);
}

void CpuTweaks::Initialize(const ModConfig& config)
{
    std::string initLogLine;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->status.initialized)
            return;

        impl_->config = config;
        impl_->status = CpuTweaksStatus{};
        impl_->status.enabled = config.cpuTweaksEnable;
        impl_->status.initialized = true;
        impl_->status.affinityMode = config.cpuAffinityMode;
        impl_->status.powerThrottlingRequested = config.cpuDisablePowerThrottling;
        impl_->status.requestedTimerResolutionUs = config.cpuTimerResolutionUs;
        impl_->status.requestedPriority = config.cpuProcessPriority;
        impl_->status.mmcssRequested = config.cpuEnableMmcss;
        impl_->firstFrameLogged.store(false, std::memory_order_release);

        if (!config.cpuTweaksEnable)
        {
            impl_->activeGen.store(0, std::memory_order_release);
            initLogLine = impl_->FormatStatusLine("init");
        }
        else
        {
            impl_->ResolveOsApis();
            impl_->DetectTopology();

            if (config.cpuAffinityMode == CpuAffinityMode::ProcessPCores &&
                impl_->status.hybridCpu &&
                !impl_->pCoreCpuSetIds.empty() &&
                impl_->pfnSetProcessDefaultCpuSets)
            {
                impl_->status.processAffinityApplied =
                    impl_->pfnSetProcessDefaultCpuSets(
                        GetCurrentProcess(),
                        impl_->pCoreCpuSetIds.data(),
                        static_cast<ULONG>(impl_->pCoreCpuSetIds.size())) != FALSE;
            }

            impl_->ApplyProcessPowerThrottling();
            impl_->ApplyTimerResolution();
            impl_->ApplyProcessPriority();
            impl_->ApplyWorkingSetHint();
            impl_->PrepareMmcss();

            const uint64_t gen = g_nextCpuTweaksGen.fetch_add(1, std::memory_order_relaxed);
            impl_->activeGen.store(gen, std::memory_order_release);
            initLogLine = impl_->FormatStatusLine("init");
        }
    }

    if (!initLogLine.empty())
        LogInfo(initLogLine);
}

void CpuTweaks::ApplyToRenderThread(bool isPresentThread)
{
    const uint64_t gen = impl_->activeGen.load(std::memory_order_acquire);
    if (gen == 0)
        return;

    thread_local uint64_t t_appliedGen = 0;
    thread_local bool t_presentApplied = false;
    thread_local MmcssThreadGuard t_mmcssGuard{};

    if (t_appliedGen == gen && (!isPresentThread || t_presentApplied))
        return;

    std::string firstFrameLogLine;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->activeGen.load(std::memory_order_relaxed) != gen)
            return;

        const bool firstTimeOnThisThread = (t_appliedGen != gen);
        if (firstTimeOnThisThread)
        {
            // 1. Pin render/TAA thread to P-cores if render-pcores mode is active on a hybrid CPU.
            if (impl_->config.cpuAffinityMode == CpuAffinityMode::RenderPCores &&
                impl_->status.hybridCpu &&
                !impl_->pCoreCpuSetIds.empty() &&
                impl_->pfnSetThreadSelectedCpuSets)
            {
                if (impl_->pfnSetThreadSelectedCpuSets(
                        GetCurrentThread(),
                        impl_->pCoreCpuSetIds.data(),
                        static_cast<ULONG>(impl_->pCoreCpuSetIds.size())))
                {
                    ++impl_->status.renderThreadsPinned;
                }
            }

            // 2. Disable Windows 11 per-thread PowerThrottling on critical render threads.
            if (impl_->config.cpuDisablePowerThrottling && impl_->pfnSetThreadInformation)
            {
                PowerThrottlingStateAbi tState{};
                tState.Version = kPowerThrottlingVersion;
                tState.ControlMask = kThreadPowerThrottlingExecSpeed;
                tState.StateMask = 0;
                if (impl_->pfnSetThreadInformation(
                        GetCurrentThread(), ThreadPowerThrottling, &tState, sizeof(tState)))
                {
                    ++impl_->status.renderThreadsPowerThrottlingDisabled;
                }
            }

            t_appliedGen = gen;
            t_presentApplied = false;
        }

        // 3. Register main Present thread in MMCSS "Games" profile with AVRT_PRIORITY_HIGH.
        if (isPresentThread && !t_presentApplied)
        {
            if (impl_->config.cpuEnableMmcss &&
                impl_->pfnAvSetMmThreadCharacteristicsW &&
                impl_->mmcssRegistry)
            {
                t_mmcssGuard.Reset();
                DWORD taskIndex = 0;
                HANDLE avHandle = impl_->pfnAvSetMmThreadCharacteristicsW(L"Games", &taskIndex);
                if (avHandle)
                {
                    if (impl_->pfnAvSetMmThreadPriority)
                        impl_->pfnAvSetMmThreadPriority(avHandle, kAvrtPriorityHigh);
                    impl_->mmcssRegistry->Register(avHandle, GetCurrentThreadId());
                    t_mmcssGuard.registry = impl_->mmcssRegistry;
                    t_mmcssGuard.handle = avHandle;
                    impl_->status.mmcssActive = true;
                    ++impl_->status.mmcssRegisteredThreads;
                }
            }

            t_presentApplied = true;

            if (!impl_->firstFrameLogged.exchange(true, std::memory_order_acq_rel))
                firstFrameLogLine = impl_->FormatStatusLine("first-frame", GetCurrentThreadId());
        }
    }

    if (!firstFrameLogLine.empty())
        LogInfo(firstFrameLogLine);
}

void CpuTweaks::Shutdown(bool processDetaching)
{
    if (!impl_)
        return;

    impl_->activeGen.store(0, std::memory_order_release);
    if (processDetaching)
        return;

    bool didWork = false;
    bool timerRestored = false;
    uint32_t mmcssReverted = 0;
    bool prioRestored = false;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->status.initialized)
            return;

        didWork = impl_->status.enabled;

        if (impl_->mmcssRegistry)
        {
            mmcssReverted = impl_->mmcssRegistry->RevertAllAndDisable();
            impl_->mmcssRegistry.reset();
        }
        impl_->pfnAvSetMmThreadCharacteristicsW = nullptr;
        impl_->pfnAvSetMmThreadPriority = nullptr;
        if (impl_->avrtModule)
        {
            FreeLibrary(impl_->avrtModule);
            impl_->avrtModule = nullptr;
        }
        impl_->status.mmcssActive = false;

        if (impl_->ntTimerActive && impl_->pfnNtSetTimerResolution)
        {
            ULONG actual = 0;
            if (impl_->pfnNtSetTimerResolution(impl_->ntTimerDesired100ns, FALSE, &actual) >= 0)
                timerRestored = true;
            impl_->ntTimerActive = false;
        }
        if (impl_->winmmTimerActive && impl_->pfnTimeEndPeriod)
        {
            if (impl_->pfnTimeEndPeriod(1u) == 0u)
                timerRestored = true;
            impl_->winmmTimerActive = false;
        }
        impl_->pfnTimeBeginPeriod = nullptr;
        impl_->pfnTimeEndPeriod = nullptr;
        if (impl_->winmmModule)
        {
            FreeLibrary(impl_->winmmModule);
            impl_->winmmModule = nullptr;
        }
        impl_->status.timerResolutionActive = false;

        if (impl_->priorityChanged && impl_->originalPriorityClass != 0)
        {
            prioRestored = (SetPriorityClass(GetCurrentProcess(), impl_->originalPriorityClass) != FALSE);
            impl_->priorityChanged = false;
        }
        impl_->status.priorityApplied = false;
        impl_->status.initialized = false;
    }

    if (didWork)
    {
        std::ostringstream msg;
        msg << "CPU_TWEAKS_SHUTDOWN timerRestored=" << (timerRestored ? 1 : 0)
            << " mmcssReverted=" << mmcssReverted
            << " priorityRestored=" << (prioRestored ? 1 : 0);
        LogInfo(msg.str());
    }
}

CpuTweaksStatus CpuTweaks::Status() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->status;
}
} // namespace aco
