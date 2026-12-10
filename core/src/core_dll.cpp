#include <vise/core_config.hpp>
#include <vise/code_locator.hpp>
#include <vise/core_runtime.h>
#include <vise/fault_guard.hpp>
#include <vise/game_ui_runtime.hpp>
#include <vise/game_watchdog.hpp>
#include <vise/hud_hint.hpp>
#include <vise/interaction_text.hpp>
#include <vise/outfit_collections.hpp>
#include <vise/vehicle_create.hpp>
#include <vise/inline_hook.hpp>
#include <vise/native_registry.hpp>
#include <vise/near_hook.hpp>
#include <vise/objective_text.hpp>
#include <vise/offline_core.hpp>
#include <vise/ped_spawn.hpp>
#include <vise/process_scanner.hpp>
#include <vise/profile.hpp>
#include <vise/program_task_cache.hpp>
#include <vise/script_tick_scheduler.hpp>
#include <vise/text_labels.hpp>
#include <vise/text_messages.hpp>
#include <vise/timecycle_vars.hpp>
#include <vise.hpp>
#include <vise_luau.h>

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
#  include <vise/dx12_imgui_overlay.hpp>
#endif

#include <vise/plugin_worker.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#if defined(_MSC_VER)
#  include <intrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

static_assert(offsetof(vise_core_status_info_t, tick_count) == VISE_CORE_STATUS_INFO_V1_SIZE);
static_assert(sizeof(vise_core_status_info_t) == 40u);
static_assert(vise::core::NativeCallContext::max_native_args == VISE_NATIVE_MAX_ARGS);
static_assert(VISE_NATIVE_MAX_ARGS == 32u);

namespace {

HMODULE g_core_module = nullptr;

std::atomic<int32_t> g_state{VISE_CORE_STOPPED};
std::atomic<uint32_t> g_loaded_plugins{0u};
std::atomic<uint32_t> g_failed_plugins{0u};
std::atomic<uint32_t> g_reloadable_plugins{0u};
std::atomic<uint64_t> g_matched_image_base{0u};
std::atomic<uint64_t> g_tick_count{0u};
std::atomic<uint32_t> g_luau_watch_active{0u};

struct Gta6NativeCallCtx {
    uint64_t* args;
    uint64_t* result;
    int32_t arg_count;
    int32_t reserved;
};

using Gta6NativeHandlerFn = void (*)(Gta6NativeCallCtx*);
using Gta6ScriptInterpFn = void (*)(void*);

std::mutex g_core_dispatch_mutex{};

struct ScriptReadableRegionEntry {
    uintptr_t base = 0u;
    uintptr_t end = 0u;
};

struct LiveScriptBridge {
    std::atomic<bool> active{false};
    std::atomic<uint32_t> in_dispatch{0u};
    std::atomic_flag dispatch_lock = ATOMIC_FLAG_INIT;
    std::atomic<void*> original_interp{nullptr};
    vise::offline::Core* core = nullptr;
    // VISE::_SET_TEXT_LABEL's state when it is offered: its words are put back
    // after each tick. Set and cleared with `core`, under g_core_dispatch_mutex.
    vise::core::TextLabelsNative* text_labels = nullptr;
    uint64_t image_base = 0u;
    uint32_t image_size = 0u;
    vise::core::ScriptTickScheduler scheduler{};
    std::atomic<uint64_t> total_ticks{0u};
    std::atomic<bool> logged_rich_program{false};
    vise::core::ProgramTaskFlagsCache<256u> program_cache{};
    std::array<ScriptReadableRegionEntry, 8> region_cache{};
    std::size_t region_cache_cursor = 0u;
    uintptr_t cached_vtbl = 0u;
    uintptr_t cached_get_program_fn = 0u;

    // The game's "resource container of the running script" function, set when
    // the profile names one and its bytes matched. A due tick then waits for a
    // script context where it returns non-null, so natives that need the
    // container (itemsets) find one instead of faulting on null.
    std::atomic<void*> context_probe{nullptr};
    // The check itself faulted: no more ticks, rather than ticks that may fault.
    std::atomic<bool> context_probe_faulted{false};

    // Diagnostics for the check; touched only while dispatch_lock is held.
    uint64_t window_ticks = 0u;
    uint64_t window_passed = 0u; // script contexts passed over while a tick was due
    std::chrono::steady_clock::time_point window_start{};
    uint32_t reports = 0u;
    uint32_t low_rate_warnings = 0u;
    uint32_t configured_tick_hz = 60u;
    bool waiting = false;
    bool warned_waiting = false;
    std::chrono::steady_clock::time_point waiting_since{};
};

LiveScriptBridge g_script_bridge{};
vise::core::GameUiRuntime g_game_ui{};

using Gta6ScriptContainerFn = void* (*)();

struct ScriptContextProbeCall {
    Gta6ScriptContainerFn fn = nullptr;
    void* container = nullptr;
};

void script_context_probe_thunk(void* user)
{
    auto& call = *static_cast<ScriptContextProbeCall*>(user);
    call.container = call.fn();
}

struct GuardedCompare {
    const void* address = nullptr;
    const uint8_t* expected = nullptr;
    std::size_t length = 0u;
    bool equal = false;
};

void guarded_compare_thunk(void* user)
{
    auto& cmp = *static_cast<GuardedCompare*>(user);
    cmp.equal = std::memcmp(cmp.address, cmp.expected, cmp.length) == 0;
}

// True when the code at `address` holds exactly `expected`; a fault reads as no match.
bool code_bytes_match(const void* address, const std::vector<uint8_t>& expected) noexcept
{
    if (!address || expected.empty())
        return false;
    GuardedCompare cmp{address, expected.data(), expected.size(), false};
    const auto report = vise::core::invoke_guarded(guarded_compare_thunk, &cmp);
    return !report.faulted && cmp.equal;
}

struct ReadTitleTlsContext {
    uint32_t thread_id = 0xFFFFFFFFu;
};

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept;
std::size_t readable_run_from(uint64_t address, std::size_t max) noexcept;

void read_title_tls_thunk(void* user)
{
    auto& ctx = *static_cast<ReadTitleTlsContext*>(user);
#if defined(_WIN64) && defined(_MSC_VER)
    const auto* tls_array = reinterpret_cast<const uintptr_t*>(__readgsqword(0x58u));
    if (!tls_array)
        return;
    const uintptr_t slot0 = tls_array[0];
    if (slot0 == 0u)
        return;
    // On some threads that run game scripts, TLS slot 0 holds a smaller block with no
    // readable memory at +0x1454. Check before reading instead of letting the guard
    // catch a fault: a fault costs far more than the check (a host may log a report for
    // each one), and this runs on every due script tick. A block that passed once is
    // remembered for its thread; the guard still covers a block freed after that.
    thread_local uintptr_t readable_slot0 = 0u;
    if (slot0 != readable_slot0) {
        if (!is_readable_addr(slot0 + 0x1454u, sizeof(uint32_t)))
            return;
        readable_slot0 = slot0;
    }
    uint32_t tid = 0xFFFFFFFFu;
    std::memcpy(&tid, reinterpret_cast<const void*>(slot0 + 0x1454u), sizeof(tid));
    ctx.thread_id = tid;
#else
    (void)ctx;
#endif
}

bool has_valid_title_thread_tls() noexcept
{
    ReadTitleTlsContext ctx{};
    const auto report = vise::core::invoke_guarded(read_title_tls_thunk, &ctx);
    return !report.faulted && ctx.thread_id != 0xFFFFFFFFu;
}

// Stricter than the TLS check: the thread must also have a running script
// record with a handler, which the title's prompt register native dereferences
// unchecked. Used only before prompt-manager calls.
void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept;

struct ScriptHandlerProbe {
    bool ready = false;
};

void script_handler_probe_thunk(void* user)
{
    auto& probe = *static_cast<ScriptHandlerProbe*>(user);
#if defined(_WIN64) && defined(_MSC_VER)
    const auto* tls_array = reinterpret_cast<const uintptr_t*>(__readgsqword(0x58u));
    if (!tls_array || tls_array[0] == 0u)
        return;
    const auto* const slot0 = reinterpret_cast<const uint8_t*>(tls_array[0]);
    uintptr_t read_machine = 0u;
    std::memcpy(&read_machine, slot0 + 0x1478u, sizeof(read_machine));
    if (read_machine == 0u)
        return;
    const auto* const machine = reinterpret_cast<const uint8_t*>(read_machine);
    uintptr_t read_record = 0u;
    std::memcpy(&read_record, machine + 0x8u, sizeof(read_record));
    if (read_record == 0u)
        return;
    const auto* const record = reinterpret_cast<const uint8_t*>(read_record);
    uint32_t state = 0u;
    std::memcpy(&state, record + 0x344u, sizeof(state));
    if (state == 7u)
        return;
    uintptr_t read_handler = 0u;
    std::memcpy(&read_handler, record + 0x378u, sizeof(read_handler));
    probe.ready = read_handler != 0u;
#else
    (void)probe;
#endif
}

bool has_valid_title_script() noexcept
{
    ScriptHandlerProbe probe{};
    const auto report = vise::core::invoke_guarded(script_handler_probe_thunk, &probe);
    return !report.faulted && probe.ready;
}

void log_game_ui_message(void*, const char* text) noexcept
{
    try {
        log_runtime_message(VISE_LOG_WARN, text ? std::string_view(text) : std::string_view{});
    } catch (...) {
    }
}

bool extract_gta6_native_hash_from_stub(const uint8_t* entry,
                                        const uint8_t* image_begin,
                                        const uint8_t* image_end,
                                        uint64_t expected_hash,
                                        uint64_t& out_hash,
                                        const uint8_t* function_end = nullptr) noexcept
{
    if (!entry || !image_begin || !image_end || entry < image_begin || entry >= image_end)
        return false;

    // The compare and the jump must sit inside the handler itself. A caller that knows
    // the function's end (a .pdata entry) passes it, so a short function just before a
    // native handler cannot borrow that handler's compare and hash. The jump target may
    // still lie anywhere in the image.
    const uint8_t* code_end = image_end;
    if (function_end) {
        if (function_end <= entry)
            return false;
        code_end = std::min(function_end, image_end);
    }
    const auto avail = static_cast<std::size_t>(code_end - entry);
    if (avail < 6u)
        return false;

    // Locate `cmp dword ptr [rcx+10h], 0` (83 79 10 00) within the handler prologue.
    // 64 bytes: handlers that save XMM registers first (the sprite draws) put
    // the check at byte 36.
    const std::size_t cmp_limit = std::min<std::size_t>(avail, 64u);
    std::size_t cmp_pos = 0u;
    bool found_cmp = false;
    for (std::size_t i = 0u; i + 4u <= cmp_limit; ++i) {
        if (entry[i] == 0x83u && entry[i + 1u] == 0x79u &&
            entry[i + 2u] == 0x10u && entry[i + 3u] == 0x00u) {
            cmp_pos = i + 4u;
            found_cmp = true;
            break;
        }
    }
    if (!found_cmp)
        return false;

    // Follow `js short` (78 rel8) or `js near` (0F 88 rel32) to the embedded hash block.
    const std::size_t jmp_limit = std::min<std::size_t>(avail, 80u);
    const auto entry_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry));
    uint64_t target_addr = 0u;
    bool found_jmp = false;
    for (std::size_t i = cmp_pos; i < cmp_pos + 12u && i + 2u <= jmp_limit; ++i) {
        if (entry[i] == 0x78u) {
            const auto rel8 = static_cast<int8_t>(entry[i + 1u]);
            target_addr = entry_addr + static_cast<uint64_t>(i + 2u) +
                          static_cast<uint64_t>(static_cast<int64_t>(rel8));
            found_jmp = true;
            break;
        }
        if (i + 6u <= jmp_limit && entry[i] == 0x0Fu && entry[i + 1u] == 0x88u) {
            int32_t rel32 = 0;
            std::memcpy(&rel32, entry + i + 2u, sizeof(rel32));
            target_addr = entry_addr + static_cast<uint64_t>(i + 6u) +
                          static_cast<uint64_t>(static_cast<int64_t>(rel32));
            found_jmp = true;
            break;
        }
    }
    if (!found_jmp)
        return false;

    const auto img_lo = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image_begin));
    const auto img_hi = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image_end));
    if (target_addr < img_lo || target_addr >= img_hi)
        return false;

    const std::size_t hash_block_avail =
        std::min<std::size_t>(static_cast<std::size_t>(img_hi - target_addr), 24u);
    if (hash_block_avail < 10u)
        return false;

    const auto* hash_block =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(target_addr));

    // Match `mov r64, imm64` (48 B8..BF <u64> or 49 B8..BF <u64>).
    for (std::size_t i = 0u; i + 10u <= hash_block_avail; ++i) {
        if ((hash_block[i] == 0x48u || hash_block[i] == 0x49u) &&
            hash_block[i + 1u] >= 0xB8u && hash_block[i + 1u] <= 0xBFu) {
            uint64_t imm = 0u;
            std::memcpy(&imm, hash_block + i + 2u, sizeof(imm));
            if (expected_hash != 0u) {
                if (imm == expected_hash) {
                    out_hash = imm;
                    return true;
                }
            } else if (imm != 0u) {
                out_hash = imm;
                return true;
            }
        }
    }
    return false;
}

struct VerifyNativeHandlerContext {
    const uint8_t* entry = nullptr;
    const uint8_t* image_begin = nullptr;
    const uint8_t* image_end = nullptr;
    uint64_t expected_hash = 0u;
    bool matched = false;
};

void verify_native_handler_thunk(void* user)
{
    auto& ctx = *static_cast<VerifyNativeHandlerContext*>(user);
    uint64_t extracted = 0u;
    ctx.matched = extract_gta6_native_hash_from_stub(
        ctx.entry, ctx.image_begin, ctx.image_end, ctx.expected_hash, extracted);
}

bool verify_gta6_native_handler(const void* handler_addr,
                                uint64_t image_base,
                                uint32_t image_size,
                                uint64_t expected_hash) noexcept
{
    if (!handler_addr || image_base == 0u || image_size == 0u || expected_hash == 0u)
        return false;
    const auto* image_begin =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    VerifyNativeHandlerContext ctx{
        static_cast<const uint8_t*>(handler_addr),
        image_begin,
        image_begin + image_size,
        expected_hash,
        false,
    };
    const auto report = vise::core::invoke_guarded(verify_native_handler_thunk, &ctx);
    return !report.faulted && ctx.matched;
}

struct DiscoveredNativeHandler {
    uint64_t hash = 0u;
    void* handler_addr = nullptr;
};

struct PdataDirectoryContext {
    const uint8_t* image_begin = nullptr;
    uint32_t image_size = 0u;
    uint32_t exception_rva = 0u;
    uint32_t exception_size = 0u;
    bool valid = false;
};

void read_pdata_directory_thunk(void* user)
{
    auto& ctx = *static_cast<PdataDirectoryContext*>(user);
    if (!ctx.image_begin || ctx.image_size < sizeof(IMAGE_DOS_HEADER))
        return;

    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, ctx.image_begin, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0)
        return;

    const auto nt_off = static_cast<uint64_t>(dos.e_lfanew);
    if (nt_off > ctx.image_size || (ctx.image_size - nt_off) < sizeof(IMAGE_NT_HEADERS64))
        return;

    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, ctx.image_begin + nt_off, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }

    constexpr uint32_t min_opt_size =
        static_cast<uint32_t>(offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
                              (IMAGE_DIRECTORY_ENTRY_EXCEPTION + 1u) *
                                  sizeof(IMAGE_DATA_DIRECTORY));
    if (nt.FileHeader.SizeOfOptionalHeader < min_opt_size ||
        nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        return;
    }

    const IMAGE_DATA_DIRECTORY exc_dir =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc_dir.VirtualAddress == 0u ||
        exc_dir.Size < sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) ||
        exc_dir.VirtualAddress >= ctx.image_size ||
        exc_dir.Size > (ctx.image_size - exc_dir.VirtualAddress)) {
        return;
    }

    ctx.exception_rva = exc_dir.VirtualAddress;
    ctx.exception_size = exc_dir.Size;
    ctx.valid = true;
}

struct PdataScanBatchContext {
    const uint8_t* image_begin = nullptr;
    const uint8_t* image_end = nullptr;
    const IMAGE_RUNTIME_FUNCTION_ENTRY* table = nullptr;
    std::size_t entry_count = 0u;
    std::atomic<std::size_t> cursor{0u};
    DiscoveredNativeHandler* out_buffer = nullptr;
    std::size_t out_capacity = 0u;
    std::atomic<std::size_t> out_count{0u};
};

static_assert(std::is_trivially_destructible_v<PdataScanBatchContext>);

void scan_pdata_batch_thunk(void* user)
{
    auto& ctx = *static_cast<PdataScanBatchContext*>(user);
    const auto image_size = static_cast<std::size_t>(ctx.image_end - ctx.image_begin);
    std::size_t cursor = ctx.cursor.load(std::memory_order_relaxed);
    std::size_t out_count = ctx.out_count.load(std::memory_order_relaxed);

    while (cursor < ctx.entry_count && out_count < ctx.out_capacity) {
        const std::size_t idx = cursor++;
        ctx.cursor.store(cursor, std::memory_order_relaxed);

        IMAGE_RUNTIME_FUNCTION_ENTRY rf{};
        std::memcpy(&rf, ctx.table + idx, sizeof(rf));
        if (rf.BeginAddress == 0u || rf.BeginAddress >= image_size)
            continue;

        if (rf.EndAddress <= rf.BeginAddress)
            continue;
        const uint8_t* entry_ptr = ctx.image_begin + rf.BeginAddress;
        const uint8_t* function_end =
            rf.EndAddress < image_size ? ctx.image_begin + rf.EndAddress : ctx.image_end;
        uint64_t hash = 0u;
        if (extract_gta6_native_hash_from_stub(entry_ptr, ctx.image_begin, ctx.image_end, 0u,
                                               hash, function_end)) {
            ctx.out_buffer[out_count++] = DiscoveredNativeHandler{
                hash,
                const_cast<uint8_t*>(entry_ptr),
            };
            ctx.out_count.store(out_count, std::memory_order_relaxed);
        }
    }
}

std::vector<DiscoveredNativeHandler> discover_pdata_native_handlers(uint64_t image_base,
                                                                    uint32_t image_size)
{
    std::vector<DiscoveredNativeHandler> discovered;
    if (image_base == 0u || image_size < sizeof(IMAGE_DOS_HEADER))
        return discovered;

    const auto* image_begin =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    const uint8_t* image_end = image_begin + image_size;

    PdataDirectoryContext dir_ctx{};
    dir_ctx.image_begin = image_begin;
    dir_ctx.image_size = image_size;
    const auto dir_report = vise::core::invoke_guarded(read_pdata_directory_thunk, &dir_ctx);
    if (dir_report.faulted || !dir_ctx.valid)
        return discovered;

    const auto* table = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(
        image_begin + dir_ctx.exception_rva);
    const std::size_t entry_count =
        static_cast<std::size_t>(dir_ctx.exception_size) / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);

    constexpr std::size_t max_faults = 64u;
    std::size_t faults = 0u;
    std::size_t cursor = 0u;
    std::array<DiscoveredNativeHandler, 256> batch{};

    while (cursor < entry_count && faults < max_faults) {
        PdataScanBatchContext scan_ctx{};
        scan_ctx.image_begin = image_begin;
        scan_ctx.image_end = image_end;
        scan_ctx.table = table;
        scan_ctx.entry_count = entry_count;
        scan_ctx.cursor.store(cursor, std::memory_order_relaxed);
        scan_ctx.out_buffer = batch.data();
        scan_ctx.out_capacity = batch.size();
        scan_ctx.out_count.store(0u, std::memory_order_relaxed);

        const auto report = vise::core::invoke_guarded(scan_pdata_batch_thunk, &scan_ctx);
        const std::size_t produced =
            std::min<std::size_t>(scan_ctx.out_count.load(std::memory_order_relaxed),
                                  batch.size());
        for (std::size_t i = 0u; i < produced; ++i)
            discovered.push_back(batch[i]);

        const std::size_t next_cursor = scan_ctx.cursor.load(std::memory_order_relaxed);
        if (report.faulted) {
            ++faults;
            cursor = (next_cursor > cursor) ? next_cursor : (cursor + 1u);
        } else {
            cursor = next_cursor;
            if (produced == 0u && cursor < entry_count)
                break;
        }
    }

    return discovered;
}

