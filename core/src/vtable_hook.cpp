#include <vise/vtable_hook.hpp>

#ifdef _WIN32

#include <cstdint>
#include <cstdio>
#include <utility>

namespace vise::core {
namespace {

using SwapChainPresentFn = HRESULT(WINAPI*)(IDXGISwapChain* swap_chain,
                                            UINT sync_interval,
                                            UINT flags);
using SwapChainResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain* swap_chain,
                                                  UINT buffer_count,
                                                  UINT width,
                                                  UINT height,
                                                  DXGI_FORMAT new_format,
                                                  UINT swap_chain_flags);

struct SrwExclusiveLock {
    explicit SrwExclusiveLock(SRWLOCK& lock) noexcept
        : lock_(lock)
    {
        AcquireSRWLockExclusive(&lock_);
    }

    ~SrwExclusiveLock() noexcept
    {
        ReleaseSRWLockExclusive(&lock_);
    }

    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;

private:
    SRWLOCK& lock_;
};

bool win32_make_slot_writable(void** slot,
                              void* ctx,
                              std::uintptr_t* out_prev_protect) noexcept
{
    (void)ctx;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect))
        return false;
    if (out_prev_protect != nullptr)
        *out_prev_protect = static_cast<std::uintptr_t>(old_protect);
    return true;
}

void win32_restore_slot_protect(void** slot,
                                void* ctx,
                                std::uintptr_t prev_protect) noexcept
{
    (void)ctx;
    DWORD restore_protect = 0;
    (void)VirtualProtect(slot,
                         sizeof(void*),
                         static_cast<DWORD>(prev_protect),
                         &restore_protect);
}

const VtableSlotProtectOps kWin32ProtectOps{
    &win32_make_slot_writable,
    &win32_restore_slot_protect,
    nullptr,
};

void log_vtable_uninstall_warning(const VtableSlotUninstallResult& result,
                                  std::size_t slot_index) noexcept
{
    char buffer[256];
    if (result.status == VtableUninstallStatus::chained_preserved) {
        (void)std::snprintf(
            buffer,
            sizeof(buffer),
            "[VISE] VtableHook::uninstall: slot %zu points to %p (expected %p); "
            "preserving chained hook instead of restoring %p\n",
            slot_index,
            result.observed,
            result.expected_detour,
            result.original);
        OutputDebugStringA(buffer);
    } else if (result.status == VtableUninstallStatus::protect_failed) {
        (void)std::snprintf(
            buffer,
            sizeof(buffer),
            "[VISE] VtableHook::uninstall: VirtualProtect failed on slot %zu "
            "(detour %p, original %p); leaving slot unchanged\n",
            slot_index,
            result.expected_detour,
            result.original);
        OutputDebugStringA(buffer);
    }
}

SRWLOCK g_hook_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_detour_cv = CONDITION_VARIABLE_INIT;
Dx12SwapChainHook* g_active_hook = nullptr;
SwapChainPresentFn g_original_present = nullptr;
SwapChainResizeBuffersFn g_original_resize_buffers = nullptr;
uint32_t g_active_detours = 0;
DWORD g_detour_thread_id = 0;

} // namespace

VtableHook::~VtableHook() noexcept
{
    (void)uninstall();
}

VtableHook::VtableHook(VtableHook&& other) noexcept
    : slot_hook_(std::move(other.slot_hook_))
{
}

VtableHook& VtableHook::operator=(VtableHook&& other) noexcept
{
    if (this != &other) {
        (void)uninstall();
        slot_hook_ = std::move(other.slot_hook_);
    }
    return *this;
}

bool VtableHook::install(void* object,
                         std::size_t slot_index,
                         void* detour,
                         void** out_original) noexcept
{
    return slot_hook_.install(
        object, slot_index, detour, out_original, &kWin32ProtectOps);
}

VtableSlotUninstallResult VtableHook::uninstall() noexcept
{
    const std::size_t slot_index = slot_hook_.slot_index();
    const VtableSlotUninstallResult result = slot_hook_.uninstall(&kWin32ProtectOps);
    if (result.status == VtableUninstallStatus::chained_preserved ||
        result.status == VtableUninstallStatus::protect_failed) {
        log_vtable_uninstall_warning(result, slot_index);
    }
    return result;
}

