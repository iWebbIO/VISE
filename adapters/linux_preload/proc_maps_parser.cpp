#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "proc_maps_parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>

#if defined(__linux__)
#  include <vise/fault_guard.hpp>
#  include <cerrno>
#  include <sys/uio.h>
#  include <unistd.h>
#endif

namespace vise::linux_preload {
namespace {

constexpr std::size_t pe_header_scan_bytes = 4096u;
constexpr std::size_t max_proc_maps_bytes = 64u * 1024u * 1024u;

int hex_digit_value(char ch) noexcept
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F')
        return 10 + (ch - 'A');
    return -1;
}

bool parse_hex_u64(std::string_view token, uint64_t& out) noexcept
{
    if (token.empty() || token.size() > 16u)
        return false;
    uint64_t value = 0u;
    for (char ch : token) {
        const int digit = hex_digit_value(ch);
        if (digit < 0)
            return false;
        value = (value << 4u) | static_cast<uint64_t>(digit);
    }
    out = value;
    return true;
}

bool parse_hex_u32(std::string_view token, uint32_t& out) noexcept
{
    if (token.empty() || token.size() > 8u)
        return false;
    uint64_t value = 0u;
    if (!parse_hex_u64(token, value) || value > std::numeric_limits<uint32_t>::max())
        return false;
    out = static_cast<uint32_t>(value);
    return true;
}

bool parse_dec_u64(std::string_view token, uint64_t& out) noexcept
{
    if (token.empty())
        return false;
    uint64_t value = 0u;
    for (char ch : token) {
        if (ch < '0' || ch > '9')
            return false;
        const auto digit = static_cast<uint64_t>(ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u)
            return false;
        value = value * 10u + digit;
    }
    out = value;
    return true;
}

bool is_space_or_tab(char ch) noexcept
{
    return ch == ' ' || ch == '\t';
}

std::string_view consume_token(std::string_view& rest) noexcept
{
    while (!rest.empty() && is_space_or_tab(rest.front()))
        rest.remove_prefix(1u);
    std::size_t len = 0u;
    while (len < rest.size() && !is_space_or_tab(rest[len]))
        ++len;
    const std::string_view token = rest.substr(0u, len);
    rest.remove_prefix(len);
    return token;
}

bool is_kernel_special_mapping(std::string_view pathname) noexcept
{
    return pathname == "[vvar]" ||
           pathname == "[vvar_vclock]" ||
           pathname == "[vdso]" ||
           pathname == "[vsyscall]" ||
           pathname == "[uprobes]" ||
           pathname == "[vectors]" ||
           pathname == "[stack]" ||
           pathname.starts_with("[stack:");
}

bool verify_script_tick_region(const std::vector<ProcMapEntry>& maps,
                               uint64_t image_base,
                               const vise::core::Profile& profile,
                               MemoryReaderFn reader,
                               void* reader_user) noexcept
{
    if (!profile.script_tick.has_value())
        return true;

    const auto& hook = *profile.script_tick;
    if (hook.rva == 0u || hook.prologue.empty())
        return true;
    if (hook.rva >= profile.pe_image_size ||
        hook.prologue.size() > static_cast<std::size_t>(profile.pe_image_size - hook.rva)) {
        return false;
    }
    if (image_base > std::numeric_limits<uint64_t>::max() - hook.rva)
        return false;

    const uint64_t target_addr = image_base + hook.rva;
    const uint64_t probe_len = static_cast<uint64_t>(hook.prologue.size());
    if (!is_range_executable(maps, target_addr, probe_len))
        return false;

    if (hook.prologue.size() > 64u)
        return false;

    std::array<std::byte, 64> actual{};
    if (!reader(target_addr, actual.data(), hook.prologue.size(), reader_user))
        return false;

    return std::memcmp(actual.data(), hook.prologue.data(), hook.prologue.size()) == 0;
}

#if defined(__linux__)
bool linux_safe_read_memory(uint64_t address,
                            std::byte* out,
                            std::size_t length,
                            void* user) noexcept
{
    (void)user;
    if (!out || length == 0u || address == 0u ||
        length > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()) ||
        address > std::numeric_limits<uint64_t>::max() - length) {
        return false;
    }

    struct iovec local_iov{};
    local_iov.iov_base = out;
    local_iov.iov_len = length;

    struct iovec remote_iov{};
    remote_iov.iov_base = reinterpret_cast<void*>(static_cast<std::uintptr_t>(address));
    remote_iov.iov_len = length;

