#ifndef _WIN32
#  error "vtable_hook_tests.cpp is Windows-only"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <vise/dx12_overlay_host.hpp>
#include <vise/offline_core.hpp>
#include <vise/vtable_hook.hpp>
#include <vise.hpp>

#include <vise/offline_plugin.hpp>
#include "dx12_overlay_test_config.hpp"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string_view>
#include <utility>

namespace {

using Microsoft::WRL::ComPtr;
using vise::core::Dx12FrameStats;
using vise::core::Dx12SwapChainHook;
using vise::core::VtableHook;
using vise::core::VtableSlotUninstallResult;
using vise::core::VtableUninstallStatus;
using vise::offline::Core;
using vise::offline::PluginLoadError;

constexpr UINT kInitialWidth = 640;
constexpr UINT kInitialHeight = 360;
constexpr UINT kResizedWidth = 800;
constexpr UINT kResizedHeight = 450;
constexpr UINT kBufferCount = 2;
constexpr wchar_t kWindowClassName[] = L"ViseDx12VtableHookTestWindowClass";
constexpr wchar_t kWindowTitle[] = L"VISE DX12 Vtable Hook Test";

int fail(const char* message)
{
    std::fprintf(stderr, "VISE DX12 vtable hook tests: %s\n", message);
    return 1;
}

int fail_hr(const char* step, HRESULT hr)
{
    std::fprintf(stderr, "VISE DX12 vtable hook tests: %s failed (HRESULT 0x%08lX)\n",
                 step, static_cast<unsigned long>(hr));
    return 1;
}

int fail_win32(const char* step, DWORD error)
{
    std::fprintf(stderr, "VISE DX12 vtable hook tests: %s failed (Win32 error %lu)\n",
                 step, static_cast<unsigned long>(error));
    return 1;
}

// Part A: synthetic virtual interface with compute at slot 0.
struct SyntheticInterface {
    virtual int WINAPI compute(int value) = 0;
    virtual int WINAPI secondary(int value) = 0;

protected:
    ~SyntheticInterface() = default;
};

class SyntheticImpl final : public SyntheticInterface {
public:
    int base = 10;
    int compute_calls = 0;
    int secondary_calls = 0;

    int WINAPI compute(int value) override
    {
        ++compute_calls;
        return base + value;
    }

