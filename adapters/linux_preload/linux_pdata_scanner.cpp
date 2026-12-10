#include "linux_pdata_scanner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace vise::linux_preload {
namespace {

constexpr std::size_t dos_header_size = 64u;
constexpr std::size_t dos_lfanew_offset = 60u;

constexpr std::size_t nt_signature_size = 4u;
constexpr std::size_t coff_header_size = 20u;
constexpr std::size_t coff_size_of_opt_offset = 16u;

constexpr std::size_t opt64_magic_offset = 0u;
constexpr std::size_t opt64_size_of_image_offset = 56u;
constexpr std::size_t opt64_num_rva_sizes_offset = 108u;
constexpr std::size_t opt64_data_dir_offset = 112u;
constexpr std::size_t data_dir_entry_size = 8u;
constexpr std::size_t min_opt64_size_for_exception =
    opt64_data_dir_offset + (pe_directory_entry_exception + 1u) * data_dir_entry_size;

template <typename T>
T read_le(const uint8_t* ptr) noexcept
{
    T value{};
    std::memcpy(&value, ptr, sizeof(T));
    return value;
}

} // namespace

std::optional<PdataDirectoryInfo> parse_pe64_pdata_directory(
    std::span<const uint8_t> image_bytes) noexcept
{
    if (image_bytes.size() < dos_header_size)
        return std::nullopt;

    const uint8_t* base = image_bytes.data();
    const uint16_t e_magic = read_le<uint16_t>(base);
    if (e_magic != pe_dos_signature)
        return std::nullopt;

    const int32_t e_lfanew = read_le<int32_t>(base + dos_lfanew_offset);
    if (e_lfanew < static_cast<int32_t>(dos_header_size))
        return std::nullopt;

    const auto nt_off = static_cast<std::size_t>(e_lfanew);
    const std::size_t min_nt_bytes =
        nt_signature_size + coff_header_size + min_opt64_size_for_exception;
    if (nt_off > image_bytes.size() || (image_bytes.size() - nt_off) < min_nt_bytes)
        return std::nullopt;

    const uint8_t* nt = base + nt_off;
    if (read_le<uint32_t>(nt) != pe_nt_signature)
        return std::nullopt;

    const uint8_t* coff = nt + nt_signature_size;
    const uint16_t size_of_opt = read_le<uint16_t>(coff + coff_size_of_opt_offset);
    const std::size_t opt_off = nt_off + nt_signature_size + coff_header_size;
    if (size_of_opt < min_opt64_size_for_exception ||
        (image_bytes.size() - opt_off) < size_of_opt) {
        return std::nullopt;
    }

    const uint8_t* opt = coff + coff_header_size;
    if (read_le<uint16_t>(opt + opt64_magic_offset) != pe_optional_hdr64_magic)
        return std::nullopt;

    const uint32_t image_size = read_le<uint32_t>(opt + opt64_size_of_image_offset);
    const uint32_t num_rva_sizes = read_le<uint32_t>(opt + opt64_num_rva_sizes_offset);
    if (image_size == 0u || num_rva_sizes <= pe_directory_entry_exception)
        return std::nullopt;

    const uint8_t* exc_entry =
        opt + opt64_data_dir_offset + pe_directory_entry_exception * data_dir_entry_size;
    const uint32_t exc_rva = read_le<uint32_t>(exc_entry);
    const uint32_t exc_size = read_le<uint32_t>(exc_entry + 4u);

    const std::size_t headers_end = opt_off + size_of_opt;
    if (exc_rva == 0u || exc_rva < headers_end || exc_size < sizeof(PeRuntimeFunction))
        return std::nullopt;
    if (exc_rva >= image_size || exc_size > (image_size - exc_rva))
        return std::nullopt;

    return PdataDirectoryInfo{exc_rva, exc_size, image_size};
}

