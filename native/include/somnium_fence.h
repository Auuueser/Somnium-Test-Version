#pragma once

#include <d3d12.h>
#include <cstdint>

namespace somnium {

// Events can still be signalled by an earlier timed-out registration. Only the
// requested fence value proves the allocator or texture is safe to reuse.
inline bool FenceReached(ID3D12Fence* fence, HANDLE event, uint64_t target, DWORD timeoutMs = 2000)
{
    if (!target)
        return true;
    if (!fence || !event)
        return false;
    uint64_t completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX || target == UINT64_MAX)
        return false; // device removed or signal failed
    if (completed >= target)
        return true;
    if (FAILED(fence->SetEventOnCompletion(target, event)))
        return false;
    const auto start = GetTickCount64();
    DWORD remaining = timeoutMs;
    for (;;)
    {
        if (WaitForSingleObject(event, remaining) != WAIT_OBJECT_0)
            return false;
        completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX)
            return false;
        if (completed >= target)
            return true;
        const auto elapsed = GetTickCount64() - start;
        if (elapsed >= timeoutMs)
            return false;
        remaining = timeoutMs - static_cast<DWORD>(elapsed);
    }
}

} // namespace somnium
