#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "linux_inline_hook.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#if defined(__linux__) && defined(__x86_64__)
#  define VISE_LINUX_INLINE_HOOK_X64 1
#  include <sys/mman.h>
#  include <unistd.h>
#else
#  define VISE_LINUX_INLINE_HOOK_X64 0
#endif

namespace vise::linux_preload {
namespace {

void set_error(std::string* out_error, std::string_view message)
{
    if (out_error != nullptr)
        out_error->assign(message);
}

uint64_t align_down_u64(uint64_t value, uint64_t alignment) noexcept
{
    if (alignment == 0u)
        return value;
    return (value / alignment) * alignment;
}

uint64_t align_up_u64(uint64_t value, uint64_t alignment) noexcept
{
    if (alignment == 0u)
        return value;
    const uint64_t rem = value % alignment;
    if (rem == 0u)
        return value;
    if (value > std::numeric_limits<uint64_t>::max() - (alignment - rem))
        return std::numeric_limits<uint64_t>::max();
    return value + (alignment - rem);
}

uint64_t abs_diff_u64(uint64_t a, uint64_t b) noexcept
{
    return (a >= b) ? (a - b) : (b - a);
}

#if VISE_LINUX_INLINE_HOOK_X64

std::size_t query_page_size() noexcept
{
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return 4096u;
    return static_cast<std::size_t>(page);
}

bool is_within_rel32(uint64_t from_addr, uint64_t to_addr) noexcept
{
    std::array<uint8_t, 5> scratch{};
    return encode_rel32_jmp(from_addr, to_addr, scratch);
}

void* mmap_near_rip(uint64_t target_addr,
                    std::size_t alloc_size,
                    std::size_t page_size,
                    const std::vector<ProcMapEntry>& maps) noexcept
{
    if (alloc_size == 0u || page_size == 0u)
        return nullptr;

    auto try_hint = [target_addr, alloc_size](uint64_t hint) noexcept -> void* {
        if (hint < 0x10000u)
            return nullptr;
        void* mapped = mmap(reinterpret_cast<void*>(static_cast<std::uintptr_t>(hint)),
                            alloc_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS,
                            -1,
                            0);
        if (mapped == MAP_FAILED)
            return nullptr;
        const auto mapped_addr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(mapped));
        // Reserve room for both trampoline and near relay inside the same page.
        if (mapped_addr <= std::numeric_limits<uint64_t>::max() - alloc_size &&
            is_within_rel32(target_addr, mapped_addr) &&
            is_within_rel32(target_addr, mapped_addr + alloc_size - 1u)) {
            return mapped;
        }
        (void)munmap(mapped, alloc_size);
        return nullptr;
    };

    if (const auto gap = find_near_rip_gap(maps, target_addr, alloc_size, page_size)) {
        if (void* mapped = try_hint(*gap))
            return mapped;
    }

    static constexpr uint64_t probe_deltas[] = {
        0x10000ULL,
        0x40000ULL,
        0x100000ULL,
        0x400000ULL,
        0x1000000ULL,
        0x4000000ULL,
        0x10000000ULL,
        0x20000000ULL,
        0x40000000ULL,
        0x60000000ULL,
    };

    for (const uint64_t delta : probe_deltas) {
        if (target_addr <= std::numeric_limits<uint64_t>::max() - delta) {
            const uint64_t above = align_up_u64(target_addr + delta, page_size);
            if (void* mapped = try_hint(above))
                return mapped;
        }
        if (target_addr > delta + 0x10000ULL) {
            const uint64_t below = align_down_u64(target_addr - delta, page_size);
            if (void* mapped = try_hint(below))
                return mapped;
        }
    }

    return nullptr;
}

int query_original_prot(const std::vector<ProcMapEntry>& maps, uint64_t target_addr) noexcept
{
    for (const auto& entry : maps) {
        if (entry.contains(target_addr, 1u)) {
            int prot = PROT_NONE;
            if (entry.readable)
                prot |= PROT_READ;
            if (entry.writable)
                prot |= PROT_WRITE;
            if (entry.executable)
                prot |= PROT_EXEC;
            return (prot != PROT_NONE) ? prot : (PROT_READ | PROT_EXEC);
        }
    }
    return PROT_READ | PROT_EXEC;
}

#endif // VISE_LINUX_INLINE_HOOK_X64

} // namespace

