// Reserve the neural adapter before the game's first D3D12 device.
//
// NVIDIA's D3D12 fatbin interop binds to the first live D3D12 device in a
// process. NRCheck on the affected RTX 5080 + RTX 4090 system proved that the
// neural adapter passes only when its device is created first. The regular
// ReShade init_swapchain event is too late, so this module intercepts the
// D3D12CreateDevice export from add-on attach and creates the configured
// neural device before forwarding the game's call. The same device is then
// handed to T3; creating a second device on that adapter would not preserve
// the driver's first-device binding.

#include <windows.h>
#include <winternl.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <utility>

#include "early_preclaim.hpp"
#include "diag.hpp"

#if defined(MGPU_EARLY_PRECLAIM)
#include "safetyhook.hpp"
#endif

namespace mgpu { HMODULE module_handle(); }

namespace mgpu::early_preclaim
{
namespace
{
    enum : LONG { HOOK_MISSING = 0, HOOK_READY = 1, HOOK_FAILED = 2, HOOK_INSTALLING = 3 };
    enum : LONG { CLAIM_PENDING = 0, CLAIM_BUSY = 1, CLAIM_OK = 2, CLAIM_FAILED = 3, CLAIM_DISABLED = 4 };

    std::atomic<LONG> g_hook_state{HOOK_MISSING};
    std::atomic<LONG> g_claim_state{CLAIM_PENDING};
    std::atomic<HRESULT> g_claim_hresult{E_PENDING};
    std::atomic<bool> g_reported{false};
    ID3D12Device *g_preclaimed = nullptr; // held until process exit; T3 takes its own ref
    LUID g_preclaimed_luid{};
    wchar_t g_target[128] = {};
    void *g_loader_cookie = nullptr;
    bool g_loader_notification = false;

#if defined(MGPU_EARLY_PRECLAIM)
    using create_fn = HRESULT (WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    safetyhook::InlineHook g_create_hook{};
    create_fn g_create_trampoline = nullptr;

    // Minimized local declaration of ntdll's loader notification API. The
    // callback touches only already-mapped import code/data and VirtualProtect.
    struct loaded_dll
    {
        ULONG Flags;
        PCUNICODE_STRING FullDllName;
        PCUNICODE_STRING BaseDllName;
        PVOID DllBase;
        ULONG SizeOfImage;
    };
    struct unloaded_dll
    {
        ULONG Flags;
        PCUNICODE_STRING FullDllName;
        PCUNICODE_STRING BaseDllName;
        PVOID DllBase;
        ULONG SizeOfImage;
    };
    union notification_data
    {
        loaded_dll Loaded;
        unloaded_dll Unloaded;
    };
    using notification_fn = VOID (CALLBACK *)(ULONG, const notification_data *, PVOID);
    using register_notification_fn = LONG (NTAPI *)(ULONG, notification_fn, PVOID, PVOID *);
    using unregister_notification_fn = LONG (NTAPI *)(PVOID);

    constexpr ULONG kDllLoaded = 1;
    constexpr ULONG kDllUnloaded = 2;
    constexpr ULONG kNvapiInitialize = 0x0150E828u;
    constexpr ULONG kFatbinSupported = 0x70C07832u;

    void pin_addon()
    {
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&pin_addon), &pinned);
    }