    ssize_t bytes_read = -1;
    do {
        errno = 0;
        bytes_read = process_vm_readv(getpid(), &local_iov, 1, &remote_iov, 1, 0);
    } while (bytes_read < 0 && errno == EINTR);
    if (bytes_read == static_cast<ssize_t>(length))
        return true;

    // Flatpak, Steam pressure-vessel, and Docker seccomp profiles often deny
    // process_vm_readv with EPERM or ENOSYS; keep EFAULT/short reads as false.
    if (bytes_read != -1 || (errno != EPERM && errno != ENOSYS))
        return false;

    struct GuardedCopyCtx {
        uint64_t src;
        std::byte* dst;
        std::size_t len;
    } ctx{address, out, length};

    const auto report = vise::core::invoke_guarded(
        [](void* raw) {
            const auto& c = *static_cast<const GuardedCopyCtx*>(raw);
            std::memcpy(c.dst,
                        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(c.src)),
                        c.len);
        },
        &ctx);
    return !report.faulted;
}
#endif

} // namespace

std::optional<ProcMapEntry> parse_proc_maps_line(std::string_view line)
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.remove_suffix(1u);
    if (line.empty() || line.find('\0') != std::string_view::npos)
        return std::nullopt;

    std::string_view rest = line;
    const std::string_view range_tok = consume_token(rest);
    const std::string_view perms_tok = consume_token(rest);
    const std::string_view offset_tok = consume_token(rest);
    const std::string_view dev_tok = consume_token(rest);
    const std::string_view inode_tok = consume_token(rest);

    if (range_tok.empty() || perms_tok.size() != 4u || offset_tok.empty() ||
        dev_tok.empty() || inode_tok.empty()) {
        return std::nullopt;
    }

    const std::size_t dash_pos = range_tok.find('-');
    if (dash_pos == std::string_view::npos || dash_pos == 0u ||
        dash_pos + 1u >= range_tok.size()) {
        return std::nullopt;
    }

    ProcMapEntry entry{};
    if (!parse_hex_u64(range_tok.substr(0u, dash_pos), entry.start) ||
        !parse_hex_u64(range_tok.substr(dash_pos + 1u), entry.end)) {
        return std::nullopt;
    }
    if (entry.end <= entry.start)
        return std::nullopt;

    if (perms_tok[0] == 'r') {
        entry.readable = true;
    } else if (perms_tok[0] != '-') {
        return std::nullopt;
    }

    if (perms_tok[1] == 'w') {
        entry.writable = true;
    } else if (perms_tok[1] != '-') {
        return std::nullopt;
    }

    if (perms_tok[2] == 'x') {
        entry.executable = true;
    } else if (perms_tok[2] != '-') {
        return std::nullopt;
    }

    if (perms_tok[3] == 'p') {
        entry.is_private = true;
    } else if (perms_tok[3] == 's') {
        entry.is_private = false;
    } else {
        return std::nullopt;
    }

    if (!parse_hex_u64(offset_tok, entry.offset))
        return std::nullopt;

    const std::size_t colon_pos = dev_tok.find(':');
    if (colon_pos == std::string_view::npos || colon_pos == 0u ||
        colon_pos + 1u >= dev_tok.size()) {
        return std::nullopt;
    }
    if (!parse_hex_u32(dev_tok.substr(0u, colon_pos), entry.dev_major) ||
        !parse_hex_u32(dev_tok.substr(colon_pos + 1u), entry.dev_minor)) {
        return std::nullopt;
    }

    if (!parse_dec_u64(inode_tok, entry.inode))
        return std::nullopt;

    while (!rest.empty() && is_space_or_tab(rest.front()))
        rest.remove_prefix(1u);
    if (!rest.empty())
        entry.pathname.assign(rest.data(), rest.size());

    return entry;
}

std::vector<ProcMapEntry> parse_proc_maps(std::string_view maps_text)
{
    std::vector<ProcMapEntry> entries;
    std::size_t pos = 0u;
    while (pos < maps_text.size()) {
        std::size_t eol = maps_text.find('\n', pos);
        if (eol == std::string_view::npos)
            eol = maps_text.size();
        const std::string_view line = maps_text.substr(pos, eol - pos);
        if (auto parsed = parse_proc_maps_line(line))
            entries.push_back(std::move(*parsed));
        pos = (eol < maps_text.size()) ? (eol + 1u) : maps_text.size();
    }
    return entries;
}