bool encode_rel32_jmp(uint64_t source_addr,
                      uint64_t target_addr,
                      std::array<uint8_t, 5>& out) noexcept
{
    if (source_addr > std::numeric_limits<uint64_t>::max() - 5u)
        return false;

    const uint64_t next_rip = source_addr + 5u;
    int64_t delta = 0;
    if (target_addr >= next_rip) {
        const uint64_t diff = target_addr - next_rip;
        if (diff > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
            return false;
        delta = static_cast<int64_t>(diff);
    } else {
        const uint64_t diff = next_rip - target_addr;
        constexpr uint64_t max_neg =
            static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1ULL;
        if (diff > max_neg)
            return false;
        delta = -static_cast<int64_t>(diff);
    }

    const auto rel32 = static_cast<int32_t>(delta);
    out[0] = 0xE9u;
    std::memcpy(out.data() + 1u, &rel32, sizeof(rel32));
    return true;
}

void encode_abs_jmp64(uint64_t target_addr, std::array<uint8_t, 14>& out) noexcept
{
    // FF 25 00 00 00 00 <u64> : jmp qword ptr [rip + 0]
    out[0] = 0xFFu;
    out[1] = 0x25u;
    out[2] = 0x00u;
    out[3] = 0x00u;
    out[4] = 0x00u;
    out[5] = 0x00u;
    std::memcpy(out.data() + 6u, &target_addr, sizeof(target_addr));
}

std::optional<uint64_t> find_near_rip_gap(const std::vector<ProcMapEntry>& maps,
                                          uint64_t target_addr,
                                          uint64_t alloc_size,
                                          uint64_t page_size,
                                          uint64_t max_distance) noexcept
{
    if (alloc_size == 0u || page_size == 0u || max_distance == 0u)
        return std::nullopt;

    const uint64_t aligned_size = align_up_u64(alloc_size, page_size);
    if (aligned_size == std::numeric_limits<uint64_t>::max())
        return std::nullopt;

    constexpr uint64_t min_valid_addr = 0x10000ULL;
    const uint64_t lo_raw =
        (target_addr > min_valid_addr && (target_addr - min_valid_addr) > max_distance)
            ? (target_addr - max_distance)
            : min_valid_addr;
    const uint64_t lo_bound = align_up_u64(lo_raw, page_size);

    const uint64_t hi_raw = (target_addr <= std::numeric_limits<uint64_t>::max() - max_distance)
                                ? (target_addr + max_distance)
                                : std::numeric_limits<uint64_t>::max();
    const uint64_t hi_bound = align_down_u64(hi_raw, page_size);

    if (lo_bound == std::numeric_limits<uint64_t>::max() ||
        hi_bound <= lo_bound || (hi_bound - lo_bound) < aligned_size) {
        return std::nullopt;
    }

    try {
        std::vector<std::pair<uint64_t, uint64_t>> occupied;
        occupied.reserve(maps.size());
        for (const auto& entry : maps) {
            if (entry.end <= entry.start)
                continue;
            if (entry.end <= lo_bound || entry.start >= hi_bound)
                continue;
            const uint64_t clamped_start = std::max(entry.start, lo_bound);
            const uint64_t clamped_end = std::min(entry.end, hi_bound);
            if (clamped_end > clamped_start)
                occupied.emplace_back(clamped_start, clamped_end);
        }

        std::sort(occupied.begin(), occupied.end());

        // Merge overlapping or adjacent intervals.
        std::vector<std::pair<uint64_t, uint64_t>> merged;
        merged.reserve(occupied.size());
        for (const auto& iv : occupied) {
            if (merged.empty() || iv.first > merged.back().second) {
                merged.push_back(iv);
            } else {
                merged.back().second = std::max(merged.back().second, iv.second);
            }
        }

        std::optional<uint64_t> best_candidate;
        uint64_t best_distance = std::numeric_limits<uint64_t>::max();

        auto consider_gap = [&](uint64_t gap_start, uint64_t gap_end) noexcept {
            const uint64_t aligned_start = align_up_u64(gap_start, page_size);
            const uint64_t aligned_end = align_down_u64(gap_end, page_size);
            if (aligned_start == std::numeric_limits<uint64_t>::max() ||
                aligned_end <= aligned_start || (aligned_end - aligned_start) < aligned_size) {
                return;
            }

            const uint64_t max_start = aligned_end - aligned_size;
            uint64_t candidate = aligned_start;
            if (target_addr >= aligned_start && target_addr <= max_start) {
                candidate = align_down_u64(target_addr, page_size);
                if (candidate < aligned_start)
                    candidate = aligned_start;
            } else if (target_addr > max_start) {
                candidate = max_start;
            }

            const uint64_t dist = abs_diff_u64(candidate, target_addr);
            if (dist < best_distance) {
                best_distance = dist;
                best_candidate = candidate;
            }
        };

        uint64_t cursor = lo_bound;
        for (const auto& iv : merged) {
            if (iv.first > cursor)
                consider_gap(cursor, iv.first);
            if (iv.second > cursor)
                cursor = iv.second;
        }
        if (hi_bound > cursor)
            consider_gap(cursor, hi_bound);

        return best_candidate;
    } catch (...) {
        return std::nullopt;
    }
}

LinuxInlineHook::~LinuxInlineHook() noexcept
{
    (void)uninstall();
}

LinuxInlineHook::LinuxInlineHook(LinuxInlineHook&& other) noexcept
    : target_(other.target_),
      trampoline_(other.trampoline_),
      trampoline_map_size_(other.trampoline_map_size_),
      original_bytes_(other.original_bytes_),
      patch_len_(other.patch_len_),
      original_page_prots_(other.original_page_prots_),
      protected_page_count_(other.protected_page_count_),
      used_near_relay_(other.used_near_relay_),
      installed_(other.installed_)
{
    other.target_ = nullptr;
    other.trampoline_ = nullptr;
    other.trampoline_map_size_ = 0u;
    other.original_bytes_.fill(0);
    other.patch_len_ = 0u;
    other.original_page_prots_.fill(0);
    other.protected_page_count_ = 0u;
    other.used_near_relay_ = false;
    other.installed_ = false;
}

LinuxInlineHook& LinuxInlineHook::operator=(LinuxInlineHook&& other) noexcept
{
    if (this != &other) {
        (void)uninstall();
        target_ = other.target_;
        trampoline_ = other.trampoline_;
        trampoline_map_size_ = other.trampoline_map_size_;
        original_bytes_ = other.original_bytes_;
        patch_len_ = other.patch_len_;
        original_page_prots_ = other.original_page_prots_;
        protected_page_count_ = other.protected_page_count_;
        used_near_relay_ = other.used_near_relay_;
        installed_ = other.installed_;

        other.target_ = nullptr;
        other.trampoline_ = nullptr;
        other.trampoline_map_size_ = 0u;
        other.original_bytes_.fill(0);
        other.patch_len_ = 0u;
        other.original_page_prots_.fill(0);
        other.protected_page_count_ = 0u;
        other.used_near_relay_ = false;
        other.installed_ = false;
    }
    return *this;
}

bool LinuxInlineHook::install(void* target,
                              void* detour,
                              std::span<const uint8_t> expected_prologue,
                              std::size_t patch_len,
                              std::string* out_error,
                              std::atomic<void*>* out_trampoline)
{
    if (out_error != nullptr)
        out_error->clear();

    if (installed_) {
        set_error(out_error, "linux inline hook is already installed");
        return false;
    }

    if (target == nullptr) {
        set_error(out_error, "linux inline hook target must not be null");
        return false;
    }

    if (detour == nullptr) {
        set_error(out_error, "linux inline hook detour must not be null");
        return false;
    }

    if (patch_len < min_patch_len || patch_len > max_patch_len) {
        set_error(out_error, "linux inline hook patch_len must be between 5 and 64 bytes");
        return false;
    }

    if (expected_prologue.empty() || expected_prologue.size() != patch_len) {
        set_error(out_error, "linux inline hook expected_prologue size must equal patch_len");
        return false;
    }

    const auto target_addr_check =
        static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(target));
    const auto detour_addr_check =
        static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(detour));
    if (target_addr_check > std::numeric_limits<uint64_t>::max() - patch_len) {
        set_error(out_error, "linux inline hook target address range overflows 64-bit space");
        return false;
    }
    if (detour_addr_check >= target_addr_check &&
        detour_addr_check < target_addr_check + patch_len) {
        set_error(out_error, "linux inline hook detour must not overlap target prologue");
        return false;
    }