    int WINAPI secondary(int value) override
    {
        ++secondary_calls;
        return base * value;
    }
};

using SyntheticComputeFn = int(WINAPI*)(SyntheticInterface*, int);

SyntheticComputeFn g_synthetic_original = nullptr;
int g_synthetic_detour_calls = 0;

int WINAPI synthetic_compute_detour(SyntheticInterface* self, int value)
{
    ++g_synthetic_detour_calls;
    return g_synthetic_original(self, value) + 100;
}

SyntheticComputeFn g_chained_next = nullptr;
int g_chained_detour_calls = 0;

int WINAPI synthetic_chained_detour(SyntheticInterface* self, int value)
{
    ++g_chained_detour_calls;
    return g_chained_next(self, value) + 1000;
}

// Prevent /O2 devirtualization so calls always dispatch through the vtable.
__declspec(noinline) int invoke_synthetic_compute(SyntheticInterface* iface, int value)
{
    SyntheticInterface* volatile target = iface;
    return target->compute(value);
}

__declspec(noinline) int invoke_synthetic_secondary(SyntheticInterface* iface, int value)
{
    SyntheticInterface* volatile target = iface;
    return target->secondary(value);
}

int run_synthetic_vtable_test()
{
    SyntheticImpl impl{};
    SyntheticInterface* base_ptr = &impl;
    g_synthetic_original = nullptr;
    g_synthetic_detour_calls = 0;

    if (invoke_synthetic_compute(base_ptr, 5) != 15 ||
        impl.compute_calls != 1 ||
        g_synthetic_detour_calls != 0) {
        return fail("synthetic baseline call before hook returned unexpected result");
    }

    VtableHook hook;
    if (hook.installed() || hook.original() != nullptr)
        return fail("new VtableHook should start uninstalled");

    void* orig = nullptr;
    if (hook.install(nullptr, 0u, reinterpret_cast<void*>(&synthetic_compute_detour), &orig) ||
        hook.installed() || orig != nullptr) {
        return fail("VtableHook::install accepted null object");
    }

    if (hook.install(base_ptr, 0u, nullptr, &orig) ||
        hook.installed() || orig != nullptr) {
        return fail("VtableHook::install accepted null detour");
    }

    if (!hook.install(base_ptr, 0u, reinterpret_cast<void*>(&synthetic_compute_detour), &orig))
        return fail("VtableHook::install failed on synthetic slot 0");

    if (!hook.installed() || orig == nullptr || hook.original() != orig)
        return fail("VtableHook state inconsistent after install");

    // Re-installing over an already installed hook must fail without disturbing state.
    void* duplicate_orig = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1u));
    if (hook.install(base_ptr, 0u, reinterpret_cast<void*>(&synthetic_compute_detour), &duplicate_orig) ||
        duplicate_orig != nullptr ||
        !hook.installed() ||
        hook.original() != orig) {
        return fail("VtableHook::install should reject double install");
    }

    g_synthetic_original = reinterpret_cast<SyntheticComputeFn>(orig);

    if (invoke_synthetic_compute(base_ptr, 5) != 115 ||
        g_synthetic_detour_calls != 1 ||
        impl.compute_calls != 2) {
        return fail("synthetic call through hooked slot 0 did not run detour + original");
    }

    if (invoke_synthetic_secondary(base_ptr, 3) != 30 || impl.secondary_calls != 1)
        return fail("unhooked synthetic slot 1 was disturbed");

    VtableHook moved_hook(std::move(hook));
    if (hook.installed() || !moved_hook.installed() || moved_hook.original() != orig)
        return fail("VtableHook move constructor did not transfer ownership cleanly");

    if (invoke_synthetic_compute(base_ptr, 7) != 117 ||
        g_synthetic_detour_calls != 2 ||
        impl.compute_calls != 3) {
        return fail("synthetic hook stopped working after VtableHook move");
    }

    const VtableSlotUninstallResult uninstall_res = moved_hook.uninstall();
    if (uninstall_res.status != VtableUninstallStatus::restored ||
        moved_hook.installed() || moved_hook.original() != nullptr) {
        return fail("VtableHook still reported installed or did not report restored after uninstall");
    }

    // Idempotent second uninstall.
    const VtableSlotUninstallResult second_res = moved_hook.uninstall();
    if (second_res.status != VtableUninstallStatus::not_installed)
        return fail("second VtableHook::uninstall did not return not_installed");

    if (invoke_synthetic_compute(base_ptr, 5) != 15 ||
        g_synthetic_detour_calls != 2 ||
        impl.compute_calls != 4) {
        return fail("synthetic call after uninstall did not restore original behavior");
    }

    // Chained third-party hook on top of VtableHook: uninstall must preserve
    // the third-party hook instead of clobbering the vtable slot.
    VtableHook first_hook;
    VtableHook chained_hook;
    void* first_orig = nullptr;
    void* chained_orig = nullptr;
    g_chained_next = nullptr;
    g_chained_detour_calls = 0;

    if (!first_hook.install(base_ptr, 0u, reinterpret_cast<void*>(&synthetic_compute_detour), &first_orig))
        return fail("chained synthetic test: first VtableHook::install failed");
    g_synthetic_original = reinterpret_cast<SyntheticComputeFn>(first_orig);

    if (!chained_hook.install(base_ptr, 0u, reinterpret_cast<void*>(&synthetic_chained_detour), &chained_orig))
        return fail("chained synthetic test: chained VtableHook::install failed");
    g_chained_next = reinterpret_cast<SyntheticComputeFn>(chained_orig);

    const VtableSlotUninstallResult chained_res = first_hook.uninstall();
    if (chained_res.status != VtableUninstallStatus::chained_preserved ||
        chained_res.observed != reinterpret_cast<void*>(&synthetic_chained_detour) ||
        first_hook.installed()) {
        return fail("chained synthetic test: uninstall did not preserve chained hook");
    }

    // Chained hook must still run cleanly through the preserved chain.
    if (invoke_synthetic_compute(base_ptr, 5) != 1115 || g_chained_detour_calls != 1)
        return fail("chained synthetic test: preserved chain did not execute");

    // Now uninstall the outer chained hook and manually restore slot 0 so the
    // synthetic vtable is left in its original state.
    const VtableSlotUninstallResult outer_res = chained_hook.uninstall();
    if (outer_res.status != VtableUninstallStatus::restored)
        return fail("chained synthetic test: outer hook uninstall did not restore inner detour");

    // Restore original slot 0 from inner detour back to first_orig.
    void** vtable = *reinterpret_cast<void***>(base_ptr);
    DWORD old_protect = 0;
    if (VirtualProtect(&vtable[0], sizeof(void*), PAGE_READWRITE, &old_protect)) {
        (void)InterlockedCompareExchangePointer(
            static_cast<PVOID volatile*>(&vtable[0]),
            first_orig,
            reinterpret_cast<void*>(&synthetic_compute_detour));
        DWORD restore_protect = 0;
        (void)VirtualProtect(&vtable[0], sizeof(void*), old_protect, &restore_protect);
    }

    return 0;
}