bool is_range_executable(const std::vector<ProcMapEntry>& maps,
                         uint64_t address,
                         uint64_t length) noexcept
{
    if (length == 0u || address > std::numeric_limits<uint64_t>::max() - length)
        return false;

    const uint64_t target_end = address + length;
    uint64_t covered = address;

    // Repeatedly advance `covered` across contiguous readable+executable regions
    // (handles both single-VMA ranges and ranges straddling adjacent r-xp VMAs).
    for (std::size_t pass = 0u; pass < maps.size() && covered < target_end; ++pass) {
        bool advanced = false;
        for (const auto& entry : maps) {
            if (!entry.readable || !entry.executable || entry.end <= entry.start)
                continue;
            if (entry.start <= covered && entry.end > covered) {
                covered = entry.end;
                advanced = true;
                if (covered >= target_end)
                    return true;
            }
        }
        if (!advanced)
            break;
    }

    return covered >= target_end;
}

bool has_executable_mapping_in_range(const std::vector<ProcMapEntry>& maps,
                                     uint64_t image_base,
                                     uint64_t image_size) noexcept
{
    if (image_size == 0u || image_base > std::numeric_limits<uint64_t>::max() - image_size)
        return false;

    const uint64_t image_end = image_base + image_size;
    for (const auto& entry : maps) {
        if (!entry.readable || !entry.executable || entry.end <= entry.start)
            continue;
        if (entry.start < image_end && entry.end > image_base)
            return true;
    }
    return false;
}

std::optional<vise::core::MappedImageMatch> find_mapped_pe_in_maps(
    const std::vector<ProcMapEntry>& maps,
    const vise::core::Profile& profile,
    MemoryReaderFn reader,
    void* reader_user) noexcept
{
    if (!reader || profile.pe_image_size == 0u)
        return std::nullopt;

    std::array<std::byte, pe_header_scan_bytes> header_buffer{};

    for (const auto& entry : maps) {
        if (!entry.readable || entry.start == 0u || entry.size() < pe_header_scan_bytes)
            continue;
        if (is_kernel_special_mapping(entry.pathname))
            continue;

        // Fast check: reject pure data/heap buffers before copying headers if no
        // executable mapping exists anywhere inside [start, start + pe_image_size).
        if (!has_executable_mapping_in_range(maps, entry.start, profile.pe_image_size))
            continue;

        if (!reader(entry.start, header_buffer.data(), pe_header_scan_bytes, reader_user))
            continue;

        if (header_buffer[0] != std::byte{'M'} || header_buffer[1] != std::byte{'Z'})
            continue;

        const auto pe = vise::core::inspect_pe_header(
            std::span<const std::byte>(header_buffer.data(), header_buffer.size()));
        if (!pe.has_value())
            continue;

        if (pe->image_size != profile.pe_image_size ||
            pe->coff_timestamp != profile.coff_timestamp) {
            continue;
        }

        if (!verify_script_tick_region(maps, entry.start, profile, reader, reader_user))
            continue;

        return vise::core::MappedImageMatch{
            static_cast<std::uintptr_t>(entry.start),
            *pe,
        };
    }

    return std::nullopt;
}

bool read_proc_self_maps(std::string& out_text)
{
    out_text.clear();
#if defined(__linux__)
    std::ifstream stream("/proc/self/maps", std::ios::in | std::ios::binary);
    if (!stream.is_open())
        return false;

    std::array<char, 8192> buffer{};
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count > 0) {
            const auto chunk = static_cast<std::size_t>(count);
            if (chunk > max_proc_maps_bytes - out_text.size()) {
                out_text.clear();
                return false;
            }
            out_text.append(buffer.data(), chunk);
        }
    }
    return !stream.bad();
#else
    return false;
#endif
}

std::optional<vise::core::MappedImageMatch> find_live_mapped_pe_for_profile(
    const vise::core::Profile& profile) noexcept
{
#if defined(__linux__)
    try {
        std::string maps_text;
        if (!read_proc_self_maps(maps_text))
            return std::nullopt;
        const auto maps = parse_proc_maps(maps_text);
        return find_mapped_pe_in_maps(maps, profile, &linux_safe_read_memory, nullptr);
    } catch (...) {
        return std::nullopt;
    }
#else
    (void)profile;
    return std::nullopt;
#endif
}

} // namespace vise::linux_preload
