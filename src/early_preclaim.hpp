// Create and retain the neural D3D12 device before the game's first device.
#pragma once

#include <windows.h>
#include <d3d12.h>

namespace mgpu::early_preclaim
{
    // Called by the custom ReShade pre-device callback with the unwrapped game
    // adapter and original D3D12CreateDevice entry point.
    void on_pre_device(IUnknown *game_adapter, void *original_create_device);

    // Returns an AddRef'd preclaimed device only when its LUID matches `luid`.
    // The caller owns the returned reference.
    ID3D12Device *device_for(LUID luid);

    // One-shot startup result, written to ReShade.log on the first game device.
    void report();

}