struct LiveNativeInvokeContext {
    Gta6NativeHandlerFn handler = nullptr;
    Gta6NativeCallCtx* call_ctx = nullptr;
};

void invoke_gta6_native_thunk(void* user)
{
    const auto& ctx = *static_cast<const LiveNativeInvokeContext*>(user);
    ctx.handler(ctx.call_ctx);
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept;
void log_runtime_info(std::string_view message) noexcept;
void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept;
std::string format_hex_u32(uint32_t value);
std::string format_hex_u64(uint64_t value);
bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept;

// VISE::_SHOW_HINT turns itself off after a fault; this says where.
void log_hud_hint_fault(const char* step,
                        const void* target,
                        const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::hud_hint_native_name) + ": game " + step +
                              " faulted; hints are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Checks the game code `hook` pins, resolves its addresses into `state` and
// registers VISE::_SHOW_HINT. Returns why the native is not offered, or ""
// when it is. The eight functions it calls must lie in executable game code;
// the lock and the two vtables are data.
std::string offer_hud_hint(const vise::core::HudHintHook& hook,
                           uint64_t image_base,
                           uint32_t image_size,
                           vise::core::HudHintNative& state,
                           vise::core::NativeRegistry& registry)
{
    for (const auto& check : hook.code_checks) {
        const bool inside = static_cast<uint64_t>(check.rva) + check.bytes.size() <=
                            static_cast<uint64_t>(image_size);
        if (!inside || !code_bytes_match(reinterpret_cast<const void*>(
                                             static_cast<uintptr_t>(image_base + check.rva)),
                                         check.bytes)) {
            return "the game code at " + format_hex_u32(check.rva) +
                   " is not what the profile expects";
        }
    }
    if (!vise::core::resolve_hud_hint(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"message_manager", reinterpret_cast<const void*>(state.game.message_manager)},
        {"allocate", reinterpret_cast<const void*>(state.game.allocate)},
        {"base_init", reinterpret_cast<const void*>(state.game.base_init)},
        {"part_init", reinterpret_cast<const void*>(state.game.part_init)},
        {"set_string", reinterpret_cast<const void*>(state.game.set_string)},
        {"post", reinterpret_cast<const void*>(state.game.post)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_hud_hint_fault;
    if (registry.contains(vise::core::hud_hint_native_hash) ||
        registry.register_native(vise::core::hud_hint_native_hash, &vise::core::hud_hint_native,
                                 &state, vise::core::hud_hint_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_INTERACTION_PROMPT_TEXT turns itself off after a fault; this says
// where.
void log_interaction_text_fault(const char* step,
                                const void* target,
                                const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::interaction_text_native_name) + ": game " +
                              step + " faulted; prompt text is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Stops the game's watchdog thread (vise/game_watchdog.hpp) through the byte
// that `located` (hooks.game_watchdog.locate) found. Returns why it was not
// stopped, or "" when it was. The byte must be writable game data.
std::string stop_game_watchdog_in_game(const vise::core::LocatorResult& located,
                                       uint64_t image_base,
                                       uint32_t image_size)
{
    if (!located.ok)
        return "its code pattern was not found (" + located.error + ")";
    const auto rva = located.rva(vise::core::game_watchdog_locate_step);
    if (!rva.has_value())
        return "its code pattern has no step named 'quit_flag'";
    if (*rva >= image_size)
        return "its code pattern led outside the game";
    auto* flag = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image_base + *rva));
    MEMORY_BASIC_INFORMATION mbi{};
    constexpr DWORD kWritable = PAGE_READWRITE | PAGE_WRITECOPY;
    if (!VirtualQuery(flag, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u || (mbi.Protect & kWritable) == 0u) {
        return "its code pattern led to rva=" + format_hex_u32(*rva) +
               ", which is not writable game data";
    }
    if (!vise::core::stop_game_watchdog(flag))
        return "setting its flag at rva=" + format_hex_u32(*rva) + " faulted";
    return "";
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_INTERACTION_PROMPT_TEXT. Returns why the
// native is not offered, or "" when it is. The three functions it calls must
// lie in executable game code; the lock is data.
std::string offer_interaction_text(const vise::core::InteractionTextHook& hook,
                                   uint64_t image_base,
                                   uint32_t image_size,
                                   vise::core::InteractionTextNative& state,
                                   vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_interaction_text(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"set_text", reinterpret_cast<const void*>(state.game.set_text)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_interaction_text_fault;
    if (registry.contains(vise::core::interaction_text_native_hash) ||
        registry.register_native(vise::core::interaction_text_native_hash,
                                 &vise::core::interaction_text_native, &state,
                                 vise::core::interaction_text_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_LOAD_OUTFIT_COLLECTION's fault latch: one for the whole process, so a
// core restart inside the same game keeps the native off after a fault.
std::atomic<bool> g_outfit_collections_faulted{false};

// VISE::_LOAD_OUTFIT_COLLECTION turns itself off after a fault; this says so.
void log_outfit_collections_fault(const void* target,
                                  const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::outfit_collection_load_native_name) +
                              ": game load faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the address `hook` holds (found by its code pattern) into `state`
// and registers VISE::_LOAD_OUTFIT_COLLECTION. Returns why the native is not
// offered, or "" when it is. The function it calls must lie in executable game
// code.
std::string offer_outfit_collections(const vise::core::OutfitCollectionsHook& hook,
                                     uint64_t image_base,
                                     uint32_t image_size,
                                     vise::core::OutfitCollectionsNative& state,
                                     vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_outfit_collections(hook, image_base, image_size, state.game))
        return "its address lies outside the game";
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.request), image_base,
                                 image_size)) {
        state.game = {};
        return "its request address is not executable game code";
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_outfit_collections_fault;
    state.fault_latch = &g_outfit_collections_faulted;
    if (registry.contains(vise::core::outfit_collection_load_native_hash) ||
        registry.register_native(vise::core::outfit_collection_load_native_hash,
                                 &vise::core::outfit_collection_load_native, &state,
                                 vise::core::outfit_collection_load_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_CREATE_VEHICLE turns itself off after a fault; this says so.
void log_vehicle_create_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::vehicle_create_native_name) +
                              ": game submit faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the address `hook` holds (found by its code pattern) into `state`
// and registers VISE::_CREATE_VEHICLE. Returns why the native is not offered,
// or "" when it is. The function it calls must lie in executable game code.
std::string offer_vehicle_create(const vise::core::VehicleCreateHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 vise::core::VehicleCreateNative& state,
                                 vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_vehicle_create(hook, image_base, image_size, state.game))
        return "its address lies outside the game";
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.submit), image_base,
                                 image_size)) {
        state.game = {};
        return "its submit address is not executable game code";
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_vehicle_create_fault;
    if (registry.contains(vise::core::vehicle_create_native_hash) ||
        registry.register_native(vise::core::vehicle_create_native_hash,
                                 &vise::core::vehicle_create_native, &state,
                                 vise::core::vehicle_create_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

void log_objective_text_fault(const char* step,
                              const void* target,
                              const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::objective_show_native_name) + ": game " + step +
                              " faulted; objectives are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

std::string offer_objective_text(const vise::core::ObjectiveTextHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 vise::core::ObjectiveTextNative& state,
                                 vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_objective_text(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"manager", reinterpret_cast<const void*>(state.game.manager)},
        {"set_text", reinterpret_cast<const void*>(state.game.set_text)},
        {"print", reinterpret_cast<const void*>(state.game.print)},
        {"clear", reinterpret_cast<const void*>(state.game.clear)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_objective_text_fault;
    if (registry.contains(vise::core::objective_show_native_hash) ||
        registry.contains(vise::core::objective_clear_native_hash) ||
        registry.register_native(vise::core::objective_show_native_hash,
                                 &vise::core::objective_show_native, &state,
                                 vise::core::objective_show_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::objective_clear_native_hash,
                                 &vise::core::objective_clear_native, &state,
                                 vise::core::objective_clear_native_name) != VISE_OK) {
        (void)registry.unregister_native(vise::core::objective_show_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL turn themselves off after
// a fault; this says where.
void log_text_labels_fault(const char* step,
                           const void* target,
                           const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::text_label_set_native_name) + ": game " + step +
                              " faulted; text labels are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL.
// Returns why they are not offered, or "" when they are. The functions they
// call must lie in executable game code; the lock is data.
std::string offer_text_labels(const vise::core::TextLabelsHook& hook,
                              uint64_t image_base,
                              uint32_t image_size,
                              vise::core::TextLabelsNative& state,
                              vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_text_labels(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"find_entry", reinterpret_cast<const void*>(state.game.find_entry)},
        {"get_words", state.game.get_words},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_text_labels_fault;
    if (registry.contains(vise::core::text_label_set_native_hash) ||
        registry.contains(vise::core::text_label_clear_native_hash) ||
        registry.register_native(vise::core::text_label_set_native_hash,
                                 &vise::core::text_label_set_native, &state,
                                 vise::core::text_label_set_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::text_label_clear_native_hash,
                                 &vise::core::text_label_clear_native, &state,
                                 vise::core::text_label_clear_native_name) != VISE_OK) {
        // Set without clear would leave words no script can take back.
        (void)registry.unregister_native(vise::core::text_label_set_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_ADD_TEXT_MESSAGE turns itself off after a fault, or when the game's
// array or object function returns something that is not what was asked for;
// this says where.
void log_text_messages_fault(const char* step,
                             const void* target,
                             const vise::core::FaultReport& report) noexcept
{
    try {
        if (report.faulted) {
            log_runtime_fault(std::string(vise::core::text_message_add_native_name) + ": game " +
                                  step + " faulted; it is off until the game restarts",
                              target, report);
        } else {
            log_runtime_info(std::string(vise::core::text_message_add_native_name) + ": game " +
                             step + " did not return the array or object asked for; it is off until the game restarts");
        }
    } catch (...) {
    }
}

// VISE::_CREATE_PED turns itself off after a fault; this says where.
void log_ped_spawn_fault(const char* step,
                         const void* target,
                         const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::ped_spawn_native_name) + ": game " + step +
                              " faulted; ped creation is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_ADD_TEXT_MESSAGE. Returns why it is not
// offered, or "" when it is. The functions it calls must lie in executable
// game code; the rest is data.
std::string offer_text_messages(const vise::core::TextMessagesHook& hook,
                                uint64_t image_base,
                                uint32_t image_size,
                                vise::core::TextMessagesNative& state,
                                vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_text_messages(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"enter_heap", reinterpret_cast<const void*>(state.game.enter_heap)},
        {"leave_heap", reinterpret_cast<const void*>(state.game.leave_heap)},
        {"new_array", reinterpret_cast<const void*>(state.game.new_array)},
        {"new_object", reinterpret_cast<const void*>(state.game.new_object)},
        {"lock_heap", reinterpret_cast<const void*>(state.game.lock_heap)},
        {"unlock_heap", reinterpret_cast<const void*>(state.game.unlock_heap)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    const std::pair<const char*, const void*> data[] = {
        {"tables", state.game.tables},         {"array_type", state.game.array_type},
        {"heap_base", state.game.heap_base},   {"young_base", state.game.young_base},
        {"card_table", state.game.card_table}, {"heaps", state.game.heaps},
    };
    for (const auto& [name, address] : data) {
        if (is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base, image_size) ||
            !is_readable_addr(reinterpret_cast<uintptr_t>(address), sizeof(uint64_t))) {
            state.game = {};
            return std::string("its ") + name + " address is not readable game data";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.readable_from = &readable_run_from;
    state.on_fault = &log_text_messages_fault;
    if (registry.contains(vise::core::text_message_add_native_hash) ||
        registry.register_native(vise::core::text_message_add_native_hash,
                                 &vise::core::text_message_add_native, &state,
                                 vise::core::text_message_add_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// --- Ped spawn task token -------------------------------------------------
// An async spawn is bound to the current script program's task record.
// PED::_CREATE_PED_OUTFIT_VARIANT takes that record's token in its last cell;
// without it the dispatcher cannot bind the task and the next heap scan
// crashes. The token is found the same way vise-menu finds it: the current
// program comes from the script thread in TLS, then its type-range table is
// scanned for the ped task type hash.
constexpr uint64_t kPedTaskTypeHash = 0x50C400F33D4A0D55ull;

uintptr_t read_tls_block(int32_t slot) noexcept
{
    if (slot < 0 || slot >= 128)
        return 0u;
#if defined(_MSC_VER) && defined(_M_X64)
    const uintptr_t tls_array = static_cast<uintptr_t>(__readgsqword(0x58u));
    if (tls_array < 0x10000u)
        return 0u;
    uintptr_t block = 0u;
    if (!is_readable_addr(tls_array + static_cast<uintptr_t>(slot) * sizeof(uintptr_t),
                          sizeof(block)))
        return 0u;
    std::memcpy(&block,
                reinterpret_cast<const void*>(tls_array +
                                              static_cast<uintptr_t>(slot) * sizeof(uintptr_t)),
                sizeof(block));
    return block >= 0x10000u ? block : 0u;
#else
    return 0u;
#endif
}

struct ProgramGetterCall {
    uintptr_t fn = 0u;
    uintptr_t ctx = 0u;
    uintptr_t program = 0u;
};

void program_getter_thunk(void* user)
{
    auto& call = *static_cast<ProgramGetterCall*>(user);
    call.program = reinterpret_cast<uintptr_t (*)(uintptr_t)>(call.fn)(call.ctx);
}

uintptr_t program_via_tls_slot(int32_t slot) noexcept
{
    const uintptr_t block = read_tls_block(slot);
    if (block == 0u || !is_readable_addr(block + 0x1478u, sizeof(uintptr_t)))
        return 0u;
    uintptr_t ctx = 0u;
    std::memcpy(&ctx, reinterpret_cast<const void*>(block + 0x1478u), sizeof(ctx));
    if (ctx < 0x10000u || !is_readable_addr(ctx + 0x40u, 2u * sizeof(uintptr_t)))
        return 0u;
    uintptr_t frame_base = 0u;
    uintptr_t cur_frame = 0u;
    std::memcpy(&frame_base, reinterpret_cast<const void*>(ctx + 0x40u), sizeof(frame_base));
    std::memcpy(&cur_frame, reinterpret_cast<const void*>(ctx + 0x48u), sizeof(cur_frame));
    if (frame_base < 0x10000u || cur_frame < frame_base)
        return 0u;
    uintptr_t vtbl = 0u;
    std::memcpy(&vtbl, reinterpret_cast<const void*>(ctx), sizeof(vtbl));
    const uintptr_t image_base = g_script_bridge.image_base;
    const uintptr_t image_size = g_script_bridge.image_size;
    if (image_base == 0u || image_size == 0u || vtbl < image_base ||
        vtbl >= image_base + image_size ||
        !is_readable_addr(vtbl + 0x20u, sizeof(uintptr_t)))
        return 0u;
    uintptr_t get_program = 0u;
    std::memcpy(&get_program, reinterpret_cast<const void*>(vtbl + 0x20u),
                sizeof(get_program));
    if (!is_exec_in_image_bounds(get_program, g_script_bridge.image_base,
                                 g_script_bridge.image_size))
        return 0u;
    ProgramGetterCall call{get_program, ctx, 0u};
    const auto report = vise::core::invoke_guarded(program_getter_thunk, &call);
    return report.faulted ? 0u : call.program;
}

uintptr_t current_script_program() noexcept
{
    for (int32_t slot = 0; slot < 128; ++slot) {
        if (const uintptr_t program = program_via_tls_slot(slot); program != 0u)
            return program;
    }
    return 0u;
}

uint32_t find_ped_task_token_impl() noexcept
{
    static uintptr_t cached_program = 0u;
    static uint32_t cached_token = 0u;
    const uintptr_t program = current_script_program();
    if (program == 0u)
        return 0u;
    if (program == cached_program)
        return cached_token;

    uint32_t range_count = 0u;
    uintptr_t table = 0u;
    if (!is_readable_addr(program + 0x144u, 12u))
        return 0u;
    std::memcpy(&range_count, reinterpret_cast<const void*>(program + 0x144u),
                sizeof(range_count));
    std::memcpy(&table, reinterpret_cast<const void*>(program + 0x148u), sizeof(table));
    if (range_count == 0u || range_count > 64u ||
        !is_readable_addr(table, static_cast<std::size_t>(range_count) * 24u))
        return 0u;

    struct TypeRangeEntry {
        uintptr_t mod;
        uint64_t reserved;
        uint32_t base_token;
        uint32_t end_token;
    };
    static_assert(sizeof(TypeRangeEntry) == 24u);
    constexpr uint32_t kRecordStride = 136u;
    constexpr uint32_t kBatch = 64u;
    // One spawn scans a bounded number of blocks; a missing token refuses the
    // spawn instead of stalling the script thread.
    constexpr uint32_t kMaxBlocks = 8192u;
    uint32_t blocks = 0u;

    for (uint32_t i = 0u; i < range_count; ++i) {
        if (blocks >= kMaxBlocks)
            break;
        TypeRangeEntry entry{};
        std::memcpy(&entry,
                    reinterpret_cast<const void*>(table +
                                                  static_cast<uintptr_t>(i) * sizeof(entry)),
                    sizeof(entry));
        if (entry.mod < 0x10000u || entry.end_token <= entry.base_token ||
            (entry.end_token - entry.base_token) > 200000u ||
            !is_readable_addr(entry.mod + 0x30u, sizeof(uintptr_t)))
            continue;
        uintptr_t records = 0u;
        std::memcpy(&records, reinterpret_cast<const void*>(entry.mod + 0x30u),
                    sizeof(records));
        if (records < 0x10000u)
            continue;
        for (uint32_t first = entry.base_token; first < entry.end_token; first += kBatch) {
            if (blocks >= kMaxBlocks)
                break;
            ++blocks;
            const uint32_t n = std::min<uint32_t>(kBatch, entry.end_token - first);
            const uintptr_t block =
                records + static_cast<uintptr_t>(first - entry.base_token) * kRecordStride;
            const std::size_t bytes = static_cast<std::size_t>(n) * kRecordStride;
            if (!is_readable_addr(block, bytes))
                break;
            for (uint32_t t = 0u; t < n; ++t) {
                uint64_t hash = 0u;
                std::memcpy(&hash,
                            reinterpret_cast<const void*>(block +
                                                          static_cast<uintptr_t>(t) *
                                                              kRecordStride + 0x10u),
                            sizeof(hash));
                if (hash == kPedTaskTypeHash) {
                    cached_program = program;
                    cached_token = first + t;
                    return cached_token;
                }
            }
        }
    }
    cached_program = program;
    cached_token = 0u;
    return 0u;
}

// Registers VISE::_CREATE_PED when this profile's build has the two game
// functions it calls at their verified addresses. Returns why the native is
// not offered, or "" when it is.
std::string offer_ped_spawn(uint64_t image_base,
                            uint32_t image_size,
                            vise::core::PedSpawnNative& state,
                            vise::core::NativeRegistry& registry)
{
    // Both addresses are verified for 1.0.2.1 only; another build gets no
    // native rather than a call into whatever now sits at these RVAs.
    constexpr uint32_t create_ped_rva = 0x04BC8DC0u;   // PED::_CREATE_PED_OUTFIT
    constexpr uint32_t request_model_rva = 0x04461060u; // STREAMING::REQUEST_MODEL
    constexpr uint32_t pin_task_rva = 0x0381A110u;      // strong-handle pin helper
    const uint64_t create_ped = image_base + create_ped_rva;
    const uint64_t request_model = image_base + request_model_rva;
    const uint64_t pin_task = image_base + pin_task_rva;
    if (!is_exec_in_image_bounds(create_ped, image_base, image_size))
        return "PED::_CREATE_PED_OUTFIT is not executable game code";
    if (!is_exec_in_image_bounds(request_model, image_base, image_size))
        return "STREAMING::REQUEST_MODEL is not executable game code";
    if (!is_exec_in_image_bounds(pin_task, image_base, image_size))
        return "the task pin helper is not executable game code";

    state.game.create_ped = reinterpret_cast<void*>(create_ped);
    state.game.request_model = reinterpret_cast<void*>(request_model);
    state.pin_task = reinterpret_cast<void (*)(void*, void*)>(pin_task);
    state.natives = &registry;
    state.find_ped_task_token = &find_ped_task_token_impl;
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_ped_spawn_fault;
    if (registry.contains(vise::core::ped_spawn_native_hash) ||
        registry.register_native(vise::core::ped_spawn_native_hash,
                                 &vise::core::ped_spawn_native, &state,
                                 vise::core::ped_spawn_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

vise_status_t live_gta6_native_trampoline(void* user,
                                          vise::core::NativeCallContext& ctx) noexcept
{
    const auto handler = reinterpret_cast<Gta6NativeHandlerFn>(user);
    if (!handler)
        return VISE_ERR_INTERNAL;
    if (!has_valid_title_thread_tls())
        return VISE_ERR_UNAVAILABLE;

    // 32-byte alignment satisfies AVX2 vmovaps/vmovups instructions emitted by GTA VI 1.0.2.1
    // native handlers. Some struct-returning natives (e.g. OBJECT::_COMPUTE_OBJECT_PATH_POINT
    // 0xFCE6DF4CC56FA9C8) write up to 80 bytes (10 qwords) via AVX2 vmovups ymm into
    // Gta6NativeCallCtx::result; a 128-byte (16-qword) zeroed scratch buffer prevents any
    // stack overflow while preserving ABI 1.1's 4-qword return copy into ctx.returns.
    constexpr std::size_t kGta6ResultScratchQwords = 16u;
    static_assert(kGta6ResultScratchQwords * sizeof(uint64_t) >= 128u);
    static_assert(kGta6ResultScratchQwords >= vise::core::NativeCallContext::max_native_returns);

    alignas(32) uint64_t args_buf[vise::core::NativeCallContext::max_native_args]{};
    alignas(32) uint64_t res_buf[kGta6ResultScratchQwords]{};

    const uint32_t count =
        ctx.arg_count <= vise::core::NativeCallContext::max_native_args
            ? ctx.arg_count
            : static_cast<uint32_t>(vise::core::NativeCallContext::max_native_args);
    for (uint32_t i = 0u; i < count; ++i)
        args_buf[i] = ctx.args[i];

    Gta6NativeCallCtx native_ctx{
        args_buf,
        res_buf,
        static_cast<int32_t>(count),
        0,
    };
    LiveNativeInvokeContext invoke_ctx{handler, &native_ctx};
    const auto report = vise::core::invoke_guarded(invoke_gta6_native_thunk, &invoke_ctx);
    if (report.faulted) {
        log_runtime_fault("live native trampoline faulted", user, report);
        return VISE_ERR_INTERNAL;
    }

    ctx.return_count = static_cast<uint32_t>(vise::core::NativeCallContext::max_native_returns);
    for (uint32_t i = 0u; i < ctx.return_count; ++i)
        ctx.returns[i] = res_buf[i];
    return VISE_OK;
}

constexpr uint64_t kScriptPedTaskTypeHash     = 0x50C400F33D4A0D55ULL;
constexpr uint64_t kScriptObjectTaskTypeHash  = 0x5A67CA801EB43EC7ULL;
constexpr uint64_t kScriptVehicleTaskTypeHash = 0xB160382E3F59FF92ULL;

constexpr uint8_t kScriptTaskFlagPed     = 0x01u;
constexpr uint8_t kScriptTaskFlagObject  = 0x02u;
constexpr uint8_t kScriptTaskFlagVehicle = 0x04u;
constexpr uint8_t kScriptTaskFlagAll     = kScriptTaskFlagPed | kScriptTaskFlagObject | kScriptTaskFlagVehicle;

constexpr uintptr_t kMaxUserAddress = 0x00007FFFFFFEFFFFull;
constexpr DWORD kReadProtectMask =
    PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u)
        return false;
    if (addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u))
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u)
        return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + bytes) <= region_end;
}

// How far memory can be read from `address` on, `max` at most: the committed,
// readable pages of the allocation `address` is in, up to the first gap. The
// script heap is one such run; what the game maps after it is not searched.
std::size_t readable_run_from(uint64_t address, std::size_t max) noexcept
{
    if (address < 0x10000u || address > kMaxUserAddress)
        return 0u;
    uint64_t at = address;
    const uint64_t end = address + std::min<uint64_t>(max, kMaxUserAddress + 1u - address);
    const void* allocation = nullptr;
    while (at < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(at)), &mbi,
                          sizeof(mbi)))
            break;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
            (mbi.Protect & kReadProtectMask) == 0u)
            break;
        if (!allocation)
            allocation = mbi.AllocationBase;
        else if (mbi.AllocationBase != allocation)
            break;
        const uint64_t region_end =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (region_end <= at)
            break;
        at = region_end;
    }
    return static_cast<std::size_t>(std::min(at, end) - address);
}

bool is_readable_addr_cached_locked(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u ||
        addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u)) {
        return false;
    }
    const uintptr_t end = addr + bytes;
    for (const auto& entry : g_script_bridge.region_cache) {
        if (addr >= entry.base && end <= entry.end)
            return true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u) {
        return false;
    }
    const uintptr_t region_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t region_end = region_base + mbi.RegionSize;
    if (end > region_end)
        return false;
    g_script_bridge.region_cache[g_script_bridge.region_cache_cursor] =
        ScriptReadableRegionEntry{region_base, region_end};
    g_script_bridge.region_cache_cursor =
        (g_script_bridge.region_cache_cursor + 1u) % g_script_bridge.region_cache.size();
    return true;
}

bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept
{
    if (img_base == 0u || img_size == 0u || addr < img_base || addr >= img_base + img_size)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
           (mbi.Protect & kExecMask) != 0u;
}

struct ScriptThreadProbeContext {
    void* script_thread = nullptr;
    uint64_t img_base = 0u;
    uint32_t img_size = 0u;
    bool want_script_hash = false;
    uint8_t vm_state = 0u;
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uint32_t script_hash = 0u;
};

void probe_script_thread_thunk(void* user)
{
    auto& ctx = *static_cast<ScriptThreadProbeContext*>(user);
    const auto thread_addr = reinterpret_cast<uintptr_t>(ctx.script_thread);
    if (!is_readable_addr_cached_locked(thread_addr, 0x58u))
        return;

    std::memcpy(&ctx.vm_state, reinterpret_cast<const void*>(thread_addr + 0x10u), sizeof(ctx.vm_state));

    if (ctx.want_script_hash) {
        uintptr_t owner_thread = 0u;
        std::memcpy(&owner_thread, reinterpret_cast<const void*>(thread_addr + 0x08u), sizeof(owner_thread));
        if (owner_thread >= 0x10000u &&
            owner_thread <= (std::numeric_limits<uintptr_t>::max)() - 0x2BCu &&
            is_readable_addr_cached_locked(owner_thread + 0x2B8u, sizeof(ctx.script_hash))) {
            std::memcpy(&ctx.script_hash, reinterpret_cast<const void*>(owner_thread + 0x2B8u), sizeof(ctx.script_hash));
        }
    }

    if (ctx.vm_state != 1u)
        return;

    // Verify frame stack is non-empty (m_pCurrentFrame >= m_pFrameStackBase) before calling
    // vtable[4] (scrVmContext::GetProgram @ 0x003DD2E0), which walks backwards from +0x48.
    uintptr_t frame_base = 0u;
    uintptr_t cur_frame = 0u;
    std::memcpy(&frame_base, reinterpret_cast<const void*>(thread_addr + 0x40u), sizeof(frame_base));
    std::memcpy(&cur_frame, reinterpret_cast<const void*>(thread_addr + 0x48u), sizeof(cur_frame));
    if (frame_base < 0x10000u || cur_frame < frame_base)
        return;

    uintptr_t vtbl = 0u;
    std::memcpy(&vtbl, reinterpret_cast<const void*>(thread_addr), sizeof(vtbl));
    uintptr_t fn4 = 0u;
    if (vtbl != 0u && vtbl == g_script_bridge.cached_vtbl && g_script_bridge.cached_get_program_fn != 0u) {
        fn4 = g_script_bridge.cached_get_program_fn;
    } else {
        if (ctx.img_base == 0u || ctx.img_size == 0u ||
            vtbl < ctx.img_base || vtbl >= ctx.img_base + ctx.img_size ||
            !is_readable_addr_cached_locked(vtbl + 0x20u, sizeof(uintptr_t))) {
            return;
        }
        std::memcpy(&fn4, reinterpret_cast<const void*>(vtbl + 0x20u), sizeof(fn4));
        if (!is_exec_in_image_bounds(fn4, ctx.img_base, ctx.img_size))
            return;
        g_script_bridge.cached_vtbl = vtbl;
        g_script_bridge.cached_get_program_fn = fn4;
    }

    using GetProgramFn = uintptr_t (*)(void*);
    const uintptr_t prog = reinterpret_cast<GetProgramFn>(fn4)(ctx.script_thread);
    if (!is_readable_addr_cached_locked(prog, 0x150u))
        return;

    uint32_t count = 0u;
    uintptr_t tab = 0u;
    std::memcpy(&count, reinterpret_cast<const void*>(prog + 0x144u), sizeof(count));
    std::memcpy(&tab, reinterpret_cast<const void*>(prog + 0x148u), sizeof(tab));
    if (count == 0u || count > 64u || !is_readable_addr_cached_locked(tab, 24u))
        return;

    ctx.program = prog;
    ctx.range_count = count;
}

struct ScanProgramTaskFlagsContext {
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uint8_t flags = 0u;
};

void scan_program_task_flags_thunk(void* user)
{
    auto& ctx = *static_cast<ScanProgramTaskFlagsContext*>(user);
    if (!is_readable_addr(ctx.program + 0x144u, 12u))
        return;

    uintptr_t tab = 0u;
    std::memcpy(&tab, reinterpret_cast<const void*>(ctx.program + 0x148u), sizeof(tab));
    const uint32_t count = std::min<uint32_t>(ctx.range_count, 64u);
    if (count == 0u || !is_readable_addr(tab, static_cast<std::size_t>(count) * 24u))
        return;

    struct TypeRangeEntry {
        uintptr_t mod;
        uint64_t reserved;
        uint32_t base_token;
        uint32_t end_token;
    };
    static_assert(sizeof(TypeRangeEntry) == 24u);

    constexpr uint32_t kRecStride = 136u;
    constexpr uint32_t kBatchCount = 64u;
    uint8_t flags = 0u;

    for (uint32_t i = 0u; i < count && flags != kScriptTaskFlagAll; ++i) {
        TypeRangeEntry e{};
        std::memcpy(&e, reinterpret_cast<const void*>(tab + static_cast<uintptr_t>(i) * sizeof(e)), sizeof(e));
        if (e.mod < 0x10000u || e.end_token <= e.base_token || (e.end_token - e.base_token) > 200000u)
            continue;
        if (!is_readable_addr(e.mod + 0x30u, sizeof(uintptr_t)))
            continue;
        uintptr_t recs = 0u;
        std::memcpy(&recs, reinterpret_cast<const void*>(e.mod + 0x30u), sizeof(recs));
        if (recs < 0x10000u)
            continue;

        for (uint32_t first = e.base_token; first < e.end_token && flags != kScriptTaskFlagAll; first += kBatchCount) {
            const uint32_t n = std::min<uint32_t>(kBatchCount, e.end_token - first);
            const uintptr_t blk =
                recs + static_cast<uintptr_t>(first - e.base_token) * static_cast<uintptr_t>(kRecStride);
            const std::size_t bytes = static_cast<std::size_t>(n) * kRecStride;
            if (!is_readable_addr(blk, bytes))
                break;
            for (uint32_t t = 0u; t < n; ++t) {
                uint64_t h = 0u;
                std::memcpy(&h,
                            reinterpret_cast<const void*>(blk + static_cast<uintptr_t>(t) * kRecStride + 0x10u),
                            sizeof(h));
                if (h == kScriptPedTaskTypeHash) {
                    flags |= kScriptTaskFlagPed;
                } else if (h == kScriptObjectTaskTypeHash) {
                    flags |= kScriptTaskFlagObject;
                } else if (h == kScriptVehicleTaskTypeHash) {
                    flags |= kScriptTaskFlagVehicle;
                }
                if (flags == kScriptTaskFlagAll)
                    break;
            }
        }
    }

    ctx.flags = flags;
}

uint8_t lookup_program_task_flags_locked(uintptr_t prog, uint32_t range_count) noexcept
{
    return g_script_bridge.program_cache.lookup_or_scan(
        prog,
        range_count,
        [](uintptr_t program, uint32_t ranges) noexcept -> std::optional<uint8_t> {
            ScanProgramTaskFlagsContext scan_ctx{program, ranges, 0u};
            const auto report = vise::core::invoke_guarded(scan_program_task_flags_thunk, &scan_ctx);
            if (report.faulted)
                return std::nullopt;
            return scan_ctx.flags;
        });
}

// Waits for any in-flight script_tick_detour() dispatch to exit and acquires
// dispatch_lock before resetting scheduler.rich_pin. script_tick_detour()
// mutates rich_pin under dispatch_lock (not g_core_dispatch_mutex); acquiring
// dispatch_lock outside g_core_dispatch_mutex preserves the lock order used by
// script_tick_detour().
void drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds timeout) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (g_script_bridge.in_dispatch.load(std::memory_order_acquire) == 0u &&
            !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            g_script_bridge.scheduler.rich_pin.reset();
            g_script_bridge.dispatch_lock.clear(std::memory_order_release);
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return;
        std::this_thread::yield();
    }
}

// Called on the script thread while a tick is due. True when the game script
// running now has a resource container (or when the profile names no check).
bool script_context_ready(std::chrono::steady_clock::time_point now) noexcept
{
    if (g_script_bridge.context_probe_faulted.load(std::memory_order_acquire))
        return false;
    void* const probe = g_script_bridge.context_probe.load(std::memory_order_acquire);
    if (!probe)
        return true;

    ScriptContextProbeCall call{reinterpret_cast<Gta6ScriptContainerFn>(probe), nullptr};
    const auto report = vise::core::invoke_guarded(script_context_probe_thunk, &call);
    if (report.faulted) {
        g_script_bridge.context_probe_faulted.store(true, std::memory_order_release);
        log_runtime_fault("script-context check faulted; script ticks stopped", probe, report);
        return false;
    }

    if (call.container != nullptr) {
        if (g_script_bridge.warned_waiting) {
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - g_script_bridge.waiting_since);
            try {
                log_runtime_message(VISE_LOG_INFO,
                                    "script ticks resumed: a game script with a resource container ran after " +
                                        std::to_string(waited.count()) + " ms");
            } catch (...) {
            }
        }
        g_script_bridge.waiting = false;
        g_script_bridge.warned_waiting = false;
        return true;
    }

    ++g_script_bridge.window_passed;
    if (!g_script_bridge.waiting) {
        g_script_bridge.waiting = true;
        g_script_bridge.waiting_since = now;
    } else if (!g_script_bridge.warned_waiting &&
               now - g_script_bridge.waiting_since >= std::chrono::seconds(5)) {
        g_script_bridge.warned_waiting = true;
        log_runtime_message(VISE_LOG_WARN,
                            "script ticks paused: no game script with a resource container has run for 5 s");
    }
    return false;
}

// For the first minute with the check on: how many ticks ran and how many
// script contexts were passed over, every 10 s.
void report_script_context_window(std::chrono::steady_clock::time_point now) noexcept
{
    if (!g_script_bridge.context_probe.load(std::memory_order_acquire))
        return;
    ++g_script_bridge.window_ticks;
    if (g_script_bridge.window_start == std::chrono::steady_clock::time_point{}) {
        g_script_bridge.window_start = now;
        return;
    }
    if (now - g_script_bridge.window_start < std::chrono::seconds(10))
        return;
    const uint32_t target_hz = g_script_bridge.configured_tick_hz;
    const bool low_rate =
        target_hz >= 10u &&
        (g_script_bridge.window_ticks * 2u < static_cast<uint64_t>(target_hz) * 10u);
    if (g_script_bridge.reports < 6u || (low_rate && g_script_bridge.low_rate_warnings < 3u)) {
        if (g_script_bridge.reports < 6u)
            ++g_script_bridge.reports;
        if (low_rate)
            ++g_script_bridge.low_rate_warnings;
        try {
            char rate_buf[48]{};
            const double actual_hz = static_cast<double>(g_script_bridge.window_ticks) / 10.0;
            std::snprintf(rate_buf, sizeof(rate_buf), "%.1f Hz / target %u Hz", actual_hz,
                          target_hz);
            log_runtime_message(
                low_rate ? VISE_LOG_WARN : VISE_LOG_INFO,
                std::string(low_rate ? "script ticks below configured tick_hz: "
                                     : "script ticks: ") +
                    std::to_string(g_script_bridge.window_ticks) + " in the last 10 s (" +
                    rate_buf + "); " + std::to_string(g_script_bridge.window_passed) +
                    " game script contexts passed over (no resource container)");
        } catch (...) {
        }
    }
    g_script_bridge.window_start = now;
    g_script_bridge.window_ticks = 0u;
    g_script_bridge.window_passed = 0u;
}

void script_tick_detour(void* script_thread)
{
    auto* orig = reinterpret_cast<Gta6ScriptInterpFn>(g_script_bridge.original_interp.load(std::memory_order_acquire));

    // Dispatch VISE plugins BEFORE orig(script_thread) executes.
    // At entry to scrThread_interp (0x03DE2550), tls[0]+0x1478 == script_thread, m_vmState == 1,
    // and m_pCurrentFrame (+0x48) holds the live scrCodeFrame with a valid scrProgram*.
    // After orig(script_thread) returns, a finished frame has already popped +0x48 below
    // m_pFrameStackBase (+0x40), causing vtable[4]() (GetProgram) to walk off the frame stack.
    if (g_script_bridge.active.load(std::memory_order_acquire)) {
        thread_local bool in_vise_tick = false;
        if (!in_vise_tick && !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            g_script_bridge.in_dispatch.fetch_add(1u, std::memory_order_acq_rel);
            struct DispatchScopeGuard {
                bool& reentrancy_flag;
                ~DispatchScopeGuard() noexcept
                {
                    reentrancy_flag = false;
                    g_script_bridge.in_dispatch.fetch_sub(1u, std::memory_order_acq_rel);
                    g_script_bridge.dispatch_lock.clear(std::memory_order_release);
                }
            } guard{in_vise_tick};

            if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                const auto now = std::chrono::steady_clock::now();
                const bool due =
                    !g_script_bridge.scheduler.initialized_clock ||
                    now >= g_script_bridge.scheduler.next_tick;
                // While a full rich thread is pinned and still inside the fallback
                // window, every other thread is one pointer compare and nothing else.
                const auto thread_key = reinterpret_cast<uintptr_t>(script_thread);
                const auto pin_gate = g_script_bridge.scheduler.rich_pin.observe(
                    now, g_script_bridge.scheduler.tick_interval, thread_key, due);
                // A due tick also waits for a game script that has a resource container
                // (see script_context_ready). The interpreter's caller (0x03DE1F10) has
                // already made this script the current one, so the check holds before
                // orig() runs. Only such scripts reach the scheduler, which still prefers
                // the rich gameplay script among them. The pinned thread is always
                // among those that get checked, so a reused scrThread* cannot stay pinned.
                if (pin_gate == vise::core::RichThreadPin::Gate::proceed && due) {
                    if (!has_valid_title_thread_tls() || !script_context_ready(now)) {
                        g_script_bridge.scheduler.rich_pin.note_context_blocked(
                            now, g_script_bridge.scheduler.tick_interval, thread_key);
                    } else {
                        ScriptThreadProbeContext probe{};
                        probe.script_thread = script_thread;
                        probe.img_base = g_script_bridge.image_base;
                        probe.img_size = g_script_bridge.image_size;
                        probe.want_script_hash = !g_script_bridge.logged_rich_program.load(std::memory_order_relaxed);
                        const auto probe_report = vise::core::invoke_guarded(probe_script_thread_thunk, &probe);
                        if (probe_report.faulted) {
                            g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                            g_script_bridge.region_cache_cursor = 0u;
                            g_script_bridge.cached_vtbl = 0u;
                            g_script_bridge.cached_get_program_fn = 0u;
                        }
                        const uint8_t task_flags =
                            (!probe_report.faulted && probe.vm_state == 1u && probe.program != 0u)
                                ? lookup_program_task_flags_locked(probe.program, probe.range_count)
                                : 0u;

                        const bool vm_running = (!probe_report.faulted && probe.vm_state == 1u);
                        const bool has_ped = (task_flags & kScriptTaskFlagPed) != 0u;
                        const bool has_obj = (task_flags & kScriptTaskFlagObject) != 0u;
                        const bool has_veh = (task_flags & kScriptTaskFlagVehicle) != 0u;

                        const auto decision = g_script_bridge.scheduler.evaluate(
                            now, vm_running, has_ped, has_obj, has_veh);
                        const bool full_rich =
                            (decision == vise::core::ScriptTickDecision::dispatch_rich) &&
                            vm_running && has_ped && has_obj && has_veh;
                        g_script_bridge.scheduler.rich_pin.note_probed(
                            now, thread_key, full_rich);

                        if (vise::core::is_dispatch_decision(decision)) {
                            if (vm_running && has_ped && has_veh &&
                                !g_script_bridge.logged_rich_program.exchange(true, std::memory_order_acq_rel)) {
                                try {
                                    log_runtime_info(
                                        "script-thread bridge locked onto rich scrProgram=" +
                                        format_hex_u64(static_cast<uint64_t>(probe.program)) +
                                        " (script_hash=" + format_hex_u32(probe.script_hash) +
                                        ", ped_task=" + std::string(has_ped ? "true" : "false") +
                                        ", obj_task=" + std::string(has_obj ? "true" : "false") +
                                        ", veh_task=" + std::string(has_veh ? "true" : "false") +
                                        ", ranges=" + std::to_string(probe.range_count) + ")");
                                } catch (...) {
                                }
                            }

                            const double dt_seconds = g_script_bridge.scheduler.commit_dispatch(now);

                            in_vise_tick = true;
                            try {
                                std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                                if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                                    (void)g_script_bridge.core->dispatch(dt_seconds);
                                    vise::core::game_ui_game_thread_tick(g_game_ui);
                                    // Game text labels a script gave words: point them
                                    // at those words again if the game reloaded its
                                    // tables (at most once a second).
                                    if (g_script_bridge.text_labels)
                                        vise::core::keep_text_labels(*g_script_bridge.text_labels, now);
                                }
                            } catch (...) {
                            }
                            in_vise_tick = false;

                            const uint64_t ticks =
                                g_script_bridge.total_ticks.fetch_add(1u, std::memory_order_relaxed) + 1u;
                            g_tick_count.store(ticks, std::memory_order_relaxed);
                            report_script_context_window(now);
                        }
                    }
                }
            }
        }
    }

    if (orig)
        orig(script_thread);
}

std::string path_to_utf8(const std::filesystem::path& path)
{
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    std::u8string u8;
    u8.reserve(utf8.size());
    for (char ch : utf8)
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    return std::filesystem::path(u8);
}

std::string format_hex_u32(uint32_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x00000000";
    for (std::size_t i = 0; i < 8u; ++i) {
        const unsigned shift = static_cast<unsigned>((7u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

std::string format_hex_u64(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x0000000000000000";
    for (std::size_t i = 0; i < 16u; ++i) {
        const unsigned shift = static_cast<unsigned>((15u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

struct CodeHeaderCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void copy_code_headers_thunk(void* user)
{
    auto& copy = *static_cast<CodeHeaderCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

// Appends the readable runs of [rva, rva + size): committed, readable, no
// guard page. Neighbouring readable regions are one run even when their
// protections differ (a hooked page), so a pattern isn't cut in two.
void append_readable_runs(uint64_t image_base, uint32_t rva, uint32_t size,
                          std::vector<vise::core::CodeRange>& out)
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = image_base + rva + size;
    uint64_t cursor = image_base + rva;
    uint64_t run_start = 0u;
    bool in_run = false;
    const auto close_run = [&](uint64_t run_end) {
        if (in_run && run_end > run_start) {
            out.push_back(vise::core::CodeRange{static_cast<uint32_t>(run_start - image_base),
                                                static_cast<uint32_t>(run_end - run_start)});
        }
        in_run = false;
    };
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            break;
        const uint64_t region_end = std::min<uint64_t>(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize,
            end);
        if (region_end <= cursor)
            break;
        const bool ok = mbi.State == MEM_COMMIT &&
                        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
                        (mbi.Protect & readable) != 0u;
        if (ok && !in_run) {
            run_start = cursor;
            in_run = true;
        } else if (!ok) {
            close_run(cursor);
        }
        cursor = region_end;
    }
    close_run(cursor);
}

// The game's executable code, for the profile's code patterns: the readable
// parts of the executable sections its headers list. Empty, with `problem`
// set, when the headers can't be read or no code can.
std::vector<vise::core::CodeRange> game_code_ranges(uint64_t image_base, uint32_t image_size,
                                                    std::string& problem)
{
    constexpr std::size_t header_bytes = 0x1000u;
    std::array<std::byte, header_bytes> headers{};
    CodeHeaderCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(image_base)),
                        headers.data(), header_bytes};
    if (image_size < header_bytes ||
        !is_readable_addr(static_cast<uintptr_t>(image_base), header_bytes) ||
        vise::core::invoke_guarded(copy_code_headers_thunk, &copy).faulted) {
        problem = "the game's headers can't be read";
        return {};
    }
    const auto sections = vise::core::executable_code_ranges(headers, image_size);
    std::vector<vise::core::CodeRange> runs;
    for (const auto& section : sections)
        append_readable_runs(image_base, section.rva, section.size, runs);
    if (runs.empty())
        problem = sections.empty() ? "the game's headers list no executable code"
                                   : "none of the game's code can be read";
    return runs;
}

struct LocateCall {
    std::span<const vise::core::LocatorStep> steps;
    const vise::core::LocatorImage* image = nullptr;
    vise::core::LocatorResult result{};
};

void locate_thunk(void* user)
{
    auto& call = *static_cast<LocateCall*>(user);
    call.result = vise::core::locate_code(call.steps, *call.image);
}

// Runs a locator on the game's code, under the fault guard.
vise::core::LocatorResult locate_in_game(std::span<const vise::core::LocatorStep> steps,
                                         uint64_t image_base, uint32_t image_size,
                                         std::span<const vise::core::CodeRange> code)
{
    const vise::core::LocatorImage image{
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(image_base)), image_size),
        code};
    LocateCall call{steps, &image, {}};
    const auto report = vise::core::invoke_guarded(locate_thunk, &call);
    if (report.faulted) {
        vise::core::LocatorResult failed{};
        failed.error = "reading the game's code faulted (" +
                       vise::core::format_fault_report(report) + ")";
        return failed;
    }
    return std::move(call.result);
}

// ---------------------------------------------------------------------------
// Native watch: read-only logging of selected game natives.
//
// Each profile "native_watch" entry hooks one native handler with a NearHook.
// When the game calls it, the detour logs the call's argument slots and a few
// levels of memory behind each pointer argument, then runs the original
// handler unchanged. It only reads, through guarded copies of committed,
// readable pages, and changes nothing the game sees.
// ---------------------------------------------------------------------------

struct NativeWatchState {
    std::string name;
    uint64_t image_base = 0u;
    uint64_t image_size = 0u;
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<uint32_t> calls{0u};
    std::atomic<uint32_t> dumps{0u};
    std::atomic<uint64_t> last_fingerprint{0u};
};

std::atomic<uint32_t> g_native_watch_in_flight{0u};

// Full dumps per native; later calls are only counted, as are repeats of the
// call dumped last.
constexpr uint32_t kNativeWatchMaxDumps = 24u;
constexpr std::size_t kNativeWatchMaxLines = 80u;
constexpr int kNativeWatchMaxDepth = 3;

struct GuardedCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void guarded_copy_thunk(void* user)
{
    auto& copy = *static_cast<GuardedCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

bool watch_address_plausible(uint64_t address) noexcept
{
    return address >= 0x10000u && address <= 0x00007FFFFFFEFFFFull;
}

// Committed and readable, with no guard page (touching one would take the
// guard away from the thread that owns it).
bool watch_range_readable(uint64_t address, std::size_t length) noexcept
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = address + length;
    if (end < address)
        return false;
    uint64_t cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u || (mbi.Protect & readable) == 0u)
            return false;
        const uint64_t region_end =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (region_end <= cursor)
            return false;
        cursor = region_end;
    }
    return true;
}

// Copies up to `length` bytes from `address`; when the whole range isn't
// readable, falls back to the bytes before the next page boundary. Returns the
// number of bytes copied (0 when nothing could be read).
std::size_t watch_read(uint64_t address, void* out, std::size_t length) noexcept
{
    if (length == 0u || !watch_address_plausible(address))
        return 0u;
    std::size_t want = length;
    if (!watch_range_readable(address, want)) {
        const uint64_t to_page_end = 0x1000u - (address & 0xFFFu);
        if (to_page_end >= want || !watch_range_readable(address, to_page_end))
            return 0u;
        want = static_cast<std::size_t>(to_page_end);
    }
    GuardedCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), out, want};
    return vise::core::invoke_guarded(guarded_copy_thunk, &copy).faulted ? 0u : want;
}

std::string format_hex_compact(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    if (value == 0u)
        return "0";
    char buf[16];
    std::size_t n = 0u;
    while (value != 0u) {
        buf[n++] = digits[value & 0x0Fu];
        value >>= 4u;
    }
    std::string out = "0x";
    while (n > 0u)
        out.push_back(buf[--n]);
    return out;
}

bool watch_in_image(const NativeWatchState& w, uint64_t value) noexcept
{
    return w.image_size != 0u && value >= w.image_base && value < w.image_base + w.image_size;
}

std::string format_watch_qword(const NativeWatchState& w, uint64_t value)
{
    if (watch_in_image(w, value))
        return "M+" + format_hex_compact(value - w.image_base);
    return format_hex_compact(value);
}

bool watch_text_byte(unsigned char c) noexcept
{
    return c >= 0x20u && c < 0x7Fu;
}

// A run of printable ASCII (one byte or one UTF-16 unit per char) that ends in
// a terminator or the buffer, at least 4 chars, at least 3 of them letters.
std::string watch_text_run(const unsigned char* bytes, std::size_t size, std::size_t stride)
{
    std::string text;
    std::size_t letters = 0u;
    std::size_t i = 0u;
    for (; i + stride <= size; i += stride) {
        const unsigned char c = bytes[i];
        if (!watch_text_byte(c) || (stride == 2u && bytes[i + 1u] != 0u))
            break;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            ++letters;
        text.push_back(static_cast<char>(c));
    }
    const bool terminated =
        i + stride > size || (bytes[i] == 0u && (stride == 1u || bytes[i + 1u] == 0u));
    if (text.size() < 4u || letters < 3u || !terminated)
        return {};
    if (text.size() > 96u) {
        text.resize(96u);
        text += "...";
    }
    return text;
}

// Text found at `address`: a C string, a UTF-16 string, or a script string
// with its chars after a 0x28-byte header (count at +8, stride at +0x10).
std::string describe_watch_text(uint64_t address)
{
    unsigned char bytes[0x28u + 0xC0u]{};
    const std::size_t got = watch_read(address, bytes, sizeof(bytes));
    if (got == 0u)
        return {};
    std::string text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 1u);
    if (!text.empty())
        return "\"" + text + "\"";
    text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 2u);
    if (!text.empty())
        return "u\"" + text + "\"";
    if (got > 0x28u) {
        uint32_t count = 0u;
        uint32_t stride = 0u;
        std::memcpy(&count, bytes + 8u, sizeof(count));
        std::memcpy(&stride, bytes + 0x10u, sizeof(stride));
        const std::size_t body = got - 0x28u;
        if (stride == 1u || stride == 2u) {
            text = watch_text_run(bytes + 0x28u, body, stride);
            if (!text.empty())
                return "str(count=" + std::to_string(count) + ",stride=" +
                       std::to_string(stride) + ")\"" + text + "\"";
        }
        text = watch_text_run(bytes + 0x28u, body, 1u);
        if (!text.empty())
            return "+0x28\"" + text + "\"";
    }
    return {};
}

struct WatchDump {
    const NativeWatchState* w = nullptr;
    std::string out;
    std::size_t lines = 0u;
    bool truncated = false;
};

void watch_emit(WatchDump& d, int depth, const std::string& line)
{
    if (d.lines >= kNativeWatchMaxLines) {
        d.truncated = true;
        return;
    }
    d.out += "\n  ";
    d.out.append(static_cast<std::size_t>(depth) * 2u, ' ');
    d.out += line;
    ++d.lines;
}

struct WatchNode {
    uint64_t address = 0u;
    int depth = 0;
    std::string path;
};

// Level by level from `root`, so every field of the object shows before the
// line budget runs out: one line of qwords per object (16, 8, then 6), with
// any text found there. Heap pointers are followed down to
// kNativeWatchMaxDepth; pointers into the game image (type descriptors,
// vtables) only from the root, and nothing behind them. The deepest level is
// printed only when it holds text. Paths read as arg0+0x18+0x10: the qword at
// offset 0x18 of arg0, then offset 0x10 of what it points to.
void watch_dump_tree(WatchDump& d, uint64_t root, const std::string& root_path)
{
    static constexpr std::size_t qwords_at_depth[] = {16u, 8u, 6u};
    static_assert(sizeof(qwords_at_depth) / sizeof(qwords_at_depth[0]) ==
                  static_cast<std::size_t>(kNativeWatchMaxDepth));

    std::vector<WatchNode> queue;
    std::vector<uint64_t> seen;
    queue.push_back(WatchNode{root, 0, root_path});
    for (std::size_t head = 0u; head < queue.size(); ++head) {
        if (d.lines >= kNativeWatchMaxLines) {
            d.truncated = true;
            return;
        }
        const WatchNode node = queue[head];
        if (std::find(seen.begin(), seen.end(), node.address) != seen.end())
            continue;
        seen.push_back(node.address);

        const std::string text = describe_watch_text(node.address);
        if (node.depth >= kNativeWatchMaxDepth) {
            if (!text.empty())
                watch_emit(d, node.depth,
                           node.path + " -> " + format_hex_compact(node.address) + " text " + text);
            continue;
        }

        const std::size_t want = qwords_at_depth[node.depth];
        uint64_t q[16]{};
        const std::size_t got =
            watch_read(node.address, q, want * sizeof(uint64_t)) / sizeof(uint64_t);
        std::string line = node.path + " -> " + format_watch_qword(*d.w, node.address) + ":";
        if (got == 0u) {
            watch_emit(d, node.depth, line + " unreadable");
            continue;
        }
        for (std::size_t i = 0u; i < got; ++i)
            line += " " + format_watch_qword(*d.w, q[i]);
        if (!text.empty())
            line += "  text " + text;
        watch_emit(d, node.depth, line);

        if (watch_in_image(*d.w, node.address))
            continue; // what an image pointer leads to is the game's own data
        for (std::size_t i = 0u; i < got; ++i) {
            const uint64_t v = q[i];
            if (!watch_address_plausible(v) || (v & 7u) != 0u)
                continue;
            if (watch_in_image(*d.w, v) && node.depth != 0)
                continue;
            if (queue.size() >= 512u)
                break;
            queue.push_back(
                WatchNode{v, node.depth + 1, node.path + "+" + format_hex_compact(i * 8u)});
        }
    }
}

uint64_t watch_fingerprint(const uint64_t* words, std::size_t count) noexcept
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0u; i < count; ++i) {
        h ^= words[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

// Logs one call before the original runs. Returns true when it was dumped (so
// the result is logged too).
bool native_watch_log_call(NativeWatchState& w, Gta6NativeCallCtx* ctx, uint32_t call_no)
{
    if (w.dumps.load(std::memory_order_relaxed) >= kNativeWatchMaxDumps)
        return false;

    Gta6NativeCallCtx frame{};
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) != sizeof(frame))
        return false;
    const auto argc = static_cast<std::size_t>(
        std::clamp<int32_t>(frame.arg_count, 0, static_cast<int32_t>(VISE_NATIVE_MAX_ARGS)));
    uint64_t args[VISE_NATIVE_MAX_ARGS]{};
    const std::size_t args_read =
        argc == 0u ? 0u
                   : watch_read(reinterpret_cast<uintptr_t>(frame.args), args,
                                argc * sizeof(uint64_t)) / sizeof(uint64_t);

    // Fingerprint: the argument slots plus the first 0x60 bytes behind the first one.
    uint64_t print_words[VISE_NATIVE_MAX_ARGS + 12u]{};
    std::memcpy(print_words, args, args_read * sizeof(uint64_t));
    if (args_read > 0u)
        (void)watch_read(args[0], print_words + args_read, 12u * sizeof(uint64_t));
    const uint64_t print = watch_fingerprint(print_words, args_read + 12u);
    if (w.last_fingerprint.exchange(print, std::memory_order_relaxed) == print &&
        w.dumps.load(std::memory_order_relaxed) > 0u)
        return false;
    // Take a dump slot only while one is left, so calls on several threads at
    // once can't go past the limit.
    uint32_t taken = w.dumps.load(std::memory_order_relaxed);
    do {
        if (taken >= kNativeWatchMaxDumps)
            return false;
    } while (!w.dumps.compare_exchange_weak(taken, taken + 1u, std::memory_order_relaxed));
    const uint32_t dump_no = taken + 1u;

    WatchDump d{};
    d.w = &w;
    d.out = "native watch: " + w.name + " call #" + std::to_string(call_no) + " (dump " +
            std::to_string(dump_no) + "/" + std::to_string(kNativeWatchMaxDumps) + ") thread=" +
            std::to_string(GetCurrentThreadId()) + " argc=" + std::to_string(frame.arg_count) +
            " args=[";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (i != 0u)
            d.out += " ";
        d.out += format_watch_qword(w, args[i]);
    }
    d.out += "]";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (!watch_address_plausible(args[i]))
            continue;
        watch_dump_tree(d, args[i], "arg" + std::to_string(i));
    }
    if (d.truncated)
        d.out += "\n  (more lines left out)";
    log_runtime_message(VISE_LOG_INFO, d.out);
    return true;
}

void native_watch_log_result(NativeWatchState& w,
                             Gta6NativeCallCtx* ctx,
                             uint32_t call_no,
                             uint64_t rax)
{
    Gta6NativeCallCtx frame{};
    std::string line = "native watch: " + w.name + " call #" + std::to_string(call_no) +
                       " returned rax=" + format_watch_qword(w, rax);
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) == sizeof(frame)) {
        uint64_t result[2]{};
        const std::size_t got =
            watch_read(reinterpret_cast<uintptr_t>(frame.result), result, sizeof(result)) /
            sizeof(uint64_t);
        line += " result=[";
        for (std::size_t i = 0u; i < got; ++i) {
            if (i != 0u)
                line += " ";
            line += format_watch_qword(w, result[i]);
        }
        line += "]";
    }
    log_runtime_message(VISE_LOG_INFO, line);
}

