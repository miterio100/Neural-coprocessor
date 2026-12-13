// Create and retain the neural D3D12 device before the game's first device.
#pragma once

#include <windows.h>
#include <d3d12.h>

namespace mgpu::early_preclaim
{
    // Install the D3D12CreateDevice interception from add-on attach, before the
    // game creates its render device. Called only after ReShade accepted us.
    void install();

    // Returns an AddRef'd preclaimed device only when its LUID matches `luid`.
    // The caller owns the returned reference.
    ID3D12Device *device_for(LUID luid);

    // One-shot startup result, written to ReShade.log on the first game device.
    void report();

    // Unregisters a pending loader notification when the module is detached.
    void shutdown();
}