// Part B: live DX12 WARP Dx12SwapChainHook test.
struct TestState {
    unsigned loaded_logs = 0;
    unsigned frame_logs = 0;
    unsigned shutdown_logs = 0;
    unsigned observed_callbacks = 0;
    unsigned observed_offline_ui = 0;
};

void log_sink(void* ctx, vise_log_level_t, vise_str_view_t message) noexcept
{
    auto& state = *static_cast<TestState*>(ctx);
    const auto text = message.data ? vise::view(message) : std::string_view{};
    if (text == "ui fixture loaded")
        ++state.loaded_logs;
    else if (text == "ui fixture frame")
        ++state.frame_logs;
    else if (text == "ui fixture shutdown")
        ++state.shutdown_logs;
}

void observe_tab(void* ctx, vise_str_view_t tab_name) noexcept
{
    auto& state = *static_cast<TestState*>(ctx);
    ++state.observed_callbacks;
    if (tab_name.data && vise::view(tab_name) == "Offline UI")
        ++state.observed_offline_ui;
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

struct HiddenWindow {
    HINSTANCE instance = nullptr;
    HWND hwnd = nullptr;
    bool class_registered = false;

    ~HiddenWindow()
    {
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        if (class_registered) {
            UnregisterClassW(kWindowClassName, instance);
            class_registered = false;
        }
    }

    int create()
    {
        instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = window_proc;
        wc.hInstance = instance;
        wc.lpszClassName = kWindowClassName;

        if (!RegisterClassExW(&wc))
            return fail_win32("RegisterClassExW", GetLastError());
        class_registered = true;

        const DWORD style = WS_OVERLAPPEDWINDOW;
        RECT rect{0, 0, static_cast<LONG>(kInitialWidth), static_cast<LONG>(kInitialHeight)};
        if (!AdjustWindowRect(&rect, style, FALSE))
            return fail_win32("AdjustWindowRect", GetLastError());

        hwnd = CreateWindowExW(
            0,
            kWindowClassName,
            kWindowTitle,
            style,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            rect.right - rect.left,
            rect.bottom - rect.top,
            nullptr,
            nullptr,
            instance,
            nullptr);
        if (!hwnd)
            return fail_win32("CreateWindowExW", GetLastError());

        return 0;
    }
};

struct WarpDx12Fixture {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> command_queue;
    ComPtr<IDXGISwapChain3> swap_chain;
    bool using_warp = false;

    ~WarpDx12Fixture()
    {
        swap_chain.Reset();
        command_queue.Reset();
        device.Reset();
        adapter.Reset();
        factory.Reset();
    }

    HRESULT create_warp_device()
    {
        ComPtr<IDXGIAdapter1> warp_adapter;
        HRESULT hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter));
        if (FAILED(hr))
            return hr;
        ComPtr<ID3D12Device> warp_device;
        hr = D3D12CreateDevice(warp_adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                               IID_PPV_ARGS(&warp_device));
        if (FAILED(hr))
            return hr;
        adapter = warp_adapter;
        device = warp_device;
        using_warp = true;
        return S_OK;
    }

    HRESULT create_hardware_device()
    {
        HRESULT last_hr = DXGI_ERROR_NOT_FOUND;
        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT enum_hr = factory->EnumAdapters1(index, &candidate);
            if (enum_hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(enum_hr))
                return enum_hr;

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(candidate->GetDesc1(&desc)))
                continue;
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
                continue;

            ComPtr<ID3D12Device> hw_device;
            const HRESULT create_hr = D3D12CreateDevice(
                candidate.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&hw_device));
            if (SUCCEEDED(create_hr)) {
                adapter = candidate;
                device = hw_device;
                using_warp = false;
                return S_OK;
            }
            last_hr = create_hr;
        }
        return last_hr;
    }

    int initialize(HWND hwnd)
    {
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr))
            return fail_hr("CreateDXGIFactory1", hr);

        hr = create_warp_device();
        if (FAILED(hr))
            hr = create_hardware_device();
        if (FAILED(hr))
            return fail_hr("D3D12CreateDevice", hr);

        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        queue_desc.NodeMask = 0;
        hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&command_queue));
        if (FAILED(hr))
            return fail_hr("ID3D12Device::CreateCommandQueue", hr);

        DXGI_SWAP_CHAIN_DESC1 swap_desc{};
        swap_desc.Width = kInitialWidth;
        swap_desc.Height = kInitialHeight;
        swap_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swap_desc.Stereo = FALSE;
        swap_desc.SampleDesc.Count = 1;
        swap_desc.SampleDesc.Quality = 0;
        swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swap_desc.BufferCount = kBufferCount;
        swap_desc.Scaling = DXGI_SCALING_STRETCH;
        swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swap_desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        swap_desc.Flags = 0;

        ComPtr<IDXGISwapChain1> swap_chain1;
        hr = factory->CreateSwapChainForHwnd(
            command_queue.Get(),
            hwnd,
            &swap_desc,
            nullptr,
            nullptr,
            &swap_chain1);
        if (FAILED(hr))
            return fail_hr("IDXGIFactory4::CreateSwapChainForHwnd", hr);

        hr = factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        if (FAILED(hr))
            return fail_hr("IDXGIFactory4::MakeWindowAssociation", hr);

        hr = swap_chain1.As(&swap_chain);
        if (FAILED(hr))
            return fail_hr("IDXGISwapChain1::As(IDXGISwapChain3)", hr);

        return 0;
    }
};