bool extract_gta6_native_hash_from_stub(const uint8_t* entry,
                                        const uint8_t* image_begin,
                                        const uint8_t* image_end,
                                        uint64_t expected_hash,
                                        uint64_t& out_hash,
                                        const uint8_t* function_end) noexcept
{
    if (!entry || !image_begin || !image_end || image_end <= image_begin ||
        entry < image_begin || entry >= image_end) {
        return false;
    }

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
    const auto entry_offset = static_cast<int64_t>(entry - image_begin);
    const auto image_len = static_cast<int64_t>(image_end - image_begin);
    int64_t target_offset = -1;
    bool found_jmp = false;

    for (std::size_t i = cmp_pos; i < cmp_pos + 12u && i + 2u <= jmp_limit; ++i) {
        if (entry[i] == 0x78u) {
            const auto rel8 = static_cast<int8_t>(entry[i + 1u]);
            target_offset = entry_offset + static_cast<int64_t>(i + 2u) +
                            static_cast<int64_t>(rel8);
            found_jmp = true;
            break;
        }
        if (i + 6u <= jmp_limit && entry[i] == 0x0Fu && entry[i + 1u] == 0x88u) {
            const int32_t rel32 = read_le<int32_t>(entry + i + 2u);
            target_offset = entry_offset + static_cast<int64_t>(i + 6u) +
                            static_cast<int64_t>(rel32);
            found_jmp = true;
            break;
        }
    }
    if (!found_jmp || target_offset < 0 || target_offset >= image_len)
        return false;

    const auto hash_block_avail =
        std::min<std::size_t>(static_cast<std::size_t>(image_len - target_offset), 24u);
    if (hash_block_avail < 10u)
        return false;

    const uint8_t* hash_block = image_begin + static_cast<std::size_t>(target_offset);

    // Match `mov r64, imm64` (48 B8..BF <u64> or 49 B8..BF <u64>).
    for (std::size_t i = 0u; i + 10u <= hash_block_avail; ++i) {
        if ((hash_block[i] == 0x48u || hash_block[i] == 0x49u) &&
            hash_block[i + 1u] >= 0xB8u && hash_block[i + 1u] <= 0xBFu) {
            const uint64_t imm = read_le<uint64_t>(hash_block + i + 2u);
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

bool extract_gta6_native_hash_from_stub(std::span<const uint8_t> image_bytes,
                                        uint32_t entry_rva,
                                        uint64_t expected_hash,
                                        uint64_t& out_hash) noexcept
{
    if (image_bytes.empty() || entry_rva >= image_bytes.size())
        return false;

    const uint8_t* begin = image_bytes.data();
    const uint8_t* end = begin + image_bytes.size();
    return extract_gta6_native_hash_from_stub(
        begin + entry_rva, begin, end, expected_hash, out_hash);
}

std::vector<DiscoveredNative> scan_pdata_natives(std::span<const uint8_t> image_bytes)
{
    std::vector<DiscoveredNative> discovered;
    const auto dir = parse_pe64_pdata_directory(image_bytes);
    if (!dir.has_value())
        return discovered;

    const std::size_t effective_size =
        std::min<std::size_t>(image_bytes.size(), static_cast<std::size_t>(dir->image_size));
    if (dir->exception_rva >= effective_size ||
        dir->exception_size > (effective_size - dir->exception_rva)) {
        return discovered;
    }

    const uint8_t* begin = image_bytes.data();
    const uint8_t* end = begin + effective_size;
    const uint8_t* table = begin + dir->exception_rva;
    const std::size_t entry_count =
        static_cast<std::size_t>(dir->exception_size) / sizeof(PeRuntimeFunction);

    for (std::size_t idx = 0u; idx < entry_count; ++idx) {
        PeRuntimeFunction rf{};
        std::memcpy(&rf, table + idx * sizeof(PeRuntimeFunction), sizeof(rf));
        if (rf.begin_address == 0u || rf.begin_address >= effective_size ||
            rf.end_address <= rf.begin_address)
            continue;
        if (rf.end_address != 0u && rf.end_address <= rf.begin_address)
            continue;

        const uint8_t* function_end =
            rf.end_address < effective_size ? begin + rf.end_address : end;
        uint64_t hash = 0u;
        if (extract_gta6_native_hash_from_stub(
                begin + rf.begin_address, begin, end, 0u, hash, function_end)) {
            discovered.push_back(DiscoveredNative{hash, rf.begin_address});
        }
    }

    return discovered;
}

} // namespace vise::linux_preload
