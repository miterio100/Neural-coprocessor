// Create and retain the neural D3D12 device before the game's first device.
// The custom ReShade pre-device callback supplies the game's real adapter and
// the original D3D12CreateDevice trampoline, so this code never creates a
// DXGI factory from inside ReShade's D3D12CreateDevice redirect.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <cstdio>
#include <cwchar>

#include "early_preclaim.hpp"
#include "diag.hpp"

namespace mgpu { HMODULE module_handle(); }

namespace mgpu::early_preclaim
{
namespace
{
    enum : LONG { CLAIM_PENDING = 0, CLAIM_BUSY = 1, CLAIM_OK = 2, CLAIM_FAILED = 3, CLAIM_DISABLED = 4 };
    using create_fn = HRESULT (WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);

    std::atomic<LONG> g_claim_state{CLAIM_PENDING};
    std::atomic<HRESULT> g_claim_hresult{E_PENDING};
    std::atomic<bool> g_reported{false};
    ID3D12Device *g_preclaimed = nullptr; // intentionally retained until process exit
    LUID g_preclaimed_luid{};
    wchar_t g_target[128] = {};

    void read_target_name()
    {
        if (g_target[0] != L'\0') return;
        wcscpy_s(g_target, L"RTX 5080");
        wchar_t path[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(mgpu::module_handle(), path, MAX_PATH * 2);
        if (n == 0 || n >= MAX_PATH * 2) return;
        wchar_t *slash = wcsrchr(path, L'\\');
        if (slash == nullptr) return;
        slash[1] = L'\0';
        wchar_t ini[MAX_PATH * 2] = {};
        _snwprintf_s(ini, _countof(ini), _TRUNCATE, L"%lsmgpu.ini", path);
        GetPrivateProfileStringW(L"MGPU", L"PreclaimNeuralAdapter", L"RTX 5080",
                                 g_target, _countof(g_target), ini);
    }

    bool disabled_target()
    {
        return g_target[0] == L'\0' || _wcsicmp(g_target, L"off") == 0 ||
               _wcsicmp(g_target, L"none") == 0 || _wcsicmp(g_target, L"0") == 0;
    }

    bool desc_matches(const wchar_t *desc, const wchar_t *needle)
    {
        if (desc == nullptr || needle == nullptr || needle[0] == L'\0') return false;
        const size_t n = wcslen(needle);
        for (const wchar_t *p = desc; *p != L'\0'; ++p)
            if (_wcsnicmp(p, needle, n) == 0) return true;
        return false;
    }

    void claim_neural_device(IUnknown *game_adapter, create_fn create)
    {
        LONG expected = CLAIM_PENDING;
        if (!g_claim_state.compare_exchange_strong(expected, CLAIM_BUSY, std::memory_order_acq_rel)) return;

        read_target_name();
        char start_line[220] = {};
        snprintf(start_line, sizeof start_line,
                 "[MGPU][P0] ReShade pre-device callback entered for neural adapter '%ls'.", g_target);
        mgpu::diag::info(start_line);
        if (disabled_target())
        {
            g_claim_state.store(CLAIM_DISABLED, std::memory_order_release);
            return;
        }
        if (game_adapter == nullptr || create == nullptr)
        {
            g_claim_hresult.store(E_INVALIDARG, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
            return;
        }

        IDXGIAdapter1 *game_dxgi_adapter = nullptr;
        HRESULT hr = game_adapter->QueryInterface(IID_PPV_ARGS(&game_dxgi_adapter));
        if (FAILED(hr) || game_dxgi_adapter == nullptr)
        {
            g_claim_hresult.store(FAILED(hr) ? hr : E_NOINTERFACE, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
            return;
        }

        // IDXGIAdapter::GetParent returns the factory that created this exact
        // adapter. Reusing it avoids the reentrant CreateDXGIFactory2 call
        // that previously stalled the game's startup.
        IDXGIFactory1 *factory = nullptr;
        hr = game_dxgi_adapter->GetParent(IID_PPV_ARGS(&factory));
        game_dxgi_adapter->Release();
        if (FAILED(hr) || factory == nullptr)
        {
            g_claim_hresult.store(FAILED(hr) ? hr : E_NOINTERFACE, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
            return;
        }

        IDXGIAdapter1 *adapter = nullptr;
        IDXGIAdapter1 *chosen = nullptr;
        DXGI_ADAPTER_DESC1 chosen_desc{};
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE &&
                !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc_matches(desc.Description, g_target))
            {
                chosen = adapter;
                chosen_desc = desc;
                break;
            }
            adapter->Release();
            adapter = nullptr;
        }
        factory->Release();

        if (chosen == nullptr)
        {
            g_claim_hresult.store(DXGI_ERROR_NOT_FOUND, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
            return;
        }

        ID3D12Device *device = nullptr;
        mgpu::diag::info("[MGPU][P0] creating neural D3D12 device through ReShade's original function before the game device.");
        hr = create(chosen, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        chosen->Release();
        if (FAILED(hr) || device == nullptr)
        {
            g_claim_hresult.store(FAILED(hr) ? hr : E_NOINTERFACE, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
            return;
        }

        g_preclaimed_luid = chosen_desc.AdapterLuid;
        g_preclaimed = device;
        g_claim_hresult.store(S_OK, std::memory_order_release);
        g_claim_state.store(CLAIM_OK, std::memory_order_release);
    }
}

void on_pre_device(IUnknown *game_adapter, void *original_create_device)
{
    claim_neural_device(game_adapter, reinterpret_cast<create_fn>(original_create_device));
}

ID3D12Device *device_for(LUID luid)
{
    if (g_claim_state.load(std::memory_order_acquire) != CLAIM_OK || g_preclaimed == nullptr ||
        g_preclaimed_luid.LowPart != luid.LowPart || g_preclaimed_luid.HighPart != luid.HighPart)
        return nullptr;
    g_preclaimed->AddRef();
    return g_preclaimed;
}

void report()
{
    if (g_reported.exchange(true, std::memory_order_acq_rel)) return;
    char line[460];
    const LONG claim = g_claim_state.load(std::memory_order_acquire);
    if (claim == CLAIM_OK)
    {
        snprintf(line, sizeof line, "[MGPU][P0] PRE-DEVICE NEURAL CLAIM succeeded: adapter LUID=0x%08X-0x%08X "
                 "was created through ReShade's original D3D12 entry point before the game's device.",
                 (unsigned)g_preclaimed_luid.HighPart, (unsigned)g_preclaimed_luid.LowPart);
        mgpu::diag::info(line);
    }
    else if (claim == CLAIM_DISABLED)
        mgpu::diag::info("[MGPU][P0] PRE-DEVICE NEURAL CLAIM disabled by mgpu.ini");
    else
    {
        read_target_name();
        const HRESULT hr = g_claim_hresult.load(std::memory_order_acquire);
        snprintf(line, sizeof line, "[MGPU][P0] PRE-DEVICE NEURAL CLAIM failed for adapter '%ls' (hr=0x%08X).",
                 g_target, (unsigned)hr);
        mgpu::diag::error(line);
    }
}

}

extern "C" __declspec(dllexport) void WINAPI MGPUPreclaimD3D12(IUnknown *game_adapter,
                                                                  void *original_create_device)
{
    mgpu::early_preclaim::on_pre_device(game_adapter, original_create_device);
}