#if VISE_LINUX_INLINE_HOOK_X64
    const auto* target_bytes = static_cast<const uint8_t*>(target);
    if (std::memcmp(target_bytes, expected_prologue.data(), patch_len) != 0) {
        set_error(out_error, "linux inline hook target prologue does not match expected bytes");
        return false;
    }

    const std::size_t page_size = query_page_size();
    if (page_size < max_patch_len + abs_jmp_len) {
        set_error(out_error, "linux inline hook page size too small for trampoline");
        return false;
    }
    const auto target_addr = target_addr_check;
    const auto detour_addr = detour_addr_check;

    std::vector<ProcMapEntry> maps;
    {
        std::string maps_text;
        if (read_proc_self_maps(maps_text))
            maps = parse_proc_maps(maps_text);
    }

    void* tramp = mmap_near_rip(target_addr, page_size, page_size, maps);
    bool near_relay = (tramp != nullptr);

    if (tramp == nullptr) {
        if (patch_len < abs_jmp_len) {
            set_error(out_error,
                      "failed to mmap near-RIP trampoline within +/-2 GiB for patch_len < 14");
            return false;
        }
        tramp = mmap(nullptr,
                     page_size,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS,
                     -1,
                     0);
        if (tramp == MAP_FAILED) {
            set_error(out_error, "mmap failed for linux inline hook trampoline");
            return false;
        }
    }

    auto* tramp_bytes = static_cast<uint8_t*>(tramp);
    std::memset(tramp_bytes, 0xCC, page_size);
    std::memcpy(tramp_bytes, target_bytes, patch_len);

    std::array<uint8_t, 14> resume_jmp{};
    encode_abs_jmp64(target_addr + patch_len, resume_jmp);
    std::memcpy(tramp_bytes + patch_len, resume_jmp.data(), resume_jmp.size());

    std::array<uint8_t, max_patch_len> patch_bytes{};
    patch_bytes.fill(0x90u);

    if (near_relay) {
        const std::size_t relay_offset =
            static_cast<std::size_t>(align_up_u64(patch_len + resume_jmp.size(), 16u));
        std::array<uint8_t, 14> detour_jmp{};
        if (relay_offset > page_size || detour_jmp.size() > page_size - relay_offset) {
            (void)munmap(tramp, page_size);
            set_error(out_error, "linux inline hook near-RIP relay exceeds trampoline page");
            return false;
        }
        encode_abs_jmp64(detour_addr, detour_jmp);
        std::memcpy(tramp_bytes + relay_offset, detour_jmp.data(), detour_jmp.size());

        const uint64_t relay_addr =
            static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(tramp_bytes + relay_offset));
        std::array<uint8_t, 5> rel_jmp{};
        if (!encode_rel32_jmp(target_addr, relay_addr, rel_jmp)) {
            if (patch_len < abs_jmp_len) {
                (void)munmap(tramp, page_size);
                set_error(out_error, "near-RIP relay exceeded signed 32-bit displacement");
                return false;
            }
            near_relay = false;
            std::memcpy(patch_bytes.data(), detour_jmp.data(), detour_jmp.size());
        } else {
            std::memcpy(patch_bytes.data(), rel_jmp.data(), rel_jmp.size());
        }
    } else {
        std::array<uint8_t, 14> detour_jmp{};
        encode_abs_jmp64(detour_addr, detour_jmp);
        std::memcpy(patch_bytes.data(), detour_jmp.data(), detour_jmp.size());
    }

    if (mprotect(tramp, page_size, PROT_READ | PROT_EXEC) != 0) {
        (void)munmap(tramp, page_size);
        set_error(out_error, "mprotect(PROT_READ|PROT_EXEC) failed for trampoline");
        return false;
    }
    __builtin___clear_cache(reinterpret_cast<char*>(tramp_bytes),
                            reinterpret_cast<char*>(tramp_bytes + page_size));

    if (out_trampoline != nullptr)
        out_trampoline->store(tramp, std::memory_order_release);

    const uint64_t target_page_start = align_down_u64(target_addr, page_size);
    const uint64_t target_page_end = align_up_u64(target_addr + patch_len, page_size);
    const bool valid_page_span =
        target_page_end > target_page_start &&
        target_page_end != std::numeric_limits<uint64_t>::max() &&
        ((target_page_end - target_page_start) % page_size) == 0u;
    const auto target_protect_len =
        valid_page_span ? static_cast<std::size_t>(target_page_end - target_page_start) : 0u;
    const std::size_t page_count = target_protect_len / page_size;
    if (!valid_page_span || page_count == 0u || page_count > original_page_prots_.size()) {
        if (out_trampoline != nullptr)
            out_trampoline->store(nullptr, std::memory_order_release);
        (void)munmap(tramp, page_size);
        set_error(out_error, "linux inline hook target patch spans unsupported page count");
        return false;
    }

    std::array<int, 2> page_prots{};
    for (std::size_t i = 0u; i < page_count; ++i) {
        const uint64_t page_addr = target_page_start + static_cast<uint64_t>(i) * page_size;
        page_prots[i] = query_original_prot(maps, page_addr);
    }

    void* target_page_ptr =
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(target_page_start));

    // Prefer RWX briefly so sibling threads executing nearby code on the same page
    // do not fault during memcpy; fall back to strict W^X (RW -> memcpy -> RX) on
    // hardened/SELinux kernels that deny PROT_WRITE | PROT_EXEC transitions.
    if (mprotect(target_page_ptr, target_protect_len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0 &&
        mprotect(target_page_ptr, target_protect_len, PROT_READ | PROT_WRITE) != 0) {
        if (out_trampoline != nullptr)
            out_trampoline->store(nullptr, std::memory_order_release);
        (void)munmap(tramp, page_size);
        set_error(out_error, "mprotect(RWX/RW) failed for inline hook target");
        return false;
    }

    original_bytes_.fill(0);
    std::memcpy(original_bytes_.data(), target_bytes, patch_len);
    std::memcpy(target, patch_bytes.data(), patch_len);

    for (std::size_t i = 0u; i < page_count; ++i) {
        const uint64_t page_addr = target_page_start + static_cast<uint64_t>(i) * page_size;
        void* page_ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(page_addr));
        (void)mprotect(page_ptr, page_size, page_prots[i]);
    }
    __builtin___clear_cache(static_cast<char*>(target),
                            static_cast<char*>(target) + patch_len);

    target_ = target;
    trampoline_ = tramp;
    trampoline_map_size_ = page_size;
    patch_len_ = patch_len;
    original_page_prots_ = page_prots;
    protected_page_count_ = page_count;
    used_near_relay_ = near_relay;
    installed_ = true;
    return true;