// Entered from the NearHook stub as detour(ctx, state). Runs the original
// handler exactly once whatever the logging does.
uint64_t native_watch_detour(Gta6NativeCallCtx* ctx, NativeWatchState* w)
{
    using HandlerWithRax = uint64_t (*)(Gta6NativeCallCtx*);
    g_native_watch_in_flight.fetch_add(1u, std::memory_order_acq_rel);
    const auto original =
        reinterpret_cast<HandlerWithRax>(w->original.load(std::memory_order_acquire));
    const uint32_t call_no = w->calls.fetch_add(1u, std::memory_order_relaxed) + 1u;

    bool dumped = false;
    try {
        dumped = native_watch_log_call(*w, ctx, call_no);
    } catch (...) {
        dumped = false;
    }

    const uint64_t rax = original != nullptr ? original(ctx) : 0u;

    if (dumped) {
        try {
            native_watch_log_result(*w, ctx, call_no, rax);
        } catch (...) {
        }
    }
    g_native_watch_in_flight.fetch_sub(1u, std::memory_order_acq_rel);
    return rax;
}

// Keeps vise_core loaded until the game exits. Taken before the worker installs
// any hook: a game thread can be inside a hook's stub or detour at any time,
// shutdown included, so the module must never unload after.
bool pin_vise_core() noexcept
{
    HMODULE self = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(&native_watch_detour), &self) != 0;
}