    bool module_is_d3d12(HMODULE module)
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        const wchar_t *base = wcsrchr(path, L'\\');
        base = (base != nullptr) ? base + 1 : path;
        return _wcsicmp(base, L"d3d12.dll") == 0;
    }

    void read_target_name()
    {
        if (g_target[0] != L'\0') return;
        wcscpy_s(g_target, L"RTX 5080"); // this fork's intended neural GPU
        wchar_t path[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(mgpu::module_handle(), path, MAX_PATH * 2);
        if (n == 0 || n >= MAX_PATH * 2) return;
        wchar_t *slash = wcsrchr(path, L'\\');
        if (slash == nullptr) return;
        slash[1] = L'\0';
        wchar_t ini[MAX_PATH * 2] = {};
        _snwprintf_s(ini, _countof(ini), _TRUNCATE, L"%lsmgpu.ini", path);
        wchar_t fallback[128] = L"RTX 5080";
        GetPrivateProfileStringW(L"MGPU", L"PreclaimNeuralAdapter", fallback,
                                 g_target, _countof(g_target), ini);
    }

    bool name_is_disabled(const wchar_t *name)
    {
        return name == nullptr || name[0] == L'\0' || _wcsicmp(name, L"off") == 0 ||
               _wcsicmp(name, L"none") == 0 || _wcsicmp(name, L"0") == 0;
    }

    bool desc_matches(const wchar_t *desc, const wchar_t *needle)
    {
        if (desc == nullptr || needle == nullptr || needle[0] == L'\0') return false;
        const size_t n = wcslen(needle);
        for (const wchar_t *p = desc; *p != L'\0'; ++p)
            if (_wcsnicmp(p, needle, n) == 0) return true;
        return false;
    }

    ID3D12Device *create_preclaimed_device(create_fn create, LUID *out_luid, HRESULT *failure)
    {
        *failure = E_FAIL;
        read_target_name();
        if (name_is_disabled(g_target))
        {
            g_claim_state.store(CLAIM_DISABLED, std::memory_order_release);
            return nullptr;
        }
        IDXGIFactory2 *factory = nullptr;
        // ReShade is already inside its first D3D12CreateDevice redirect when
        // it loads this add-on. In that startup window its CreateDXGIFactory1
        // redirect can return DXGI_ERROR_INVALID_CALL, while Factory2 is the
        // path ReShade itself uses successfully. Use the same factory entry
        // point here so adapter enumeration works during the preclaim.
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (FAILED(hr) || factory == nullptr)
        {
            *failure = FAILED(hr) ? hr : E_NOINTERFACE;
            return nullptr;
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
                chosen = adapter; // keep the EnumAdapters reference
                chosen_desc = desc;
                break;
            }
            adapter->Release();
            adapter = nullptr;
        }
        factory->Release();
        if (chosen == nullptr)
        {
            *failure = DXGI_ERROR_NOT_FOUND;
            return nullptr;
        }

        ID3D12Device *device = nullptr;
        hr = create(chosen, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        chosen->Release();
        if (FAILED(hr) || device == nullptr)
        {
            *failure = FAILED(hr) ? hr : E_NOINTERFACE;
            return nullptr;
        }
        *out_luid = chosen_desc.AdapterLuid;
        *failure = S_OK;
        return device;
    }

    void claim_neural_device(create_fn create)
    {
        if (create == nullptr) return;
        LONG expected = CLAIM_PENDING;
        if (!g_claim_state.compare_exchange_strong(expected, CLAIM_BUSY, std::memory_order_acq_rel)) return;

        LUID luid{};
        HRESULT failure = E_FAIL;
        ID3D12Device *claim = create_preclaimed_device(create, &luid, &failure);
        if (claim != nullptr)
        {
            g_preclaimed_luid = luid;
            g_preclaimed = claim;
            g_claim_hresult.store(S_OK, std::memory_order_release);
            g_claim_state.store(CLAIM_OK, std::memory_order_release);
        }
        else if (g_claim_state.load(std::memory_order_acquire) == CLAIM_BUSY)
        {
            g_claim_hresult.store(failure, std::memory_order_release);
            g_claim_state.store(CLAIM_FAILED, std::memory_order_release);
        }
    }

    HRESULT WINAPI create_device_hook(IUnknown *adapter, D3D_FEATURE_LEVEL minimum,
                                      REFIID riid, void **device)
    {
        (void)adapter; // configured target, not the game's adapter, must claim interop first
        if (g_create_trampoline == nullptr) return E_FAIL;

        claim_neural_device(g_create_trampoline);
        // The caller's original request still runs through the trampoline.
        return g_create_trampoline(adapter, minimum, riid, device);
    }

    void try_install(HMODULE module)
    {
        if (module == nullptr || !module_is_d3d12(module)) return;
        LONG expected = HOOK_MISSING;
        if (!g_hook_state.compare_exchange_strong(expected, HOOK_INSTALLING, std::memory_order_acq_rel)) return;

        FARPROC entry = GetProcAddress(module, "D3D12CreateDevice");
        if (entry == nullptr)
        {
            OutputDebugStringA("[MGPU][P0] d3d12.dll has no D3D12CreateDevice export");
            g_hook_state.store(HOOK_MISSING, std::memory_order_release);
            return;
        }
        auto hook = safetyhook::InlineHook::create(reinterpret_cast<void *>(entry),
            reinterpret_cast<void *>(&create_device_hook), safetyhook::InlineHook::StartDisabled);
        if (!hook)
        {
            OutputDebugStringA("[MGPU][P0] SafetyHook could not intercept D3D12CreateDevice");
            g_hook_state.store(HOOK_MISSING, std::memory_order_release);
            return;
        }
        g_create_hook = std::move(*hook);
        g_create_trampoline = g_create_hook.original<create_fn>();
        if (g_create_trampoline == nullptr || !g_create_hook.enable().has_value())
        {
            g_create_hook.reset();
            g_create_trampoline = nullptr;
            OutputDebugStringA("[MGPU][P0] could not enable D3D12CreateDevice preclaim hook");
            g_hook_state.store(HOOK_MISSING, std::memory_order_release);
            return;
        }
        g_hook_state.store(HOOK_READY, std::memory_order_release);
        pin_addon(); // hook and held device must outlive ReShade's UE probe unload cycles
        OutputDebugStringA("[MGPU][P0] D3D12CreateDevice preclaim hook is live");

        // ReShade may load this add-on from inside the game's FIRST call to
        // D3D12CreateDevice. That in-flight call cannot be intercepted by a
        // hook installed from the add-on's DllMain. Preclaim synchronously
        // now, before ReShade returns to the game's call and creates its
        // device; a lazy claim in create_device_hook is too late in this case.
        claim_neural_device(g_create_trampoline);
    }

    VOID CALLBACK loader_notification(ULONG reason, const notification_data *data, PVOID)
    {
        if (reason == kDllLoaded && data != nullptr)
            try_install(static_cast<HMODULE>(data->Loaded.DllBase));
        // An installed hook is process-lifetime and pins this module. No
        // unload callback is needed for the D3D12 export.
        (void)kDllUnloaded;
    }
#endif
}