#else
    (void)out_trampoline;
    set_error(out_error, "linux inline hook is only supported on Linux x86_64");
    return false;
#endif
}

bool LinuxInlineHook::uninstall() noexcept
{
    if (!installed_ || target_ == nullptr || patch_len_ == 0u)
        return false;

#if VISE_LINUX_INLINE_HOOK_X64
    const std::size_t page_size = query_page_size();
    const auto target_addr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(target_));
    if (target_addr > std::numeric_limits<uint64_t>::max() - patch_len_)
        return false;
    const uint64_t target_page_start = align_down_u64(target_addr, page_size);
    const uint64_t target_page_end = align_up_u64(target_addr + patch_len_, page_size);
    if (target_page_end <= target_page_start ||
        target_page_end == std::numeric_limits<uint64_t>::max() ||
        ((target_page_end - target_page_start) % page_size) != 0u) {
        return false;
    }
    const auto target_protect_len = static_cast<std::size_t>(target_page_end - target_page_start);
    const std::size_t page_count = target_protect_len / page_size;
    void* target_page_ptr =
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(target_page_start));

    if (mprotect(target_page_ptr, target_protect_len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0 &&
        mprotect(target_page_ptr, target_protect_len, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }

    std::memcpy(target_, original_bytes_.data(), patch_len_);
    for (std::size_t i = 0u; i < page_count; ++i) {
        const uint64_t page_addr = target_page_start + static_cast<uint64_t>(i) * page_size;
        void* page_ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(page_addr));
        const int restore_prot =
            (i < protected_page_count_ && original_page_prots_[i] != 0)
                ? original_page_prots_[i]
                : (PROT_READ | PROT_EXEC);
        (void)mprotect(page_ptr, page_size, restore_prot);
    }
    __builtin___clear_cache(static_cast<char*>(target_),
                            static_cast<char*>(target_) + patch_len_);

    if (trampoline_ != nullptr && trampoline_map_size_ > 0u)
        (void)munmap(trampoline_, trampoline_map_size_);

    target_ = nullptr;
    trampoline_ = nullptr;
    trampoline_map_size_ = 0u;
    original_bytes_.fill(0);
    patch_len_ = 0u;
    original_page_prots_.fill(0);
    protected_page_count_ = 0u;
    used_near_relay_ = false;
    installed_ = false;
    return true;
#else
    return false;
#endif
}

void* LinuxInlineHook::trampoline() const noexcept
{
    return trampoline_;
}

bool LinuxInlineHook::installed() const noexcept
{
    return installed_;
}

bool LinuxInlineHook::used_near_relay() const noexcept
{
    return used_near_relay_;
}

} // namespace vise::linux_preload