// Removes the watches and waits briefly for calls still inside a detour, so
// their logging is done before shutdown goes on. vise_core is already pinned
// (see pin_vise_core), so a thread still on its way through never runs
// unloaded code.
void remove_native_watches(std::vector<NativeWatchState*>& watches) noexcept
{
    if (watches.empty())
        return;
    bool all_removed = true;
    for (auto* state : watches) {
        const bool removed = state->hook.uninstall();
        all_removed = all_removed && removed;
        try {
            log_runtime_message(VISE_LOG_INFO,
                                "native watch: " + state->name + " called " +
                                    std::to_string(state->calls.load(std::memory_order_relaxed)) +
                                    " times, " +
                                    std::to_string(state->dumps.load(std::memory_order_relaxed)) +
                                    " logged" + (removed ? "" : " (hook could not be removed)"));
        } catch (...) {
        }
    }
    watches.clear();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (g_native_watch_in_flight.load(std::memory_order_acquire) != 0u &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    const bool drained = g_native_watch_in_flight.load(std::memory_order_acquire) == 0u;
    if (all_removed && drained)
        return;
    log_runtime_message(VISE_LOG_WARN,
                        std::string_view("native watch: a hook or a call is still in place; "
                                         "vise_core stays loaded until the game exits"));
}

// Removes the watches when the worker leaves their scope by any path.
struct NativeWatchRemoval {
    std::vector<NativeWatchState*>& watches;
    ~NativeWatchRemoval() noexcept { remove_native_watches(watches); }
};

// ---------------------------------------------------------------------------
// Timecycle variable overrides: a NearHook on the game's timecycle update
// writes the overrides VISE::_SET_TIMECYCLE_VAR_OVERRIDE holds into the frame's
// array once the game has applied its modifiers.
// ---------------------------------------------------------------------------

// Never freed: a game thread can be inside the detour at any time, even after
// the hook is removed.
struct TimecycleUpdateHook {
    vise::core::TimecycleVarsNative native;
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
};

// The timecycle natives' fault latch: one for the whole process, so a core
// restart inside the same game keeps them off after a fault.
std::atomic<bool> g_timecycle_vars_faulted{false};

// Takes the timecycle update hook out when the worker leaves by any path, an
// exception included. The state stays allocated (see TimecycleUpdateHook).
struct TimecycleHookRemoval {
    TimecycleUpdateHook*& state;
    ~TimecycleHookRemoval() noexcept
    {
        if (state != nullptr && state->hook.installed())
            (void)state->hook.uninstall();
    }
};

// Entered from the NearHook stub as detour(rcx, state). Runs the game's update
// exactly once, then writes the overrides.
uint64_t timecycle_update_detour(void* rcx, TimecycleUpdateHook* state)
{
    using Update = uint64_t (*)(void*);
    const auto original = reinterpret_cast<Update>(state->original.load(std::memory_order_acquire));
    const uint64_t rax = original != nullptr ? original(rcx) : 0u;
    vise::core::apply_timecycle_overrides(state->native);
    return rax;
}

// The timecycle natives turn themselves off after a fault; this says so.
void log_timecycle_vars_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::timecycle_var_set_native_name) +
                              ": reading the game's timecycle name table faulted; the timecycle "
                              "natives are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state`, hooks the game's timecycle update and registers the three timecycle