bool VtableHook::installed() const noexcept
{
    return slot_hook_.installed();
}

void* VtableHook::original() const noexcept
{
    return slot_hook_.original();
}

void* VtableHook::detour() const noexcept
{
    return slot_hook_.detour();
}

Dx12SwapChainHook::~Dx12SwapChainHook() noexcept
{
    uninstall();
}

HRESULT Dx12SwapChainHook::install(IDXGISwapChain3* swap_chain,
                                   ID3D12CommandQueue* command_queue,
                                   vise::offline::Core& core,
                                   vise::offline::Core::UiTabObserver observer,
                                   void* observer_ctx) noexcept
{
    if (swap_chain == nullptr || command_queue == nullptr)
        return E_INVALIDARG;

    SrwExclusiveLock lock(g_hook_lock);
    if (installed_.load(std::memory_order_acquire) || g_active_hook != nullptr)
        return E_UNEXPECTED;

    const HRESULT attach_hr = overlay_.attach(swap_chain, command_queue);
    if (FAILED(attach_hr))
        return attach_hr;

    void* orig_present = nullptr;
    if (!present_hook_.install(swap_chain,
                               present_vtable_slot,
                               reinterpret_cast<void*>(&detour_present),
                               &orig_present)) {
        overlay_.detach();
        return E_FAIL;
    }

    g_original_present = reinterpret_cast<PresentFn>(orig_present);

    void* orig_resize = nullptr;
    if (!resize_buffers_hook_.install(swap_chain,
                                      resize_buffers_vtable_slot,
                                      reinterpret_cast<void*>(&detour_resize_buffers),
                                      &orig_resize)) {
        const VtableSlotUninstallResult rollback = present_hook_.uninstall();
        if (rollback.status == VtableUninstallStatus::restored) {
            g_original_present = nullptr;
        } else {
            core.log(VISE_LOG_WARN,
                     "Dx12SwapChainHook::install: Present vtable slot could not be "
                     "restored during rollback; keeping pass-through target valid");
        }
        g_original_resize_buffers = nullptr;
        overlay_.detach();
        return E_FAIL;
    }

    g_original_resize_buffers = reinterpret_cast<ResizeBuffersFn>(orig_resize);
    swap_chain_ = swap_chain;
    core_ = &core;
    observer_ = observer;
    observer_ctx_ = observer_ctx;
    g_active_hook = this;
    installed_.store(true, std::memory_order_release);
    return S_OK;
}

void Dx12SwapChainHook::uninstall() noexcept
{
    SrwExclusiveLock lock(g_hook_lock);
    if (!installed_.load(std::memory_order_acquire))
        return;

    // Restore both vtable slots before detaching the overlay so no concurrent
    // Present or ResizeBuffers call enters a detached host. CAS leaves any
    // chained third-party hook untouched.
    const VtableSlotUninstallResult present_res = present_hook_.uninstall();
    const VtableSlotUninstallResult resize_res = resize_buffers_hook_.uninstall();

    if (core_ != nullptr) {
        if (present_res.status == VtableUninstallStatus::chained_preserved) {
            core_->log(VISE_LOG_WARN,
                       "Dx12SwapChainHook::uninstall: Present vtable slot has a "
                       "chained hook; leaving slot intact and keeping pass-through");
        } else if (present_res.status == VtableUninstallStatus::protect_failed) {
            core_->log(VISE_LOG_WARN,
                       "Dx12SwapChainHook::uninstall: VirtualProtect failed while "
                       "restoring Present vtable slot");
        }

        if (resize_res.status == VtableUninstallStatus::chained_preserved) {
            core_->log(VISE_LOG_WARN,
                       "Dx12SwapChainHook::uninstall: ResizeBuffers vtable slot has "
                       "a chained hook; leaving slot intact and keeping pass-through");
        } else if (resize_res.status == VtableUninstallStatus::protect_failed) {
            core_->log(VISE_LOG_WARN,
                       "Dx12SwapChainHook::uninstall: VirtualProtect failed while "
                       "restoring ResizeBuffers vtable slot");
        }
    }

    if (g_active_hook == this)
        g_active_hook = nullptr;

    const DWORD current_tid = GetCurrentThreadId();
    while (g_active_detours > 0u && g_detour_thread_id != current_tid) {
        (void)SleepConditionVariableSRW(&g_detour_cv, &g_hook_lock, INFINITE, 0);
    }

    // Only clear the global original pointers when our CAS actually removed our
    // detour from the vtable. If a third-party hook chained on top, keep the
    // original target valid so our thunk remains a safe pass-through.
    if (present_res.status == VtableUninstallStatus::restored)
        g_original_present = nullptr;
    if (resize_res.status == VtableUninstallStatus::restored)
        g_original_resize_buffers = nullptr;

    installed_.store(false, std::memory_order_release);
    swap_chain_ = nullptr;
    core_ = nullptr;
    observer_ = nullptr;
    observer_ctx_ = nullptr;

    overlay_.detach();
}