void install()
{
#if defined(MGPU_EARLY_PRECLAIM)
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (d3d12 != nullptr) try_install(d3d12);
    if (g_hook_state.load(std::memory_order_acquire) != HOOK_READY)
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        auto reg = ntdll != nullptr ? reinterpret_cast<register_notification_fn>(
            GetProcAddress(ntdll, "LdrRegisterDllNotification")) : nullptr;
        if (reg != nullptr && reg(0, loader_notification, nullptr, &g_loader_cookie) >= 0)
        {
            g_loader_notification = true;
            pin_addon();
        }
        else
        {
            g_hook_state.store(HOOK_FAILED, std::memory_order_release);
            OutputDebugStringA("[MGPU][P0] D3D12CreateDevice hook unavailable; d3d12.dll was not loaded");
        }
    }
#else
    g_hook_state.store(HOOK_FAILED, std::memory_order_release);
    OutputDebugStringA("[MGPU][P0] preclaim was not compiled; SafetyHook is required for this fix");
#endif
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
    const LONG hook = g_hook_state.load(std::memory_order_acquire);
    const LONG claim = g_claim_state.load(std::memory_order_acquire);
    if (hook != HOOK_READY)
    {
        snprintf(line, sizeof line, "[MGPU][P0] EARLY NEURAL PRECLAIM UNAVAILABLE (hook state %ld). "
                 "The first live D3D12 device may own NVAPI interop; check the build's SafetyHook configure line.", hook);
        mgpu::diag::error(line);
    }
    else if (claim == CLAIM_OK)
    {
        snprintf(line, sizeof line, "[MGPU][P0] EARLY NEURAL PRECLAIM succeeded: adapter LUID=0x%08X-0x%08X "
                 "was created before the game's D3D12 device and is held for T3 reuse.",
                 (unsigned)g_preclaimed_luid.HighPart, (unsigned)g_preclaimed_luid.LowPart);
        mgpu::diag::info(line);
    }
    else if (claim == CLAIM_DISABLED)
        mgpu::diag::info("[MGPU][P0] EARLY NEURAL PRECLAIM disabled by mgpu.ini");
    else
    {
        read_target_name();
        const HRESULT hr = g_claim_hresult.load(std::memory_order_acquire);
        snprintf(line, sizeof line, "[MGPU][P0] EARLY NEURAL PRECLAIM failed for adapter '%ls' (hr=0x%08X). "
                 "The first-device workaround is inactive.", g_target, (unsigned)hr);
        mgpu::diag::error(line);
    }
}

void shutdown()
{
#if defined(MGPU_EARLY_PRECLAIM)
    if (!g_loader_notification || g_loader_cookie == nullptr) return;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto unreg = ntdll != nullptr ? reinterpret_cast<unregister_notification_fn>(
        GetProcAddress(ntdll, "LdrUnregisterDllNotification")) : nullptr;
    if (unreg != nullptr) unreg(g_loader_cookie);
    g_loader_cookie = nullptr;
    g_loader_notification = false;
#endif
}
}