// natives. Returns why they are not offered, or "" when they are.
std::string offer_timecycle_vars(const vise::core::TimecycleVarsHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 TimecycleUpdateHook& state,
                                 vise::core::NativeRegistry& registry)
{
    if (g_timecycle_vars_faulted.load(std::memory_order_acquire))
        return "they faulted earlier in this game and stay off until it restarts";
    if (!vise::core::resolve_timecycle_vars(hook, image_base, image_size, state.native.game))
        return "an address lies outside the game";
    if (hook.update == 0u || hook.update_move_len == 0u || hook.update_move_len > image_size ||
        hook.update > image_size - hook.update_move_len) {
        state.native.game = {};
        return "its update address is not executable game code";
    }
    void* const update = reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + hook.update));
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(update), image_base, image_size)) {
        state.native.game = {};
        return "its update address is not executable game code";
    }
    if (registry.contains(vise::core::timecycle_var_set_native_hash) ||
        registry.contains(vise::core::timecycle_var_clear_native_hash) ||
        registry.contains(vise::core::timecycle_var_get_native_hash)) {
        state.native.game = {};
        return "they are already registered";
    }
    state.native.thread_ready = &has_valid_title_thread_tls;
    state.native.on_fault = &log_timecycle_vars_fault;
    state.native.fault_latch = &g_timecycle_vars_faulted;
    std::string hook_error;
    if (!state.hook.install(update, reinterpret_cast<void*>(&timecycle_update_detour), &state,
                            hook.update_prologue, hook.update_move_len, &hook_error,
                            &state.original)) {
        state.native.game = {};
        return "the timecycle update hook could not be installed: " + hook_error;
    }
    const struct {
        uint64_t hash;
        vise::core::NativeHandler fn;
        const char* name;
    } natives[] = {
        {vise::core::timecycle_var_set_native_hash, &vise::core::timecycle_var_set_native,
         vise::core::timecycle_var_set_native_name},
        {vise::core::timecycle_var_clear_native_hash, &vise::core::timecycle_var_clear_native,
         vise::core::timecycle_var_clear_native_name},
        {vise::core::timecycle_var_get_native_hash, &vise::core::timecycle_var_get_native,
         vise::core::timecycle_var_get_native_name},
    };
    for (std::size_t i = 0u; i < std::size(natives); ++i) {
        if (registry.register_native(natives[i].hash, natives[i].fn, &state.native,
                                     natives[i].name) != VISE_OK) {
            // All three or none: an override no script can clear must not be
            // possible. The hook stays; with no override it writes nothing.
            for (std::size_t j = 0u; j < i; ++j)
                (void)registry.unregister_native(natives[j].hash);
            return "they could not be registered";
        }
    }
    return {};
}

std::string_view log_level_label(vise_log_level_t level) noexcept
{
    switch (level) {
    case VISE_LOG_TRACE: return "TRACE";
    case VISE_LOG_DEBUG: return "DEBUG";
    case VISE_LOG_INFO:  return "INFO";
    case VISE_LOG_WARN:  return "WARN";
    case VISE_LOG_ERROR: return "ERROR";
    default:             return "INFO";
    }
}

std::string format_config_summary(const vise::core::CoreConfig& config)
{
    return "tick_hz=" + std::to_string(config.tick_hz) +
           " enable_plugin_watch=" + (config.enable_plugin_watch ? "true" : "false") +
           " poll_interval_ms=" + std::to_string(config.poll_interval_ms) +
           " log_level=" + std::string(log_level_label(config.min_log_level)) +
           " enable_luau_watch=" + std::string(config.enable_luau_watch ? "true" : "false") +
           " enable_overlay=" + std::string(config.enable_overlay ? "true" : "false") +
           (config.stop_game_watchdog ? " stop_game_watchdog=true" : "") +
           " profiles_dir='" + config.profiles_dir +
           "' plugins_dir='" + config.plugins_dir +
           "' scripts_dir='" + config.scripts_dir + "'";
}

bool read_native_map_file(const std::filesystem::path& path,
                          std::string& out_contents,
                          std::string& out_error)
{
    constexpr std::size_t max_native_map_bytes = 16u * 1024u * 1024u;

    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        out_error = "native map path is a directory";
        return false;
    }

    std::ifstream stream(path, std::ios::in | std::ios::binary);
    if (!stream.is_open()) {
        out_error = "failed to open native map file";
        return false;
    }

    out_contents.clear();
    std::array<char, 4096> buffer{};
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count > 0) {
            const auto chunk_size = static_cast<std::size_t>(count);
            if (out_contents.size() > max_native_map_bytes - chunk_size) {
                out_error = "native map file exceeds maximum supported size";
                return false;
            }
            out_contents.append(buffer.data(), chunk_size);
        }
    }

    if (stream.bad()) {
        out_error = "failed to read native map file";
        return false;
    }

    return true;
}

std::optional<std::filesystem::path> module_directory(HMODULE module)
{
    if (!module)
        return std::nullopt;

    std::size_t capacity = 512u;
    while (capacity <= 32768u) {
        std::wstring buffer(capacity, L'\0');
        const DWORD written = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (written == 0u)
            return std::nullopt;
        if (static_cast<std::size_t>(written) < buffer.size()) {
            buffer.resize(static_cast<std::size_t>(written));
            return std::filesystem::path(buffer).parent_path();
        }
        capacity *= 2u;
    }

    return std::nullopt;
}

class CoreRuntime {
public:
    CoreRuntime() = default;

    ~CoreRuntime()
    {
        // During abnormal process termination without an explicit shutdown,
        // avoid std::terminate from a joinable thread handle.
        if (worker_.joinable())
            worker_.detach();
    }

    CoreRuntime(const CoreRuntime&) = delete;
    CoreRuntime& operator=(const CoreRuntime&) = delete;

    int bootstrap(const wchar_t* root_dir)
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (active_)
            return 1;

        std::filesystem::path root_path;
        if (root_dir != nullptr && root_dir[0] != L'\0') {
            root_path = std::filesystem::path(root_dir);
        } else {
            const auto dir = module_directory(g_core_module);
            if (!dir.has_value() || dir->empty()) {
                g_state.store(VISE_CORE_FAILED, std::memory_order_release);
                return 0;
            }
            root_path = *dir;
        }

        if (!root_path.is_absolute()) {
            std::error_code abs_ec;
            const auto abs_root = std::filesystem::absolute(root_path, abs_ec);
            if (!abs_ec && !abs_root.empty())
                root_path = abs_root;
        }

        std::error_code dir_ec;
        if (!std::filesystem::is_directory(root_path, dir_ec) || dir_ec) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        if (!open_log(root_path / L"vise.log")) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        log(VISE_LOG_INFO, "vise_core bootstrap started; root=" + path_to_utf8(root_path));

        const auto config_result = vise::core::load_core_config_file(root_path / L"vise.ini");
        vise::core::CoreConfig config{};
        if (config_result.ok) {
            config = config_result.config;
            if (config_result.file_found) {
                log(VISE_LOG_INFO,
                    "loaded config from 'vise.ini': " + format_config_summary(config));
            } else {
                log(VISE_LOG_INFO,
                    "vise.ini not found; using defaults: " + format_config_summary(config));
            }
        } else {
            log(VISE_LOG_WARN,
                "failed to parse 'vise.ini' (" + config_result.error +
                    "); falling back to defaults: " + format_config_summary(config));
        }
        min_log_level_.store(static_cast<int32_t>(config.min_log_level),
                             std::memory_order_relaxed);

        auto loaded = load_profiles_and_maps(root_path / utf8_to_path(config.profiles_dir));

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_reloadable_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        g_tick_count.store(0u, std::memory_order_relaxed);
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
        g_state.store(VISE_CORE_WAITING_FOR_IMAGE, std::memory_order_release);

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = false;
            plugin_reload_requests_.clear();
        }

        try {
            worker_ = std::thread(&CoreRuntime::worker_main,
                                  this,
                                  root_path,
                                  config,
                                  std::move(loaded.profiles),
                                  std::move(loaded.native_maps));
        } catch (...) {
            log(VISE_LOG_ERROR, "failed to spawn vise_core worker thread");
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            close_log();
            return 0;
        }

        active_ = true;
        return 1;
    }

    int request_plugin_reload(const char* name_or_path)
    {
        auto path = name_or_path ? utf8_to_path(name_or_path) : std::filesystem::path{};
        {
            std::lock_guard lock(wait_mutex_);
            if (stop_requested_ || g_state.load(std::memory_order_acquire) != VISE_CORE_ACTIVE)
                return 0;
            if (std::find(plugin_reload_requests_.begin(), plugin_reload_requests_.end(), path) !=
                plugin_reload_requests_.end()) {
                return 1;
            }
            if (plugin_reload_requests_.size() >= 32u)
                return 0;
            plugin_reload_requests_.push_back(std::move(path));
        }
        wait_cv_.notify_all();
        return 1;
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!active_) {
            g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
            return;
        }

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = true;
        }
        wait_cv_.notify_all();

        if (worker_.joinable()) {
            if (worker_.get_id() == std::this_thread::get_id()) {
                worker_.detach();
            } else {
                worker_.join();
            }
        }

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_reloadable_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        g_tick_count.store(0u, std::memory_order_relaxed);
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
        g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
        active_ = false;

        log(VISE_LOG_INFO, "vise_core shutdown complete");
        close_log();
    }

    void log_error(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_ERROR, message);
        } catch (...) {
        }
    }

    void log_info(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_INFO, message);
        } catch (...) {
        }
    }

    void log_message(vise_log_level_t level, std::string_view message) noexcept
    {
        try {
            log(level, message);
        } catch (...) {
        }
    }