bool Dx12SwapChainHook::installed() const noexcept
{
    return installed_.load(std::memory_order_acquire);
}

Dx12FrameStats Dx12SwapChainHook::stats() const noexcept
{
    return overlay_.stats();
}

HRESULT WINAPI Dx12SwapChainHook::detour_present(IDXGISwapChain* swap_chain,
                                                 UINT sync_interval,
                                                 UINT flags)
{
    PresentFn original = nullptr;
    Dx12SwapChainHook* active = nullptr;
    bool matched = false;

    {
        SrwExclusiveLock lock(g_hook_lock);
        original = g_original_present;
        active = g_active_hook;
        if (active != nullptr &&
            static_cast<IDXGISwapChain*>(active->swap_chain_) == swap_chain) {
            ++g_active_detours;
            g_detour_thread_id = GetCurrentThreadId();
            matched = true;
        }
    }

    if (matched) {
        (void)active->overlay_.render_frame(
            *active->core_,
            nullptr,
            false,
            active->observer_,
            active->observer_ctx_);

        SrwExclusiveLock lock(g_hook_lock);
        if (g_active_detours > 0u)
            --g_active_detours;
        if (g_active_detours == 0u) {
            g_detour_thread_id = 0;
            WakeAllConditionVariable(&g_detour_cv);
        }
    }

    if (original == nullptr)
        return E_UNEXPECTED;

    return original(swap_chain, sync_interval, flags);
}

HRESULT WINAPI Dx12SwapChainHook::detour_resize_buffers(IDXGISwapChain* swap_chain,
                                                        UINT buffer_count,
                                                        UINT width,
                                                        UINT height,
                                                        DXGI_FORMAT new_format,
                                                        UINT swap_chain_flags)
{
    ResizeBuffersFn original = nullptr;
    Dx12SwapChainHook* active = nullptr;
    bool matched = false;

    {
        SrwExclusiveLock lock(g_hook_lock);
        original = g_original_resize_buffers;
        active = g_active_hook;
        if (active != nullptr &&
            static_cast<IDXGISwapChain*>(active->swap_chain_) == swap_chain) {
            ++g_active_detours;
            g_detour_thread_id = GetCurrentThreadId();
            matched = true;
        }
    }

    if (original == nullptr) {
        if (matched) {
            SrwExclusiveLock lock(g_hook_lock);
            if (g_active_detours > 0u)
                --g_active_detours;
            if (g_active_detours == 0u) {
                g_detour_thread_id = 0;
                WakeAllConditionVariable(&g_detour_cv);
            }
        }
        return E_UNEXPECTED;
    }

    if (!matched) {
        return original(swap_chain, buffer_count, width, height,
                        new_format, swap_chain_flags);
    }

    active->overlay_.before_resize();
    const HRESULT hr = original(swap_chain, buffer_count, width, height,
                                new_format, swap_chain_flags);
    if (SUCCEEDED(hr))
        (void)active->overlay_.after_resize();

    {
        SrwExclusiveLock lock(g_hook_lock);
        if (g_active_detours > 0u)
            --g_active_detours;
        if (g_active_detours == 0u) {
            g_detour_thread_id = 0;
            WakeAllConditionVariable(&g_detour_cv);
        }
    }

    return hr;
}

} // namespace vise::core

#endif // _WIN32
