#pragma once

#include <cstdint>
#include <memory>

#include "config.h"

namespace aco
{
struct CpuTweaksStatus
{
    bool enabled{false};
    bool initialized{false};
    bool hybridCpu{false};
    uint32_t pCoreLogicalCount{0};
    uint32_t eCoreLogicalCount{0};
    uint32_t totalLogicalCount{0};
    uint8_t minEfficiencyClass{0};
    uint8_t maxEfficiencyClass{0};

    CpuAffinityMode affinityMode{CpuAffinityMode::Off};
    bool processAffinityApplied{false};
    uint32_t renderThreadsPinned{0};

    bool powerThrottlingRequested{false};
    bool processPowerThrottlingDisabled{false};
    bool processPowerThrottlingIgnoreTimer{false};
    uint32_t renderThreadsPowerThrottlingDisabled{0};

    uint32_t requestedTimerResolutionUs{0};
    double actualTimerResolutionUs{0.0};
    const char* timerBackend{"none"};
    bool timerResolutionActive{false};

    ProcessPriorityMode requestedPriority{ProcessPriorityMode::Normal};
    bool priorityApplied{false};

    bool mmcssRequested{false};
    bool mmcssAvailable{false};
    bool mmcssActive{false};
    uint32_t mmcssRegisteredThreads{0};

    uint32_t requestedMinWorkingSetMb{0};
    uint64_t totalPhysicalRamMb{0};
    uint64_t appliedMinWorkingSetMb{0};
    bool workingSetApplied{false};
    DWORD workingSetError{0};
    const char* workingSetState{"off"};
};

class CpuTweaks
{
public:
    CpuTweaks();
    ~CpuTweaks();

    CpuTweaks(const CpuTweaks&) = delete;
    CpuTweaks& operator=(const CpuTweaks&) = delete;

    void Initialize(const ModConfig& config);
    // Called on Present/immediate thread (isPresentThread=true) and TAA ExecuteCommandList
    // worker threads (isPresentThread=false). Fast thread-local path (<1 ns after first call).
    void ApplyToRenderThread(bool isPresentThread);
    void Shutdown(bool processDetaching);

    CpuTweaksStatus Status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace aco