private:
    bool open_log(const std::filesystem::path& path)
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_stream_.is_open())
            log_stream_.close();
        log_stream_.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
        return log_stream_.is_open();
    }

    void close_log()
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_stream_.is_open()) {
            log_stream_.flush();
            log_stream_.close();
        }
    }

    void log(vise_log_level_t level, std::string_view message)
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (!log_stream_.is_open())
            return;

        const std::string_view label = log_level_label(level);
        log_stream_.write("[", 1);
        log_stream_.write(label.data(), static_cast<std::streamsize>(label.size()));
        log_stream_.write("] ", 2);
        if (!message.empty())
            log_stream_.write(message.data(), static_cast<std::streamsize>(message.size()));
        log_stream_.write("\n", 1);
        log_stream_.flush();
    }

    static void plugin_log_sink(void* context,
                                vise_log_level_t level,
                                vise_str_view_t message) noexcept
    {
        if (!context)
            return;
        try {
            auto* self = static_cast<CoreRuntime*>(context);
            const int32_t threshold = self->min_log_level_.load(std::memory_order_relaxed);
            if (static_cast<int32_t>(level) < threshold)
                return;
            std::string_view view;
            if (message.data != nullptr && message.len > 0u)
                view = std::string_view(message.data, message.len);
            self->log(level, view);
        } catch (...) {
        }
    }

    struct ProfileCatalog {
        std::vector<vise::core::Profile> profiles;
        std::vector<vise::core::NativeMapParseResult> native_maps;
    };

    ProfileCatalog load_profiles_and_maps(const std::filesystem::path& profiles_dir)
    {
        ProfileCatalog catalog{};

        auto dir_result = vise::core::load_profiles_from_directory(profiles_dir);
        if (!dir_result.directory_available) {
            log(VISE_LOG_WARN,
                "profiles directory unavailable: '" + path_to_utf8(profiles_dir) + "'");
            return catalog;
        }

        if (min_log_level_.load(std::memory_order_relaxed) <= static_cast<int32_t>(VISE_LOG_DEBUG)) {
            for (const auto& schema_path : dir_result.skipped_schema_paths) {
                log(VISE_LOG_DEBUG,
                    "skipped JSON schema file '" + path_to_utf8(schema_path.filename()) + "'");
            }
        }

        std::size_t native_map_files_loaded = 0u;
        std::size_t native_map_entries_loaded = 0u;

        for (const auto& map_path : dir_result.native_map_paths) {
            const std::string filename = path_to_utf8(map_path.filename());
            std::string raw_json;
            std::string io_error;
            if (!read_native_map_file(map_path, raw_json, io_error)) {
                log(VISE_LOG_WARN,
                    "failed to load native map '" + filename + "': " + io_error);
                continue;
            }

            auto map_result = vise::core::parse_native_map_json(raw_json);
            if (map_result.error == vise::core::NativeMapError::none) {
                ++native_map_files_loaded;
                native_map_entries_loaded += map_result.entries.size();
                std::string details = "loaded native map";
                if (!map_result.build.empty())
                    details += " build='" + map_result.build + "'";
                details += " entries=" + std::to_string(map_result.entries.size()) +
                           " from '" + filename + "'";
                log(VISE_LOG_INFO, details);
                catalog.native_maps.push_back(std::move(map_result));
            } else {
                log(VISE_LOG_WARN,
                    "failed to parse native map '" + filename + "': " + map_result.message);
            }
        }

        for (auto& entry : dir_result.profiles) {
            const std::string filename = path_to_utf8(entry.path.filename());
            log(VISE_LOG_INFO,
                "loaded profile build='" + entry.profile.build +
                    "' executable='" + entry.profile.executable +
                    "' image_size=" + std::to_string(entry.profile.pe_image_size) +
                    " coff_timestamp=" + format_hex_u32(entry.profile.coff_timestamp) +
                    " from '" + filename + "'");
            catalog.profiles.push_back(std::move(entry.profile));
        }

        for (const auto& failure : dir_result.failures) {
            const std::string filename = path_to_utf8(failure.path.filename());
            log(VISE_LOG_WARN,
                "failed to load profile '" + filename + "': " + failure.message);
        }

        if (native_map_files_loaded > 0u) {
            log(VISE_LOG_INFO,
                "native map catalog load complete: files=" +
                    std::to_string(native_map_files_loaded) +
                    ", entries=" + std::to_string(native_map_entries_loaded));
        }

        if (catalog.profiles.empty()) {
            log(VISE_LOG_WARN,
                "no valid profiles loaded from '" + path_to_utf8(profiles_dir) + "'");
        }

        return catalog;
    }

    void worker_main(std::filesystem::path root_path,
                     vise::core::CoreConfig config,
                     std::vector<vise::core::Profile> profiles,
                     std::vector<vise::core::NativeMapParseResult> native_maps)
    {
        try {
            std::optional<vise::core::MappedImageMatch> match;
            const vise::core::Profile* matched_profile = nullptr;
            const auto poll_interval = std::chrono::milliseconds(config.poll_interval_ms);

            while (true) {
                for (const auto& profile : profiles) {
                    auto candidate = vise::core::find_mapped_pe_for_profile(profile);
                    if (candidate.has_value()) {
                        match = std::move(candidate);
                        matched_profile = &profile;
                        break;
                    }
                }

                if (match.has_value())
                    break;

                std::unique_lock<std::mutex> lock(wait_mutex_);
                if (wait_cv_.wait_for(lock, poll_interval,
                                      [this]() { return stop_requested_; })) {
                    log(VISE_LOG_INFO, "shutdown requested before target image match");
                    return;
                }
            }

            const auto matched_base = static_cast<uint64_t>(match->base_address);
            log(VISE_LOG_INFO,
                "matched target image: build='" + matched_profile->build +
                    "' executable='" + matched_profile->executable +
                    "' base=" + format_hex_u64(matched_base) +
                    " image_size=" + std::to_string(match->identity.image_size) +
                    " coff_timestamp=" + format_hex_u32(match->identity.coff_timestamp));

            if (!pin_vise_core()) {
                log(VISE_LOG_ERROR,
                    "vise_core could not keep itself loaded until the game exits, which its game "
                    "hooks need; stopping");
                g_state.store(VISE_CORE_FAILED, std::memory_order_release);
                return;
            }

            // The game opens some archives (its font archive among them) only
            // while it starts, and closes them again: its two archive
            // factories are watched from now on, before anything else here.
            // A game thread may be inside a detour, about to call the original
            // through its trampoline, when they come off (the exception path
            // too): the trampolines stay for the rest of the process.
            struct KeptTrampolineHook : vise::core::InlineHook {
                ~KeptTrampolineHook() noexcept { (void)uninstall_keep_trampoline(); }
            };
            KeptTrampolineHook archive_create_hook{};
            KeptTrampolineHook archive_create_plain_hook{};
            if (vise::core::game_ui_archive_watch_start(g_game_ui, matched_base,
                                                        match->identity.image_size)) {
                constexpr std::array<uint8_t, 16> create_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83,
                    0xEC, 0x30, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCB,
                };
                constexpr std::array<uint8_t, 15> create_plain_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                    0x28, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF,
                };
                std::string create_error;
                std::string create_plain_error;
                // install() fills the original's slot before it patches, so a
                // game thread never enters a detour without the original
                const bool create_ok = archive_create_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x00FC2490u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_archive_create), create_prologue,
                    create_prologue.size(), &create_error,
                    vise::core::game_ui_archive_original(false));
                const bool create_plain_ok = archive_create_plain_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x011A8970u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_archive_create_plain),
                    create_plain_prologue, create_plain_prologue.size(), &create_plain_error,
                    vise::core::game_ui_archive_original(true));
                if (create_ok && create_plain_ok) {
                    log(VISE_LOG_INFO, "game ui: archive factory hooks installed");
                } else {
                    log(VISE_LOG_WARN, "game ui: archive factory hooks: " +
                                           (create_ok ? std::string("open ok") : create_error) +
                                           "; " +
                                           (create_plain_ok ? std::string("plain ok")
                                                            : create_plain_error));
                }
            }

            // Declared before the registry so they outlive it: VISE::_SHOW_HINT's,
            // VISE::_SET_INTERACTION_PROMPT_TEXT's, VISE::_SET_TEXT_LABEL's and
            // VISE::_ADD_TEXT_MESSAGE's, VISE::_LOAD_OUTFIT_COLLECTION's, and
            // VISE::_CREATE_VEHICLE's registrations point here.
            vise::core::HudHintNative hud_hint_state{};
            vise::core::InteractionTextNative interaction_text_state{};
            vise::core::TextLabelsNative text_labels_state{};
            vise::core::TextMessagesNative text_messages_state{};
            vise::core::OutfitCollectionsNative outfit_collections_state{};
            vise::core::VehicleCreateNative vehicle_create_state{};
            TimecycleUpdateHook* timecycle_hook_state = nullptr;
            TimecycleHookRemoval timecycle_hook_removal{timecycle_hook_state};
            vise::core::PedSpawnNative ped_spawn_state{};
            vise::core::ObjectiveTextNative objective_text_state{};
            bool text_labels_offered = false;
            vise::core::NativeRegistry native_registry{};
            std::unordered_map<uint64_t, std::string_view> known_native_names;
            std::size_t named_natives = 0u;
            std::size_t unverified_natives = 0u;
            std::vector<std::string> skipped_samples;
            constexpr std::size_t kMaxSkippedInfoSamples = 16u;
            auto note_skipped_native = [&](const vise::core::NativeMapEntry& entry,
                                           const char* reason) {
                ++unverified_natives;
                const std::string label =
                    (entry.name.empty() ? format_hex_u64(entry.hash)
                                        : (entry.name + " (" + format_hex_u64(entry.hash) + ")")) +
                    " [" + reason + "]";
                log(VISE_LOG_DEBUG, "native handler skipped: " + label);
                if (skipped_samples.size() < kMaxSkippedInfoSamples) {
                    skipped_samples.push_back(label);
                }
            };
            for (const auto& map : native_maps) {
                if (!map.build.empty() && map.build != matched_profile->build)
                    continue;
                for (const auto& entry : map.entries) {
                    if (entry.hash == 0u)
                        continue;
                    if (!entry.name.empty())
                        known_native_names.emplace(entry.hash, std::string_view(entry.name));
                    if (!entry.rva.has_value())
                        continue;
                    if (*entry.rva >= match->identity.image_size) {
                        note_skipped_native(entry, "rva out of image");
                        continue;
                    }
                    void* handler_addr =
                        reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + *entry.rva));
                    if (!verify_gta6_native_handler(handler_addr,
                                                    matched_base,
                                                    match->identity.image_size,
                                                    entry.hash)) {
                        note_skipped_native(entry, "stub hash mismatch");
                        continue;
                    }
                    if (native_registry.register_native(
                            entry.hash, &live_gta6_native_trampoline, handler_addr, entry.name) ==
                        VISE_OK) {
                        if (!entry.name.empty())
                            ++named_natives;
                    }
                }
            }
            if (named_natives > 0u || unverified_natives > 0u) {
                log(VISE_LOG_INFO,
                    "live native handler verification: verified=" +
                        std::to_string(named_natives) +
                        ", skipped=" + std::to_string(unverified_natives));
                if (!skipped_samples.empty()) {
                    std::string detail_line = "skipped native handlers (";
                    detail_line += std::to_string(skipped_samples.size());
                    if (unverified_natives > skipped_samples.size()) {
                        detail_line += " of " + std::to_string(unverified_natives);
                    }
                    detail_line += "): ";
                    for (std::size_t i = 0u; i < skipped_samples.size(); ++i) {
                        if (i > 0u)
                            detail_line += ", ";
                        detail_line += skipped_samples[i];
                    }
                    log(VISE_LOG_INFO, detail_line);
                }
            }

            const auto pdata_discovered =
                discover_pdata_native_handlers(matched_base, match->identity.image_size);
            for (const auto& item : pdata_discovered) {
                if (native_registry.contains(item.hash))
                    continue;
                std::string_view canonical_name{};
                if (const auto it = known_native_names.find(item.hash);
                    it != known_native_names.end()) {
                    canonical_name = it->second;
                }
                if (native_registry.register_native(
                        item.hash, &live_gta6_native_trampoline, item.handler_addr,
                        canonical_name) == VISE_OK) {
                    if (!canonical_name.empty())
                        ++named_natives;
                }
            }

            // Profile entries given as code patterns (`locate`, see
            // vise/code_locator.hpp) are found here, before any hook changes the
            // game's code, and become the same entries with fixed addresses.
            std::optional<vise::core::ScriptContextProbe> script_context_cfg =
                matched_profile->script_context;
            std::optional<vise::core::HudHintHook> hud_hint_cfg = matched_profile->hud_hint;
            std::optional<vise::core::InteractionTextHook> interaction_text_cfg =
                matched_profile->interaction_text;
            std::optional<vise::core::TextLabelsHook> text_labels_cfg = matched_profile->text_labels;
            std::optional<vise::core::TextMessagesHook> text_messages_cfg =
                matched_profile->text_messages;
            std::optional<vise::core::OutfitCollectionsHook> outfit_collections_cfg =
                matched_profile->outfit_collections;
            std::optional<vise::core::VehicleCreateHook> vehicle_create_cfg =
                matched_profile->vehicle_create;
            std::optional<vise::core::TimecycleVarsHook> timecycle_vars_cfg =
                matched_profile->timecycle_vars;
            std::optional<vise::core::ObjectiveTextHook> objective_text_cfg =
                matched_profile->objective_text;
            const bool locate_context = matched_profile->script_tick.has_value() &&
                                        script_context_cfg.has_value() &&
                                        !script_context_cfg->locate.empty();
            const bool locate_hint = hud_hint_cfg.has_value() && !hud_hint_cfg->locate.empty();
            const bool locate_text = interaction_text_cfg.has_value();
            const bool locate_labels = text_labels_cfg.has_value();
            const bool locate_messages = text_messages_cfg.has_value();
            const bool locate_outfits = outfit_collections_cfg.has_value();
            const bool locate_vehicles = vehicle_create_cfg.has_value();
            const bool locate_timecycle = timecycle_vars_cfg.has_value();
            const bool locate_objective = objective_text_cfg.has_value();
            // Looked for only when vise.ini asks for it.
            const bool locate_watchdog =
                config.stop_game_watchdog && matched_profile->game_watchdog.has_value();
            if (config.stop_game_watchdog && !locate_watchdog) {
                log(VISE_LOG_WARN, "stop_game_watchdog: the profile for build '" +
                                       matched_profile->build +
                                       "' has no hooks.game_watchdog; the game's watchdog keeps running");
            }
            if (locate_context || locate_hint || locate_text || locate_labels || locate_messages ||
                locate_outfits || locate_vehicles || locate_timecycle || locate_watchdog ||
                locate_objective) {
                const auto search_start = std::chrono::steady_clock::now();
                std::string code_problem;
                const auto code_ranges =
                    game_code_ranges(matched_base, match->identity.image_size, code_problem);
                vise::core::LocatorResult context_located{};
                vise::core::LocatorResult hint_located{};
                vise::core::LocatorResult text_located{};
                vise::core::LocatorResult labels_located{};
                vise::core::LocatorResult messages_located{};
                vise::core::LocatorResult outfits_located{};
                vise::core::LocatorResult vehicles_located{};
                vise::core::LocatorResult timecycle_located{};
                vise::core::LocatorResult watchdog_located{};
                vise::core::LocatorResult objective_located{};
                if (code_ranges.empty()) {
                    context_located.error = code_problem;
                    hint_located.error = code_problem;
                    text_located.error = code_problem;
                    labels_located.error = code_problem;
                    messages_located.error = code_problem;
                    outfits_located.error = code_problem;
                    vehicles_located.error = code_problem;
                    timecycle_located.error = code_problem;
                    watchdog_located.error = code_problem;
                    objective_located.error = code_problem;
                } else {
                    if (locate_context) {
                        context_located = locate_in_game(script_context_cfg->locate, matched_base,
                                                         match->identity.image_size, code_ranges);
                    }
                    if (locate_hint) {
                        hint_located = locate_in_game(hud_hint_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_text) {
                        text_located = locate_in_game(interaction_text_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_labels) {
                        labels_located = locate_in_game(text_labels_cfg->locate, matched_base,
                                                        match->identity.image_size, code_ranges);
                    }
                    if (locate_messages) {
                        messages_located = locate_in_game(text_messages_cfg->locate, matched_base,
                                                          match->identity.image_size, code_ranges);
                    }
                    if (locate_outfits) {
                        outfits_located = locate_in_game(outfit_collections_cfg->locate,
                                                         matched_base, match->identity.image_size,
                                                         code_ranges);
                    }
                    if (locate_vehicles) {
                        vehicles_located = locate_in_game(vehicle_create_cfg->locate, matched_base,
                                                          match->identity.image_size, code_ranges);
                    }
                    if (locate_timecycle) {
                        timecycle_located = locate_in_game(timecycle_vars_cfg->locate, matched_base,
                                                           match->identity.image_size, code_ranges);
                    }
                    if (locate_watchdog) {
                        watchdog_located =
                            locate_in_game(matched_profile->game_watchdog->locate, matched_base,
                                           match->identity.image_size, code_ranges);
                    }
                    if (locate_objective) {
                        objective_located = locate_in_game(objective_text_cfg->locate, matched_base,
                                                           match->identity.image_size, code_ranges);
                    }
                }
                const auto search_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - search_start)
                                           .count();
                uint64_t code_bytes = 0u;
                for (const auto& range : code_ranges)
                    code_bytes += range.size;
                log(VISE_LOG_INFO, "profile code patterns searched " +
                                       std::to_string(code_bytes / (1024u * 1024u)) +
                                       " MiB of code (" + std::to_string(code_ranges.size()) +
                                       " readable runs) in " + std::to_string(search_ms) + " ms");
                if (locate_context) {
                    const auto rva = context_located.rva(vise::core::script_context_locate_step);
                    if (!context_located.ok || !rva.has_value()) {
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern was not found (" +
                                context_located.error + "); ticks run in any script context");
                        script_context_cfg.reset();
                    } else if (!is_exec_in_image_bounds(
                                   static_cast<uintptr_t>(matched_base + *rva), matched_base,
                                   match->identity.image_size)) {
                        // A step reached through rel32 or offset, with no expect,
                        // can land anywhere in the image; the probe is called.
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern led to rva=" +
                                format_hex_u32(*rva) +
                                ", which is not executable game code; ticks run in any script context");
                        script_context_cfg.reset();
                    } else {
                        script_context_cfg->rva = *rva;
                    }
                }
                if (locate_hint) {
                    vise::core::HudHintHook located_hint{};
                    if (hint_located.ok &&
                        vise::core::hud_hint_from_located(hint_located, located_hint)) {
                        hud_hint_cfg = std::move(located_hint);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                               " not offered: its game code was not found (" +
                                               (hint_located.ok
                                                    ? std::string("an address has no step")
                                                    : hint_located.error) +
                                               ")");
                        hud_hint_cfg.reset();
                    }
                }
                if (locate_text) {
                    vise::core::InteractionTextHook located_text{};
                    if (text_located.ok &&
                        vise::core::interaction_text_from_located(text_located, located_text)) {
                        interaction_text_cfg = std::move(located_text);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                               " not offered: its game code was not found (" +
                                               (text_located.ok
                                                    ? std::string("an address has no step")
                                                    : text_located.error) +
                                               ")");
                        interaction_text_cfg.reset();
                    }
                }
                if (locate_labels) {
                    vise::core::TextLabelsHook located_labels{};
                    if (labels_located.ok &&
                        vise::core::text_labels_from_located(labels_located, located_labels)) {
                        text_labels_cfg = std::move(located_labels);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                               " not offered: its game code was not found (" +
                                               (labels_located.ok
                                                    ? std::string("an address has no step")
                                                    : labels_located.error) +
                                               ")");
                        text_labels_cfg.reset();
                    }
                }
                if (locate_messages) {
                    vise::core::TextMessagesHook located_messages{};
                    if (messages_located.ok &&
                        vise::core::text_messages_from_located(messages_located,
                                                               located_messages)) {
                        text_messages_cfg = std::move(located_messages);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::text_message_add_native_name) +
                                               " not offered: its game code was not found (" +
                                               (messages_located.ok
                                                    ? std::string("an address has no step")
                                                    : messages_located.error) +
                                               ")");
                        text_messages_cfg.reset();
                    }
                }
                if (locate_outfits) {
                    vise::core::OutfitCollectionsHook located_outfits{};
                    if (outfits_located.ok &&
                        vise::core::outfit_collections_from_located(outfits_located,
                                                                    located_outfits)) {
                        outfit_collections_cfg = std::move(located_outfits);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::outfit_collection_load_native_name) +
                                " not offered: its game code was not found (" +
                                (outfits_located.ok ? std::string("an address has no step")
                                                    : outfits_located.error) +
                                ")");
                        outfit_collections_cfg.reset();
                    }
                }
                if (locate_vehicles) {
                    vise::core::VehicleCreateHook located_vehicles{};
                    if (vehicles_located.ok &&
                        vise::core::vehicle_create_from_located(vehicles_located,
                                                                located_vehicles)) {
                        vehicle_create_cfg = std::move(located_vehicles);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::vehicle_create_native_name) +
                                               " not offered: its game code was not found (" +
                                               (vehicles_located.ok
                                                    ? std::string("an address has no step")
                                                    : vehicles_located.error) +
                                               ")");
                        vehicle_create_cfg.reset();
                    }
                }
                if (locate_timecycle) {
                    vise::core::TimecycleVarsHook located_timecycle{};
                    if (timecycle_located.ok &&
                        vise::core::timecycle_vars_from_located(
                            timecycle_located, *timecycle_vars_cfg, located_timecycle)) {
                        timecycle_vars_cfg = std::move(located_timecycle);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::timecycle_var_set_native_name) +
                                " not offered: its game code was not found (" +
                                (timecycle_located.ok
                                     ? std::string("an address has no step, or the update "
                                                   "pattern does not start with update_move_len "
                                                   "literal bytes")
                                     : timecycle_located.error) +
                                ")");
                        timecycle_vars_cfg.reset();
                    }
                }
                if (locate_objective) {
                    vise::core::ObjectiveTextHook located_objective{};
                    if (objective_located.ok &&
                        vise::core::objective_text_from_located(objective_located,
                                                                located_objective)) {
                        objective_text_cfg = std::move(located_objective);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::objective_show_native_name) +
                                               " not offered: its game code was not found (" +
                                               (objective_located.ok
                                                    ? std::string("an address has no step")
                                                    : objective_located.error) +
                                               ")");
                        objective_text_cfg.reset();
                    }
                }
                if (locate_watchdog) {
                    const std::string refused = stop_game_watchdog_in_game(
                        watchdog_located, matched_base, match->identity.image_size);
                    if (refused.empty()) {
                        log(VISE_LOG_INFO,
                            "stop_game_watchdog: the game's watchdog thread was asked to stop; "
                            "the game no longer ends itself after 30 s without progress, so a "
                            "real hang lasts until the game is closed");
                    } else {
                        log(VISE_LOG_WARN, "stop_game_watchdog: the game's watchdog keeps running: " +
                                               refused);
                    }
                }
            }

            // VISE::_SHOW_HINT, the game's own hint box: offered only when the
            // profile's hooks.hud_hint names its game code and every code check
            // there matches, or its code patterns found it.
            if (hud_hint_cfg.has_value()) {
                const std::string refused =
                    offer_hud_hint(*hud_hint_cfg, matched_base,
                                   match->identity.image_size, hud_hint_state, native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::hud_hint_native_name) +
                            " ready (the game's hint box; " +
                            (hud_hint_cfg->code_checks.empty()
                                 ? std::string("found by the profile's code patterns")
                                 : std::to_string(hud_hint_cfg->code_checks.size()) +
                                       " profile code checks passed") +
                            ")");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_INTERACTION_PROMPT_TEXT, an interaction prompt with a
            // mod's own words: offered only when the profile's
            // hooks.interaction_text code patterns found its game code.
            if (interaction_text_cfg.has_value()) {
                const std::string refused =
                    offer_interaction_text(*interaction_text_cfg, matched_base,
                                           match->identity.image_size, interaction_text_state,
                                           native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::interaction_text_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL, a game text
            // label with a mod's own words: offered only when the profile's
            // hooks.text_labels code patterns found the game's text lookup.
            if (text_labels_cfg.has_value()) {
                const std::string refused =
                    offer_text_labels(*text_labels_cfg, matched_base, match->identity.image_size,
                                      text_labels_state, native_registry);
                if (refused.empty()) {
                    text_labels_offered = true;
                    log(VISE_LOG_INFO, std::string(vise::core::text_label_set_native_name) + " and " +
                                           vise::core::text_label_clear_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_ADD_TEXT_MESSAGE, a game text message in the phone: offered
            // only when the profile's hooks.text_messages code patterns found the
            // message tables and the script heap's functions.
            if (text_messages_cfg.has_value()) {
                const std::string refused =
                    offer_text_messages(*text_messages_cfg, matched_base,
                                        match->identity.image_size, text_messages_state,
                                        native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::text_message_add_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::text_message_add_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_LOAD_OUTFIT_COLLECTION, the look of an outfit collection
            // loaded so it can dress a ped: offered only when the profile's
            // hooks.outfit_collections code pattern found the game's load.
            if (outfit_collections_cfg.has_value()) {
                const std::string refused =
                    offer_outfit_collections(*outfit_collections_cfg, matched_base,
                                             match->identity.image_size, outfit_collections_state,
                                             native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::outfit_collection_load_native_name) +
                            " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN,
                        std::string(vise::core::outfit_collection_load_native_name) +
                            " not offered: " + refused);
                }
            }

            // VISE::_CREATE_VEHICLE, a vehicle of any model put in the world:
            // offered only when the profile's hooks.vehicle_create code pattern
            // found the game's create queue.
            if (vehicle_create_cfg.has_value()) {
                const std::string refused =
                    offer_vehicle_create(*vehicle_create_cfg, matched_base,
                                         match->identity.image_size, vehicle_create_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::vehicle_create_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::vehicle_create_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_TIMECYCLE_VAR_OVERRIDE, VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE
            // and VISE::_GET_TIMECYCLE_VAR: offered only when the profile's
            // hooks.timecycle_vars code patterns found the game's timecycle
            // update and its tables. The state is never freed (see
            // TimecycleUpdateHook); the hook comes out when the worker stops,
            // by any path (TimecycleHookRemoval).
            if (timecycle_vars_cfg.has_value()) {
                timecycle_hook_state = new TimecycleUpdateHook();
                const std::string refused =
                    offer_timecycle_vars(*timecycle_vars_cfg, matched_base,
                                         match->identity.image_size, *timecycle_hook_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::timecycle_var_set_native_name) +
                                           ", " + vise::core::timecycle_var_clear_native_name +
                                           " and " + vise::core::timecycle_var_get_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    if (!timecycle_hook_state->hook.installed()) {
                        delete timecycle_hook_state;
                        timecycle_hook_state = nullptr;
                    }
                    log(VISE_LOG_WARN, std::string(vise::core::timecycle_var_set_native_name) +
                                           " and the other timecycle natives not offered: " +
                                           refused);
                }
            }

            // VISE::_CREATE_PED, one ped at a position, through the same
            // PED::_CREATE_PED_OUTFIT path vise-menu uses. Offered on the
            // build those two addresses were verified against.
            if (matched_profile->build == "1.0.2.1") {
                const std::string refused =
                    offer_ped_spawn(matched_base, match->identity.image_size, ped_spawn_state,
                                    native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::ped_spawn_native_name) +
                                           " ready (PED::_CREATE_PED_OUTFIT)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::ped_spawn_native_name) +
                                           " not offered: " + refused);
                }
            } else {
                log(VISE_LOG_INFO, std::string(vise::core::ped_spawn_native_name) +
                                       " not offered: only verified for build 1.0.2.1");
            }

            if (objective_text_cfg.has_value()) {
                const std::string refused =
                    offer_objective_text(*objective_text_cfg, matched_base,
                                         match->identity.image_size, objective_text_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::objective_show_native_name) + " and " +
                                           vise::core::objective_clear_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::objective_show_native_name) +
                                           " not offered: " + refused);
                }
            }

            log(VISE_LOG_INFO,
                "live native discovery complete: named=" + std::to_string(named_natives) +
                    ", pdata_total=" + std::to_string(pdata_discovered.size()) +
                    ", total_registered=" + std::to_string(native_registry.count()));

            uint32_t game_ui_hud_verified = 0u;
            uint32_t game_ui_hud_missing = 0u;
            const std::string game_ui_scripts_dir =
                path_to_utf8(root_path / utf8_to_path(config.scripts_dir));
            const bool game_ui_ready = vise::core::init_game_ui(
                g_game_ui, matched_base, match->identity.image_size, matched_profile->build,
                game_ui_scripts_dir, &native_registry, &has_valid_title_thread_tls,
                &has_valid_title_script, &log_game_ui_message, nullptr, game_ui_hud_verified,
                game_ui_hud_missing);

            // Game UI detours: every entry pattern below is a complete, non-RIP-relative
            // x86-64 prologue verified for 1.0.2.1.
            vise::core::InlineHook text_lookup_hook{};
            vise::core::InlineHook button_event_hook{};
            vise::core::InlineHook radio_parser_hook{};
            vise::core::InlineHook asset_override_hook{};
            vise::core::InlineHook pause_parse_hook{};
            vise::core::InlineHook pause_attach_hook{};
            vise::core::InlineHook pause_send_hook{};
            vise::core::InlineHook pause_route_hook{};
            vise::core::InlineHook settings_count_hook{};
            vise::core::InlineHook settings_change_hook{};
            vise::core::NearHook phone_register_hook{};
            vise::core::NearHook phone_unregister_hook{};
            vise::core::NearHook phone_field_hook{};
            vise::core::NearHook phone_cleared_hook{};
            vise::core::NearHook phone_text_hook{};
            bool text_hook_ok = false;
            bool button_hook_ok = false;
            bool override_ok = false;
            bool radio_ok = false;
            bool phone_ok = false;
            if (g_game_ui.page_symbols_ok) {
                constexpr std::array<uint8_t, 16> text_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x78,
                };
                constexpr std::array<uint8_t, 16> button_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38,
                };
                std::string hook_error;
                std::atomic<void*> text_trampoline{nullptr};
                if (text_lookup_hook.install(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(
                            matched_base + 0x37580D0u)),
                        reinterpret_cast<void*>(&vise::core::game_ui_text_lookup),
                        text_prologue, text_prologue.size(), &hook_error, &text_trampoline)) {
                    vise::core::game_ui_text_hook_install(text_trampoline.load());
                    text_hook_ok = true;
                    log(VISE_LOG_INFO, "game ui: text lookup hook installed");
                } else {
                    log(VISE_LOG_WARN, "game ui: text lookup hook not installed: " + hook_error);
                }
                hook_error.clear();
                std::atomic<void*> button_trampoline{nullptr};
                if (button_event_hook.install(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(
                            matched_base + 0x2358620u)),
                        reinterpret_cast<void*>(&vise::core::game_ui_button_event),
                        button_prologue, button_prologue.size(), &hook_error,
                        &button_trampoline)) {
                    vise::core::game_ui_button_hook_install(button_trampoline.load());
                    button_hook_ok = true;
                    log(VISE_LOG_INFO, "game ui: alert button hook installed");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: alert button hook not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_pages_ready(g_game_ui, text_hook_ok && button_hook_ok);
            log(VISE_LOG_INFO,
                std::string("game ui pages: ") +
                    (g_game_ui.page_ready ? "ready (text and button hooks installed)"
                                          : "unavailable"));

            if (g_game_ui.pause_symbols_ok && g_game_ui.page_ready) {
                constexpr std::array<uint8_t, 19> parse_prologue = {
                    0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56,
                    0x57, 0x53, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 18> attach_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83,
                    0xEC, 0x50, 0x80, 0xB9, 0x7E, 0x01, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 15> send_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B,
                    0x01, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF,
                };
                constexpr std::array<uint8_t, 16> route_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48,
                    0x89, 0xCF, 0x48, 0x89, 0xD6, 0x8B, 0x49, 0x1C,
                };
                std::string hook_error;
                std::atomic<void*> parse_trampoline{nullptr};
                std::atomic<void*> attach_trampoline{nullptr};
                std::atomic<void*> send_trampoline{nullptr};
                std::atomic<void*> route_trampoline{nullptr};
                const auto at = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + rva));
                };
                const bool parse_ok = pause_parse_hook.install(
                    at(0x4062610u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_parse_array),
                    parse_prologue, parse_prologue.size(), &hook_error, &parse_trampoline);
                hook_error.clear();
                const bool attach_ok = parse_ok && pause_attach_hook.install(
                    at(0x57E5AB0u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_attach), attach_prologue,
                    attach_prologue.size(), &hook_error, &attach_trampoline);
                hook_error.clear();
                const bool send_ok = attach_ok && pause_send_hook.install(
                    at(0x591110u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_send), send_prologue,
                    send_prologue.size(), &hook_error, &send_trampoline);
                hook_error.clear();
                const bool route_ok = send_ok && pause_route_hook.install(
                    at(0x22BEE30u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_route), route_prologue,
                    route_prologue.size(), &hook_error, &route_trampoline);
                if (parse_ok && attach_ok && send_ok && route_ok) {
                    vise::core::game_ui_pause_hook_install(
                        parse_trampoline.load(), attach_trampoline.load(),
                        send_trampoline.load(), route_trampoline.load());
                    vise::core::game_ui_set_pause_ready(g_game_ui, true);
                    log(VISE_LOG_INFO, "game ui pause rows: ready (four detours installed)");
                } else {
                    (void)pause_route_hook.uninstall();
                    (void)pause_send_hook.uninstall();
                    (void)pause_attach_hook.uninstall();
                    (void)pause_parse_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui pause rows: not installed: " + hook_error);
                }
            }
            log(VISE_LOG_INFO, std::string("game ui pause rows: ") +
                                   (g_game_ui.pause_ready ? "ready" : "unavailable"));

            if (g_game_ui.settings_symbols_ok && text_hook_ok) {
                constexpr std::array<uint8_t, 19> count_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48,
                    0x89, 0xCF, 0x48, 0x8B, 0x89, 0x20, 0x02, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 19> change_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57,
                    0x55, 0x53, 0x48, 0x81, 0xEC, 0x38, 0x07, 0x00, 0x00,
                };
                std::string hook_error;
                std::atomic<void*> count_trampoline{nullptr};
                std::atomic<void*> change_trampoline{nullptr};
                const auto at = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + rva));
                };
                const bool count_ok = settings_count_hook.install(
                    at(0x239E0A0u),
                    reinterpret_cast<void*>(&vise::core::game_ui_settings_section_count),
                    count_prologue, count_prologue.size(), &hook_error, &count_trampoline);
                hook_error.clear();
                const bool change_ok = count_ok && settings_change_hook.install(
                    at(0x23A7A20u),
                    reinterpret_cast<void*>(&vise::core::game_ui_settings_value_change),
                    change_prologue, change_prologue.size(), &hook_error, &change_trampoline);
                if (count_ok && change_ok) {
                    vise::core::game_ui_settings_hook_install(
                        count_trampoline.load(), change_trampoline.load());
                    vise::core::game_ui_set_settings_ready(g_game_ui, true);
                    log(VISE_LOG_INFO, "game ui settings rows: ready (two detours installed)");
                } else {
                    (void)settings_change_hook.uninstall();
                    (void)settings_count_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui settings rows: not installed: " + hook_error);
                }
            }
            log(VISE_LOG_INFO, std::string("game ui settings rows: ") +
                                   (g_game_ui.settings_ready ? "ready" : "unavailable"));

            if (g_game_ui.picture_ready && g_game_ui.picture_override_symbols_ok) {
                // 15, not 16: one more byte splits `mov r14, r9`, r14 stays
                // unset and the resolver faults reading through it.
                constexpr std::array<uint8_t, 15> asset_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                    0x58, 0x48, 0x89, 0xCF, 0x4C, 0x89, 0xC1,
                };
                std::string hook_error;
                std::atomic<void*> asset_trampoline{nullptr};
                const bool asset_ok = asset_override_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x4037A10u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_asset_override),
                    asset_prologue, asset_prologue.size(), &hook_error, &asset_trampoline);
                if (asset_ok) {
                    // Asset lookup only. The ready/natural-size gate hooks are
                    // needed for picture-sized elements; the wallpaper is
                    // screen-sized, and those hooks faulted at boot.
                    vise::core::game_ui_override_hook_install(asset_trampoline.load(), nullptr,
                                                              nullptr);
                    override_ok = true;
                    log(VISE_LOG_INFO,
                        "game ui: picture asset override installed (gate off)");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: picture asset override not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_override_ready(g_game_ui, override_ok);
            log(VISE_LOG_INFO,
                std::string("game ui picture override: ") +
                    (g_game_ui.picture_override ? "ready" : "unavailable"));

            if (g_game_ui.radio_symbols_ok) {
                constexpr std::array<uint8_t, 18> radio_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00,
                    0x00, 0x48, 0x8D, 0x5C, 0x24, 0x28, 0x48, 0x89, 0xCF,
                };
                std::string hook_error;
                std::atomic<void*> radio_trampoline{nullptr};
                if (radio_parser_hook.install(
                        reinterpret_cast<void*>(
                            static_cast<uintptr_t>(matched_base + 0x5B23F90u)),
                        reinterpret_cast<void*>(&vise::core::game_ui_radio_parser),
                        radio_prologue, radio_prologue.size(), &hook_error,
                        &radio_trampoline)) {
                    vise::core::game_ui_radio_hook_install(radio_trampoline.load());
                    radio_ok = true;
                    log(VISE_LOG_INFO, "game ui: radio station parser hook installed");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: radio station parser hook not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_radio_ready(g_game_ui, radio_ok);
            log(VISE_LOG_INFO,
                std::string("game ui radio: ") +
                    (g_game_ui.radio_ready ? "ready" : "unavailable"));

            // Phone: the home grid and wallpaper live in the phone script's
            // heap. Watch the binding commands that name the home object and
            // the script's own wallpaper notification; the writer runs only
            // inside the grid fill window (M1) under the fault guard.
            // The hook prologues must end on whole instructions. The symbol
            // checks use shorter prefixes (they end inside the final `js`), so
            // the hook lengths below include the full `js rel8`/`js rel32`.
            constexpr bool enable_phone_hooks = true;
            if (enable_phone_hooks && g_game_ui.phone_symbols_ok) {
                constexpr std::array<uint8_t, 18> register_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10, 0x00, 0x48,
                    0x89, 0xCE, 0x0F, 0x88, 0x89, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 14> unregister_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10,
                    0x00, 0x48, 0x89, 0xCE, 0x78, 0x7F,
                };
                constexpr std::array<uint8_t, 15> field_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                    0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x28,
                };
                constexpr std::array<uint8_t, 15> cleared_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                    0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x28,
                };
                constexpr std::array<uint8_t, 16> phone_text_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x83,
                    0x79, 0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x44,
                };
                std::string hook_error;
                std::atomic<void*> register_trampoline{nullptr};
                std::atomic<void*> unregister_trampoline{nullptr};
                std::atomic<void*> field_trampoline{nullptr};
                std::atomic<void*> cleared_trampoline{nullptr};
                std::atomic<void*> text_trampoline{nullptr};
                const bool register_ok = phone_register_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CCEE0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_register_object),
                    nullptr, register_prologue, 5u, &hook_error, &register_trampoline);
                hook_error.clear();
                const bool unregister_ok = register_ok && phone_unregister_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CE460u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_unregister_object),
                    nullptr, unregister_prologue, 5u, &hook_error, &unregister_trampoline);
                hook_error.clear();
                const bool field_ok = unregister_ok && phone_field_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CC9A0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_field_changed),
                    nullptr, field_prologue, 6u, &hook_error, &field_trampoline);
                hook_error.clear();
                const bool cleared_ok = field_ok && phone_cleared_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CC860u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_array_cleared),
                    nullptr, cleared_prologue, 6u, &hook_error, &cleared_trampoline);
                hook_error.clear();
                const bool text_ok = cleared_ok && phone_text_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x37589B0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_text_created),
                    nullptr, phone_text_prologue, 7u, &hook_error, &text_trampoline);
                if (register_ok && unregister_ok && field_ok && cleared_ok && text_ok) {
                    vise::core::game_ui_phone_hook_install(
                        register_trampoline.load(), unregister_trampoline.load(),
                        field_trampoline.load(), cleared_trampoline.load(),
                        text_trampoline.load());
                    phone_ok = true;
                    log(VISE_LOG_INFO, "game ui: phone home and grid hooks installed");
                } else {
                    // A partial set would leave global UI commands hooked with a
                    // broken trampoline, so take down whatever did install.
                    phone_text_hook.uninstall();
                    phone_cleared_hook.uninstall();
                    phone_field_hook.uninstall();
                    phone_unregister_hook.uninstall();
                    phone_register_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui: phone hooks not installed: register=" +
                            std::to_string(register_ok ? 1 : 0) + " unregister=" +
                            std::to_string(unregister_ok ? 1 : 0) + " field=" +
                            std::to_string(field_ok ? 1 : 0) + " cleared=" +
                            std::to_string(cleared_ok ? 1 : 0) + " text=" +
                            std::to_string(text_ok ? 1 : 0) + " error=" + hook_error);
                }
            }
            vise::core::game_ui_set_phone_ready(g_game_ui, phone_ok);
            log(VISE_LOG_INFO,
                std::string("game ui phone: ") +
                    (g_game_ui.phone_ready ? "ready" : "unavailable"));

            log(VISE_LOG_INFO,
                "game ui address table: hud verified=" + std::to_string(game_ui_hud_verified) +
                    " missing=" + std::to_string(game_ui_hud_missing) + "; pause verified=" +
                    std::to_string(g_game_ui.status_pause_verified) + " of " +
                    std::to_string(7u) + "; settings verified=" +
                    std::to_string(g_game_ui.status_settings_verified) + " of " +
                    std::to_string(7u) +
                    " (no game call is made until every required byte matches); ready=" +
                    std::string(game_ui_ready ? "yes" : "no"));
            const vise_gameui_api_v1* game_ui_api = vise::core::make_game_ui_api(g_game_ui);
            log(VISE_LOG_INFO,
                std::string("game ui surfaces: ") + g_game_ui.status_text.data());

            vise::offline::Core core(&CoreRuntime::plugin_log_sink, this, config.enable_overlay);
            if (native_registry.count() > 0u) {
                core.set_native_registry(&native_registry);
                log(VISE_LOG_INFO,
                    "native registry attached to core (count=" +
                        std::to_string(native_registry.count()) + ")");
            }
            vise::offline::PluginManager manager(core, {
                .watch = config.enable_plugin_watch,
                .extension = u8".asi",
                .dispatch_mutex = &g_core_dispatch_mutex,
            });

            const std::filesystem::path plugins_dir =
                root_path / utf8_to_path(config.plugins_dir);
            std::error_code plugins_ec;
            if (!std::filesystem::is_directory(plugins_dir, plugins_ec) || plugins_ec) {
                log(VISE_LOG_WARN,
                    "plugins directory unavailable: '" + path_to_utf8(plugins_dir) + "'");
            }

            const auto report = manager.load_directory(plugins_dir);
            for (const auto& plugin_name : manager.loaded_names()) {
                log(VISE_LOG_INFO, "loaded plugin '" + plugin_name + "'");
            }
            for (const auto& plain_name : report.plain) {
                log(VISE_LOG_INFO,
                    "loaded plain ASI '" + plain_name +
                        "' (no vise_plugin_init, so VISE keeps it loaded but does not call it)");
            }
            for (const auto& failure : report.failures) {
                log(VISE_LOG_ERROR, failure.message);
            }
            log(VISE_LOG_INFO,
                "plugin directory load complete: loaded=" + std::to_string(report.loaded) +
                    ", failed=" + std::to_string(report.failures.size()) +
                    ", plain=" + std::to_string(report.plain.size()));

            const auto luau_set_gameui_bridge =
                manager.find_loaded_symbol<vise_luau_set_gameui_bridge_fn>(
                    "vise_luau_set_gameui_bridge", "vise-luau.asi");
            bool luau_gameui_bound = false;
            if (luau_set_gameui_bridge != nullptr) {
                const vise_status_t bound = luau_set_gameui_bridge(game_ui_api);
                if (bound == VISE_OK) {
                    luau_gameui_bound = true;
                    log(VISE_LOG_INFO,
                        std::string("Luau game UI bridge bound (available=") +
                            (g_game_ui.api.available != 0u ? "yes" : "no") + ")");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau game UI bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            std::filesystem::path scripts_dir =
                root_path / utf8_to_path(config.scripts_dir);
            if (!scripts_dir.is_absolute()) {
                std::error_code abs_ec;
                const auto abs_scripts = std::filesystem::absolute(scripts_dir, abs_ec);
                if (!abs_ec && !abs_scripts.empty())
                    scripts_dir = abs_scripts;
            }

            if (config.enable_luau_watch) {
                const auto watch_dir =
                    manager.find_loaded_symbol<vise_luau_watch_directory_fn>(
                        "vise_luau_watch_directory", "vise-luau.asi");
                if (watch_dir != nullptr) {
                    std::error_code scripts_ec;
                    if (std::filesystem::is_directory(scripts_dir, scripts_ec) && !scripts_ec) {
                        const std::string utf8_scripts_dir = path_to_utf8(scripts_dir);
                        const vise_status_t watch_status = watch_dir(vise::view(utf8_scripts_dir));
                        if (watch_status == VISE_OK) {
                            g_luau_watch_active.store(1u, std::memory_order_relaxed);
                            log(VISE_LOG_INFO,
                                "luau directory watch active: '" + utf8_scripts_dir + "'");
                        } else {
                            log(VISE_LOG_WARN,
                                "vise_luau_watch_directory failed for '" + utf8_scripts_dir +
                                    "' (status=" + std::string(vise_status_name(watch_status)) +
                                    ")");
                        }
                    } else {
                        log(VISE_LOG_INFO,
                            "luau directory watch skipped; directory unavailable: '" +
                                path_to_utf8(scripts_dir) + "'");
                    }
                }
            }

            const auto publish_plugin_counts = [](vise::offline::PluginManager::Counts counts) {
                g_loaded_plugins.store(static_cast<uint32_t>(counts.loaded), std::memory_order_relaxed);
                g_failed_plugins.store(static_cast<uint32_t>(counts.failed), std::memory_order_relaxed);
                g_reloadable_plugins.store(static_cast<uint32_t>(counts.reloadable),
                                           std::memory_order_relaxed);
            };
            publish_plugin_counts(manager.counts());
            g_matched_image_base.store(matched_base, std::memory_order_relaxed);
            g_tick_count.store(0u, std::memory_order_relaxed);
            g_state.store(VISE_CORE_ACTIVE, std::memory_order_release);

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            vise::core::Dx12ImGuiOverlay overlay{};
            bool overlay_installed = false;
            vise_luau_set_ui_bridge_fn luau_set_ui_bridge = nullptr;
            vise_luau_ui_bridge_v1 luau_ui_bridge{};
            bool luau_ui_bound = false;
            if (config.enable_overlay) {
                luau_set_ui_bridge = manager.find_loaded_symbol<vise_luau_set_ui_bridge_fn>(
                    "vise_luau_set_ui_bridge", "vise-luau.asi");
                const auto luau_dispatch_ui =
                    manager.find_loaded_symbol<vise_luau_dispatch_ui_fn>(
                        "vise_luau_dispatch_ui", "vise-luau.asi");

                vise::core::Dx12ImGuiOverlay::Config overlay_cfg{};
                overlay_cfg.prefer_warp = false;
                overlay_cfg.enable_f2_toggle = false;
                overlay_cfg.use_default_window = false;
                overlay.set_render_fn([&core]() {
                    std::unique_lock<std::mutex> core_lock(g_core_dispatch_mutex, std::try_to_lock);
                    if (core_lock.owns_lock()) {
                        (void)core.dispatch_ui();
                    }
                });
                if (luau_set_ui_bridge != nullptr && luau_dispatch_ui != nullptr) {
                    overlay.set_asset_root(scripts_dir);
                    const auto imgui_bridge = vise::core::make_imgui_ui_draw_bridge();
                    luau_ui_bridge.size = sizeof(vise_luau_ui_bridge_v1);
                    luau_ui_bridge.ctx = imgui_bridge.ctx;
                    luau_ui_bridge.begin_window = imgui_bridge.begin_window;
                    luau_ui_bridge.end_window = imgui_bridge.end_window;
                    luau_ui_bridge.text = imgui_bridge.text;
                    luau_ui_bridge.button = imgui_bridge.button;
                    luau_ui_bridge.checkbox = imgui_bridge.checkbox;
                    luau_ui_bridge.slider_float = imgui_bridge.slider_float;
                    luau_ui_bridge.slider_int = imgui_bridge.slider_int;
                    luau_ui_bridge.separator = imgui_bridge.separator;
                    luau_ui_bridge.same_line = imgui_bridge.same_line;
                    luau_ui_bridge.push_color = imgui_bridge.push_style_color;
                    luau_ui_bridge.pop_color = imgui_bridge.pop_style_color;
                    luau_ui_bridge.draw_rect = imgui_bridge.draw_rect;
                    luau_ui_bridge.draw_text = imgui_bridge.draw_text;
                    luau_ui_bridge.draw_line = imgui_bridge.draw_line;
                    luau_ui_bridge.draw_image = imgui_bridge.draw_image;
                    luau_ui_bridge.load_font = imgui_bridge.load_font;
                    luau_ui_bridge.push_font = imgui_bridge.push_font;
                    luau_ui_bridge.pop_font = imgui_bridge.pop_font;
                    luau_ui_bridge.measure_text = imgui_bridge.measure_text;
                    luau_ui_bridge.draw_text_ex = imgui_bridge.draw_text_ex;
                    luau_ui_bridge.create_canvas = imgui_bridge.create_canvas;
                    luau_ui_bridge.update_canvas = imgui_bridge.update_canvas;
                    luau_ui_bridge.draw_canvas = imgui_bridge.draw_canvas;
                    luau_ui_bridge.destroy_canvas = imgui_bridge.destroy_canvas;
                    luau_ui_bridge.get_viewport_size = imgui_bridge.get_viewport_size;
                    luau_ui_bridge.push_clip_rect = imgui_bridge.push_clip_rect;
                    luau_ui_bridge.pop_clip_rect = imgui_bridge.pop_clip_rect;
                    luau_ui_bridge.draw_rect_outline = imgui_bridge.draw_rect_outline;
                    if (luau_set_ui_bridge(&luau_ui_bridge) == VISE_OK) {
                        luau_ui_bound = true;
                        overlay.set_hud_fn([&overlay, luau_dispatch_ui]() {
                            (void)luau_dispatch_ui(overlay.visible() ? 1 : 0);
                        });
                        log(VISE_LOG_INFO, "Luau custom UI/HUD bridge bound to DX12 ImGui overlay");
                    }
                }
                const HRESULT overlay_hr = overlay.install_auto_hook(overlay_cfg);
                if (SUCCEEDED(overlay_hr)) {
                    overlay_installed = true;
                    log(VISE_LOG_INFO, "DX12 ImGui overlay installed (toggle: Insert)");
                } else {
                    if (luau_ui_bound) {
                        (void)luau_set_ui_bridge(nullptr);
                        luau_ui_bound = false;
                    }
                    overlay.set_hud_fn({});
                    overlay.set_render_fn({});
                    log(VISE_LOG_WARN,
                        "DX12 ImGui overlay installation failed (hr=" +
                            format_hex_u32(static_cast<uint32_t>(overlay_hr)) +
                            "); continuing without overlay");
                }
            } else {
                log(VISE_LOG_INFO, "DX12 ImGui overlay disabled by config (enable_overlay=false)");
            }
#endif

            const uint32_t safe_tick_hz = std::max<uint32_t>(config.tick_hz, 1u);
            const auto tick_interval =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(1.0 / static_cast<double>(safe_tick_hz)));

            vise::core::InlineHook script_hook{};
            bool using_script_thread_hook = false;
            if (matched_profile->script_tick.has_value() &&
                matched_profile->script_tick->rva < match->identity.image_size) {
                const auto& hook_cfg = *matched_profile->script_tick;
                void* target_addr = reinterpret_cast<void*>(
                    static_cast<uintptr_t>(matched_base + hook_cfg.rva));
                std::string hook_error;

                g_script_bridge.active.store(false, std::memory_order_relaxed);
                g_script_bridge.core = &core;
                g_script_bridge.text_labels = text_labels_offered ? &text_labels_state : nullptr;
                g_script_bridge.image_base = matched_base;
                g_script_bridge.image_size = match->identity.image_size;
                g_script_bridge.scheduler.reset(tick_interval);
                g_script_bridge.total_ticks.store(0u, std::memory_order_relaxed);
                g_script_bridge.logged_rich_program.store(false, std::memory_order_relaxed);
                g_script_bridge.program_cache.clear();
                g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                g_script_bridge.region_cache_cursor = 0u;
                g_script_bridge.cached_vtbl = 0u;
                g_script_bridge.cached_get_program_fn = 0u;
                g_script_bridge.original_interp.store(nullptr, std::memory_order_release);

                g_script_bridge.context_probe.store(nullptr, std::memory_order_relaxed);
                g_script_bridge.context_probe_faulted.store(false, std::memory_order_relaxed);
                g_script_bridge.window_ticks = 0u;
                g_script_bridge.window_passed = 0u;
                g_script_bridge.window_start = {};
                g_script_bridge.reports = 0u;
                g_script_bridge.low_rate_warnings = 0u;
                g_script_bridge.configured_tick_hz = config.tick_hz;
                g_script_bridge.waiting = false;
                g_script_bridge.warned_waiting = false;
                if (script_context_cfg.has_value()) {
                    const auto& probe_cfg = *script_context_cfg;
                    void* probe_addr = nullptr;
                    if (probe_cfg.rva < match->identity.image_size &&
                        probe_cfg.prologue.size() <=
                            static_cast<std::size_t>(match->identity.image_size - probe_cfg.rva)) {
                        probe_addr = reinterpret_cast<void*>(
                            static_cast<uintptr_t>(matched_base + probe_cfg.rva));
                    }
                    // A located function was matched by its code pattern instead.
                    const bool located = !probe_cfg.locate.empty();
                    if (probe_addr && (located || code_bytes_match(probe_addr, probe_cfg.prologue))) {
                        g_script_bridge.context_probe.store(probe_addr, std::memory_order_relaxed);
                        log(VISE_LOG_INFO,
                            "script ticks wait for a game script with a resource container (check at " +
                                format_hex_u64(matched_base + probe_cfg.rva) +
                                ", rva=" + format_hex_u32(probe_cfg.rva) +
                                (located ? ", found by the profile's code pattern)" : ")"));
                    } else {
                        log(VISE_LOG_WARN,
                            "script-context check skipped: the code at rva=" +
                                format_hex_u32(probe_cfg.rva) +
                                " does not match the profile; ticks run in any script context");
                    }
                }

                if (script_hook.install(target_addr,
                                        reinterpret_cast<void*>(&script_tick_detour),
                                        hook_cfg.prologue,
                                        hook_cfg.patch_len,
                                        &hook_error,
                                        &g_script_bridge.original_interp)) {
                    g_script_bridge.active.store(true, std::memory_order_release);
                    using_script_thread_hook = true;
                    log(VISE_LOG_INFO,
                        "script-thread inline hook installed at " +
                            format_hex_u64(matched_base + hook_cfg.rva) +
                            " (rva=" + format_hex_u32(hook_cfg.rva) +
                            ", patch_len=" + std::to_string(hook_cfg.patch_len) + ")");
                } else {
                    g_script_bridge.core = nullptr;
                    g_script_bridge.text_labels = nullptr;
                    log(VISE_LOG_WARN,
                        "script-thread inline hook skipped (" + hook_error +
                            "); using worker tick loop");
                }
            }

            // Read-only watches on game natives the profile names. Each state
            // is immortal once its hook went live: a game thread may still be
            // inside the detour after uninstall.
            std::vector<NativeWatchState*> native_watches;
            // Reserved first, so recording a live watch never allocates; the
            // guard removes them if the worker leaves by an exception.
            native_watches.reserve(matched_profile->native_watch.size());
            NativeWatchRemoval native_watch_removal{native_watches};
            for (const auto& entry : matched_profile->native_watch) {
                const std::string where = entry.name + " (rva=" + format_hex_u32(entry.rva) + ")";
                if (entry.rva >= match->identity.image_size ||
                    entry.prologue.size() >
                        static_cast<std::size_t>(match->identity.image_size - entry.rva)) {
                    log(VISE_LOG_WARN, "native watch skipped: " + where + " is outside the image");
                    continue;
                }
                void* watch_target =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + entry.rva));
                if (!code_bytes_match(watch_target, entry.prologue)) {
                    log(VISE_LOG_WARN, "native watch skipped: the code of " + where +
                                           " does not match the profile");
                    continue;
                }
                auto* state = new NativeWatchState();
                state->name = entry.name;
                state->image_base = matched_base;
                state->image_size = match->identity.image_size;
                std::string watch_error;
                if (!state->hook.install(watch_target,
                                         reinterpret_cast<void*>(&native_watch_detour),
                                         state,
                                         entry.prologue,
                                         entry.move_len,
                                         &watch_error,
                                         &state->original)) {
                    log(VISE_LOG_WARN,
                        "native watch skipped: " + where + " (" + watch_error + ")");
                    delete state; // never went live, so nothing can reach it
                    continue;
                }
                native_watches.push_back(state);
            }
            if (!matched_profile->native_watch.empty()) {
                log(VISE_LOG_INFO,
                    "native watch: " + std::to_string(native_watches.size()) + " of " +
                        std::to_string(matched_profile->native_watch.size()) +
                        " natives hooked (read-only logging, up to " +
                        std::to_string(kNativeWatchMaxDumps) + " calls each)");
            }

            auto total_ticks = vise::offline::run_plugin_worker(
                manager, {wait_mutex_, wait_cv_, stop_requested_, plugin_reload_requests_},
                config.enable_plugin_watch, !using_script_thread_hook, tick_interval,
                [&core](double dt_seconds, uint64_t ticks) {
                    std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                    (void)core.dispatch(dt_seconds);
                    g_tick_count.store(ticks, std::memory_order_relaxed);
                },
                publish_plugin_counts);
            if (using_script_thread_hook) {
                // Texture-set holds can only go back on the game thread: ask its
                // next tick to do it while VISE still ticks there.
                if (!vise::core::game_ui_release_on_game_thread(g_game_ui, std::chrono::milliseconds(500)))
                    log(VISE_LOG_WARN, "game ui: no game-thread tick to give texture sets back");
                g_script_bridge.active.store(false, std::memory_order_release);
                drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds(500));
                (void)script_hook.uninstall();
                {
                    std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                    g_script_bridge.core = nullptr;
                    g_script_bridge.text_labels = nullptr;
                }
                // original_interp stays: a thread already in the detour still calls it.
                total_ticks = g_script_bridge.total_ticks.load(std::memory_order_relaxed);
                log(VISE_LOG_INFO, "script-thread inline hook uninstalled");
            }

            remove_native_watches(native_watches);
            if (timecycle_hook_state != nullptr && timecycle_hook_state->hook.installed()) {
                const bool removed = timecycle_hook_state->hook.uninstall();
                log(removed ? VISE_LOG_INFO : VISE_LOG_WARN,
                    std::string("timecycle update hook ") +
                        (removed ? "removed" : "could not be removed") + "; overrides were written in " +
                        std::to_string(timecycle_hook_state->native.frames.load(
                            std::memory_order_relaxed)) +
                        " frames");
            }

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            if (overlay_installed) {
                overlay.uninstall();
                overlay.set_hud_fn({});
                overlay.set_render_fn({});
                overlay_installed = false;
                log(VISE_LOG_INFO, "DX12 ImGui overlay uninstalled");
            }
            if (luau_ui_bound && luau_set_ui_bridge != nullptr) {
                (void)luau_set_ui_bridge(nullptr);
                luau_ui_bound = false;
            }