int run_dx12_swap_chain_hook_test()
{
    const std::filesystem::path plugin_path(ui_fixture_path);
    if (!plugin_path.is_absolute() || !std::filesystem::is_regular_file(plugin_path))
        return fail("ui-fixture path is missing or not absolute");

    HiddenWindow window;
    if (const int rc = window.create(); rc != 0)
        return rc;

    WarpDx12Fixture dx12;
    if (const int rc = dx12.initialize(window.hwnd); rc != 0)
        return rc;

    TestState state{};
    OfflineModule module(plugin_path);
    Core core(log_sink, &state, true);
    if (!core.overlay_enabled())
        return fail("overlay-enabled core did not report overlay capability");

    Core::Plugin session(core);
    const auto diag = vise::offline::start_offline_plugin(module, session);
    if (diag.error != PluginLoadError::none || diag.status != VISE_OK) {
        std::fprintf(stderr, "VISE DX12 vtable hook tests: plugin start failed: %s\n",
                     diag.message.c_str());
        return 1;
    }

    if (state.loaded_logs != 1 || core.ui_count() != 1)
        return fail("expected 1 ui fixture load log and 1 UI registration");

    Dx12SwapChainHook hook;
    if (hook.installed())
        return fail("new Dx12SwapChainHook should start uninstalled");

    if (hook.install(nullptr, nullptr, core) != E_INVALIDARG || hook.installed())
        return fail("Dx12SwapChainHook::install(nullptr, nullptr, ...) should return E_INVALIDARG");

    HRESULT hr = hook.install(
        dx12.swap_chain.Get(),
        dx12.command_queue.Get(),
        core,
        observe_tab,
        &state);
    if (FAILED(hr))
        return fail_hr("Dx12SwapChainHook::install", hr);
    if (!hook.installed())
        return fail("Dx12SwapChainHook::installed() returned false after install");

    {
        const Dx12FrameStats s = hook.stats();
        if (s.width != kInitialWidth || s.height != kInitialHeight ||
            s.buffer_count != kBufferCount || s.resize_count != 0 ||
            s.frames_presented != 0 || FAILED(s.last_hr)) {
            return fail("unexpected initial Dx12FrameStats after hook install");
        }
    }

    // Call Present twice directly on IDXGISwapChain3 with zero direct VISE calls.
    for (unsigned frame = 0; frame < 2u; ++frame) {
        hr = dx12.swap_chain->Present(0, 0);
        if (FAILED(hr))
            return fail_hr("IDXGISwapChain3::Present (pre-resize)", hr);
    }

    if (state.observed_callbacks != 2 ||
        state.observed_offline_ui != 2 ||
        state.frame_logs != 2 ||
        hook.stats().frames_presented != 2) {
        return fail("unexpected UI counts after 2 hooked Present calls");
    }

    // Call ResizeBuffers directly on IDXGISwapChain3; the detour must run
    // before_resize() and after_resize() automatically.
    hr = dx12.swap_chain->ResizeBuffers(
        kBufferCount, kResizedWidth, kResizedHeight, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(hr))
        return fail_hr("IDXGISwapChain3::ResizeBuffers (hooked)", hr);

    {
        const Dx12FrameStats s = hook.stats();
        if (s.width != kResizedWidth || s.height != kResizedHeight ||
            s.buffer_count != kBufferCount || s.resize_count != 1 ||
            FAILED(s.last_hr)) {
            std::fprintf(stderr,
                         "VISE DX12 vtable hook tests: unexpected post-resize stats "
                         "(%ux%u, buffers=%u, resizes=%u, hr=0x%08lX)\n",
                         s.width, s.height, s.buffer_count, s.resize_count,
                         static_cast<unsigned long>(s.last_hr));
            return 1;
        }
    }

    // Call Present twice more after resize.
    for (unsigned frame = 0; frame < 2u; ++frame) {
        hr = dx12.swap_chain->Present(0, 0);
        if (FAILED(hr))
            return fail_hr("IDXGISwapChain3::Present (post-resize)", hr);
    }

    if (state.observed_callbacks != 4 ||
        state.observed_offline_ui != 4 ||
        state.frame_logs != 4 ||
        hook.stats().frames_presented != 4) {
        return fail("unexpected UI counts after 2 post-resize hooked Present calls");
    }

    // Uninstall hook (idempotent) and verify another Present does not dispatch UI.
    hook.uninstall();
    if (hook.installed())
        return fail("Dx12SwapChainHook still reported installed after uninstall");
    hook.uninstall();
    if (hook.installed())
        return fail("Dx12SwapChainHook still reported installed after second uninstall");

    hr = dx12.swap_chain->Present(0, 0);
    if (FAILED(hr))
        return fail_hr("IDXGISwapChain3::Present (post-uninstall)", hr);

    if (state.observed_callbacks != 4 ||
        state.observed_offline_ui != 4 ||
        state.frame_logs != 4 ||
        hook.stats().frames_presented != 4) {
        return fail("hook dispatched UI after uninstall");
    }

    session.stop();
    if (state.shutdown_logs != 1 || core.ui_count() != 0)
        return fail("unexpected plugin shutdown state");

    std::printf("VISE DX12 vtable hook tests (%s): synthetic slot-0 vtable hook, "
                "live Present/ResizeBuffers interception (640x360 -> 800x450), "
                "4 hooked UI frames, and clean uninstall passed\n",
                dx12.using_warp ? "WARP" : "hardware");
    return 0;
}

int run()
{
    if (const int rc = run_synthetic_vtable_test(); rc != 0)
        return rc;
    return run_dx12_swap_chain_hook_test();
}

} // namespace

int main()
{
    try {
        return run();
    } catch (const std::exception& error) {
        return fail(error.what());
    }
}