#endif
            if (luau_gameui_bound && luau_set_gameui_bridge != nullptr) {
                (void)luau_set_gameui_bridge(nullptr);
                luau_gameui_bound = false;
            }
            vise::core::game_ui_shutdown(g_game_ui);
            (void)radio_parser_hook.uninstall();
            (void)archive_create_hook.uninstall_keep_trampoline();
            (void)archive_create_plain_hook.uninstall_keep_trampoline();
            (void)settings_change_hook.uninstall();
            (void)settings_count_hook.uninstall();
            (void)pause_route_hook.uninstall();
            (void)pause_send_hook.uninstall();
            (void)pause_attach_hook.uninstall();
            (void)pause_parse_hook.uninstall();
            (void)button_event_hook.uninstall();
            (void)text_lookup_hook.uninstall();

            core.set_native_registry(nullptr);
            log(VISE_LOG_INFO, "tick loop stopped; total_ticks=" + std::to_string(total_ticks));
            log(VISE_LOG_INFO, "unloading plugins");
            manager.unload_all();
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            log(VISE_LOG_INFO, "vise_core worker stopped");
        } catch (...) {
            g_script_bridge.active.store(false, std::memory_order_release);
            drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds(500));
            {
                std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                g_script_bridge.core = nullptr;
                g_script_bridge.text_labels = nullptr;
            }
            log(VISE_LOG_ERROR, "unexpected exception in vise_core worker thread");
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
        }
    }

    std::mutex lifecycle_mutex_;
    std::mutex log_mutex_;
    std::ofstream log_stream_;
    std::atomic<int32_t> min_log_level_{static_cast<int32_t>(VISE_LOG_INFO)};
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    bool active_ = false;
    bool stop_requested_ = false;
    std::vector<std::filesystem::path> plugin_reload_requests_;
    std::thread worker_;
};

CoreRuntime& runtime()
{
    // Intentionally immortal on process exit: destroying a joinable std::thread
    // during DLL_PROCESS_DETACH (lpvReserved != nullptr) calls std::terminate()
    // (0xC0000409) or deadlocks the loader lock. Explicit teardown uses
    // vise_core_shutdown().
    static CoreRuntime* instance = new CoreRuntime();
    return *instance;
}

void log_runtime_info(std::string_view message) noexcept
{
    try {
        runtime().log_info(message);
    } catch (...) {
    }
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept
{
    try {
        std::string message(prefix);
        if (target != nullptr) {
            message += " (handler=";
            message += format_hex_u64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target)));
            message += ")";
        }
        message += ": ";
        message += vise::core::format_fault_report(report);
        runtime().log_error(message);
    } catch (...) {
    }
}

void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept
{
    runtime().log_message(level, message);
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_core_module = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap(const wchar_t* root_dir)
{
    try {
        return runtime().bootstrap(root_dir);
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap_utf8(const char* root_dir)
{
    try {
        if (!root_dir || root_dir[0] == '\0')
            return runtime().bootstrap(nullptr);
        const std::wstring wide_root = utf8_to_path(root_dir).wstring();
        return runtime().bootstrap(wide_root.c_str());
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API void VISE_CALL vise_core_shutdown(void)
{
    try {
        runtime().shutdown();
    } catch (...) {
    }
}

VISE_CORE_API int VISE_CALL vise_core_get_status(vise_core_status_info_t* out_status)
{
    if (!out_status || out_status->size < VISE_CORE_STATUS_INFO_V1_SIZE)
        return 0;

    const uint32_t requested_size = out_status->size;
    const uint32_t full_size = static_cast<uint32_t>(sizeof(vise_core_status_info_t));
    const uint32_t copy_size = (requested_size < full_size) ? requested_size : full_size;

    vise_core_status_info_t snapshot{};
    snapshot.size = copy_size;
    snapshot.state = g_state.load(std::memory_order_acquire);
    snapshot.loaded_plugins = g_loaded_plugins.load(std::memory_order_relaxed);
    snapshot.failed_plugins = g_failed_plugins.load(std::memory_order_relaxed);
    snapshot.matched_image_base = g_matched_image_base.load(std::memory_order_relaxed);
    snapshot.tick_count = g_tick_count.load(std::memory_order_relaxed);
    snapshot.luau_watch_active = g_luau_watch_active.load(std::memory_order_relaxed);
    snapshot.reserved = 0u;

    std::memcpy(out_status, &snapshot, copy_size);
    return 1;
}

VISE_CORE_API int VISE_CALL vise_core_reload_plugin(const char* name_or_path)
{
    try {
        return runtime().request_plugin_reload(name_or_path);
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API uint32_t VISE_CALL vise_core_get_reloadable_plugin_count(void)
{
    return g_state.load(std::memory_order_acquire) == VISE_CORE_ACTIVE
        ? g_reloadable_plugins.load(std::memory_order_relaxed) : 0u;
}

VISE_CORE_API int VISE_CALL vise_core_get_ui_bridge(void* out_bridge, uint32_t bridge_size)
{
    if (out_bridge == nullptr || bridge_size < sizeof(uint32_t))
        return 0;
#ifdef _WIN32
    auto bridge = vise::core::make_imgui_ui_draw_bridge();
    const uint32_t copy_size =
        bridge_size < sizeof(bridge) ? bridge_size : static_cast<uint32_t>(sizeof(bridge));
    bridge.size = copy_size;
    std::memcpy(out_bridge, &bridge, copy_size);
    return 1;
#else
    (void)out_bridge;
    (void)bridge_size;
    return 0;
#endif
}

} // extern "C"

