#include "linux_inline_hook.hpp"
#include "linux_pdata_scanner.hpp"
#include "proc_maps_parser.hpp"

#include <vise/profile.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__) && defined(__x86_64__)
#  define VISE_TEST_LINUX_X64 1
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <unistd.h>
#else
#  define VISE_TEST_LINUX_X64 0
#endif

namespace {

int g_failures = 0;

void expect(bool condition, const char* expr, int line)
{
    if (!condition) {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(expr) expect(static_cast<bool>(expr), #expr, __LINE__)

template <typename T>
void write_le(std::vector<uint8_t>& buf, std::size_t offset, T value)
{
    EXPECT(offset + sizeof(T) <= buf.size());
    if (offset + sizeof(T) <= buf.size())
        std::memcpy(buf.data() + offset, &value, sizeof(T));
}

std::vector<uint8_t> build_synthetic_pe64(uint32_t image_size,
                                          uint32_t coff_timestamp,
                                          uint32_t pdata_rva,
                                          uint32_t pdata_size)
{
    std::vector<uint8_t> img(image_size, 0u);

    // DOS header ("MZ", e_lfanew = 0x80)
    write_le<uint16_t>(img, 0u, vise::linux_preload::pe_dos_signature);
    write_le<int32_t>(img, 60u, 0x80);

    // NT64 header at 0x80
    constexpr std::size_t nt_off = 0x80u;
    write_le<uint32_t>(img, nt_off, vise::linux_preload::pe_nt_signature);

    // COFF FileHeader at nt_off + 4
    constexpr std::size_t coff_off = nt_off + 4u;
    write_le<uint16_t>(img, coff_off + 0u, 0x8664u); // AMD64
    write_le<uint16_t>(img, coff_off + 2u, 3u);      // NumberOfSections
    write_le<uint32_t>(img, coff_off + 4u, coff_timestamp);
    write_le<uint16_t>(img, coff_off + 16u, 240u);   // SizeOfOptionalHeader (PE32+)

    // OptionalHeader64 at coff_off + 20
    constexpr std::size_t opt_off = coff_off + 20u;
    write_le<uint16_t>(img, opt_off + 0u, vise::linux_preload::pe_optional_hdr64_magic);
    write_le<uint32_t>(img, opt_off + 56u, image_size);
    write_le<uint32_t>(img, opt_off + 108u, 16u); // NumberOfRvaAndSizes

    // IMAGE_DIRECTORY_ENTRY_EXCEPTION (index 3) at opt_off + 112 + 3 * 8
    constexpr std::size_t exc_off = opt_off + 112u + 3u * 8u;
    write_le<uint32_t>(img, exc_off + 0u, pdata_rva);
    write_le<uint32_t>(img, exc_off + 4u, pdata_size);

    return img;
}

struct SyntheticMemorySpace {
    struct Region {
        uint64_t base = 0u;
        const uint8_t* data = nullptr;
        std::size_t size = 0u;
    };

    std::vector<Region> regions;

    static bool read(uint64_t address,
                     std::byte* out,
                     std::size_t length,
                     void* user) noexcept
    {
        if (!out || !user || length == 0u)
            return false;
        const auto* space = static_cast<const SyntheticMemorySpace*>(user);
        for (const auto& region : space->regions) {
            if (address >= region.base &&
                address < region.base + region.size &&
                length <= (region.base + region.size) - address) {
                const auto offset = static_cast<std::size_t>(address - region.base);
                std::memcpy(out, region.data + offset, length);
                return true;
            }
        }
        return false;
    }
};

void test_proc_maps_parsing()
{
    constexpr std::string_view fixture =
        "00400000-00450000 r-xp 00000000 103:02 123456 /usr/local/bin/xmem\n"
        "00650000-00660000 rw-p 00050000 103:02 123456 /usr/local/bin/xmem\n"
        "01000000-01020000 rw-p 00000000 00:00 0 [heap]\n"
        "140000000-140001000 r--p 00000000 00:00 0\n"
        "140001000-145000000 r-xp 00001000 00:00 0\n"
        "145000000-14b06b000 rw-p 00000000 00:00 0\n"
        "7f8a12340000-7f8a12380000 r-xp 00000000 fe:01 987654 /mnt/games/Vice City Test/game_scarlett_master.exe (deleted)\n"
        "7f8a20000000-7f8a20010000 rw-s 00000000 00:01 42 /memfd:xmem_ring\n"
        "7ffd12340000-7ffd12361000 rw-p 00000000 00:00 0 [stack]\n"
        "\n"
        "not-a-valid-line\n"
        "2000-1000 r-xp 00000000 00:00 0 /bad/inverted\n"
        "1000-2000 rwxz 00000000 00:00 0 /bad/perms\n";

    const auto maps = vise::linux_preload::parse_proc_maps(fixture);
    EXPECT(maps.size() == 9u);

    // Entry 0: file-backed executable
    EXPECT(maps[0].start == 0x00400000ULL);
    EXPECT(maps[0].end == 0x00450000ULL);
    EXPECT(maps[0].readable && !maps[0].writable && maps[0].executable && maps[0].is_private);
    EXPECT(maps[0].dev_major == 0x103u && maps[0].dev_minor == 0x02u);
    EXPECT(maps[0].inode == 123456u);
    EXPECT(maps[0].pathname == "/usr/local/bin/xmem");
    EXPECT(!maps[0].is_anonymous());

    // Entry 3-5: anonymous mmap layout matching xmem PE64 mapping
    EXPECT(maps[3].start == 0x140000000ULL);
    EXPECT(maps[3].end == 0x140001000ULL);
    EXPECT(maps[3].readable && !maps[3].writable && !maps[3].executable);
    EXPECT(maps[3].is_anonymous());

    EXPECT(maps[4].start == 0x140001000ULL);
    EXPECT(maps[4].end == 0x145000000ULL);
    EXPECT(maps[4].readable && !maps[4].writable && maps[4].executable);
    EXPECT(maps[4].is_anonymous());

    // Entry 6: pathname with spaces & (deleted)
    EXPECT(maps[6].start == 0x7f8a12340000ULL);
    EXPECT(maps[6].dev_major == 0xFEu && maps[6].dev_minor == 0x01u);
    EXPECT(maps[6].pathname == "/mnt/games/Vice City Test/game_scarlett_master.exe (deleted)");

    // Entry 7: shared mapping ('s')
    EXPECT(maps[7].readable && maps[7].writable && !maps[7].executable && !maps[7].is_private);
    EXPECT(maps[7].pathname == "/memfd:xmem_ring");

    // Range executability checks
    EXPECT(vise::linux_preload::is_range_executable(maps, 0x143DE2550ULL, 19u));
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x140000000ULL, 16u)); // r--p header
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x145000000ULL, 16u)); // rw-p data
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x01000000ULL, 16u));  // [heap] rw-p

    // Straddling adjacent r-xp VMAs
    std::vector<vise::linux_preload::ProcMapEntry> adjacent = {
        vise::linux_preload::ProcMapEntry{0x5000u, 0x6000u, true, false, true, true, 0u, 0u, 0u, 0u, ""},
        vise::linux_preload::ProcMapEntry{0x6000u, 0x7000u, true, false, true, true, 0u, 0u, 0u, 0u, ""},
    };
    EXPECT(vise::linux_preload::is_range_executable(adjacent, 0x5FF8u, 16u));
    adjacent[1].executable = false;
    EXPECT(!vise::linux_preload::is_range_executable(adjacent, 0x5FF8u, 16u));
}

void test_reject_rw_heap_and_match_executable_pe64()
{
    constexpr uint32_t test_image_size = 0x10000u; // 64 KiB synthetic PE
    constexpr uint32_t test_timestamp = 0x6AF783D4u;
    constexpr uint32_t test_script_rva = 0x2550u;
    const std::vector<uint8_t> script_prologue = {
        0x41u, 0x57u, 0x41u, 0x56u, 0x41u, 0x55u, 0x41u, 0x54u,
        0x56u, 0x57u, 0x55u, 0x53u, 0x48u, 0x81u, 0xECu, 0xD8u,
        0x04u, 0x00u, 0x00u,
    };

    auto pe_bytes = build_synthetic_pe64(test_image_size, test_timestamp, 0x4000u, 24u);
    std::memcpy(pe_bytes.data() + test_script_rva, script_prologue.data(), script_prologue.size());

    vise::core::Profile profile{};
    profile.build = "1.0.2.1";
    profile.executable = "game_scarlett_master.exe";
    profile.pe_image_size = test_image_size;
    profile.coff_timestamp = test_timestamp;
    profile.script_tick = vise::core::ScriptTickHook{
        test_script_rva,
        script_prologue,
        static_cast<uint32_t>(script_prologue.size()),
    };

    // Case 1: Only a non-executable rw-p heap buffer exists containing the exact PE bytes.
    // Must be REJECTED (both with script_tick and without script_tick)!
    constexpr uint64_t heap_base = 0x7F0000100000ULL;
    const auto heap_only_maps = vise::linux_preload::parse_proc_maps(
        "7f0000100000-7f0000110000 rw-p 00000000 00:00 0 [heap]\n");

    SyntheticMemorySpace heap_space{};
    heap_space.regions.push_back({heap_base, pe_bytes.data(), pe_bytes.size()});

    const auto rejected_with_tick = vise::linux_preload::find_mapped_pe_in_maps(
        heap_only_maps, profile, &SyntheticMemorySpace::read, &heap_space);
    EXPECT(!rejected_with_tick.has_value());

    vise::core::Profile profile_no_tick = profile;
    profile_no_tick.script_tick.reset();
    const auto rejected_without_tick = vise::linux_preload::find_mapped_pe_in_maps(
        heap_only_maps, profile_no_tick, &SyntheticMemorySpace::read, &heap_space);
    EXPECT(!rejected_without_tick.has_value());

    // Case 2: Decoy rw-p heap buffer appears BEFORE the real anonymous mmap executable PE image.
    // Scanner must skip the rw-p decoy and match the real image at 0x140000000!
    constexpr uint64_t real_base = 0x140000000ULL;
    const auto combined_maps = vise::linux_preload::parse_proc_maps(
        "00007f0000100000-00007f0000110000 rw-p 00000000 00:00 0 [heap]\n"
        "0000000140000000-0000000140001000 r--p 00000000 00:00 0\n"
        "0000000140001000-0000000140008000 r-xp 00001000 00:00 0\n"
        "0000000140008000-0000000140010000 rw-p 00008000 00:00 0\n");

    SyntheticMemorySpace combined_space{};
    combined_space.regions.push_back({heap_base, pe_bytes.data(), pe_bytes.size()});
    combined_space.regions.push_back({real_base, pe_bytes.data(), pe_bytes.size()});

    const auto matched = vise::linux_preload::find_mapped_pe_in_maps(
        combined_maps, profile, &SyntheticMemorySpace::read, &combined_space);
    EXPECT(matched.has_value());
    if (matched.has_value()) {
        EXPECT(static_cast<uint64_t>(matched->base_address) == real_base);
        EXPECT(matched->identity.image_size == test_image_size);
        EXPECT(matched->identity.coff_timestamp == test_timestamp);
    }

    // Case 3: Prologue mismatch on executable region must be rejected.
    auto wrong_prologue_bytes = pe_bytes;
    wrong_prologue_bytes[test_script_rva] = 0xCCu;
    SyntheticMemorySpace wrong_prologue_space{};
    wrong_prologue_space.regions.push_back(
        {real_base, wrong_prologue_bytes.data(), wrong_prologue_bytes.size()});
    const auto rejected_prologue = vise::linux_preload::find_mapped_pe_in_maps(
        combined_maps, profile, &SyntheticMemorySpace::read, &wrong_prologue_space);
    EXPECT(!rejected_prologue.has_value());

    // Case 4: File-backed executable mapping matches cleanly.
    const auto file_backed_maps = vise::linux_preload::parse_proc_maps(
        "0000000140000000-0000000140010000 r-xp 00000000 103:02 555 /games/game_scarlett_master.exe\n");
    const auto matched_file = vise::linux_preload::find_mapped_pe_in_maps(
        file_backed_maps, profile, &SyntheticMemorySpace::read, &combined_space);
    EXPECT(matched_file.has_value());
    if (matched_file.has_value())
        EXPECT(static_cast<uint64_t>(matched_file->base_address) == real_base);
}

void test_pdata_scanner_and_hash_extraction()
{
    constexpr uint32_t image_size = 0x8000u;
    constexpr uint32_t pdata_rva = 0x1000u;
    constexpr std::size_t entry_count = 11u;
    constexpr uint32_t pdata_size =
        static_cast<uint32_t>(entry_count * sizeof(vise::linux_preload::PeRuntimeFunction));

    auto img = build_synthetic_pe64(image_size, 0x6AF783D4u, pdata_rva, pdata_size);

    const auto parsed_dir = vise::linux_preload::parse_pe64_pdata_directory(img);
    EXPECT(parsed_dir.has_value());
    if (parsed_dir.has_value()) {
        EXPECT(parsed_dir->exception_rva == pdata_rva);
        EXPECT(parsed_dir->exception_size == pdata_size);
        EXPECT(parsed_dir->image_size == image_size);
    }

    auto write_rf = [&](std::size_t idx, uint32_t begin_rva, uint32_t end_rva) {
        vise::linux_preload::PeRuntimeFunction rf{begin_rva, end_rva, 0x7000u};
        std::memcpy(img.data() + pdata_rva + idx * sizeof(rf), &rf, sizeof(rf));
    };

    // Native 0: `cmp dword [rcx+10h], 0; js short +0x10` -> `mov rcx, imm64` (48 B9)
    constexpr uint32_t rva0 = 0x2000u;
    constexpr uint64_t hash0 = 0x1122334455667788ULL;
    {
        const uint8_t stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x10u, 0xC3u};
        std::memcpy(img.data() + rva0, stub, sizeof(stub));
        // Target = rva0 + 6 + 0x10 = rva0 + 0x16
        const std::size_t target = rva0 + 0x16u;
        img[target + 0u] = 0x48u;
        img[target + 1u] = 0xB9u; // mov rcx, imm64
        write_le<uint64_t>(img, target + 2u, hash0);
        write_rf(0u, rva0, rva0 + 0x30u);
    }

    // Native 1: `cmp dword [rcx+10h], 0; js near +0x0400` -> `mov r8, imm64` (49 B8)
    constexpr uint32_t rva1 = 0x2100u;
    constexpr uint64_t hash1 = 0xAABBCCDDEEFF0011ULL;
    {
        const uint8_t stub[] = {
            0x48u, 0x83u, 0xECu, 0x28u,             // sub rsp, 28h
            0x83u, 0x79u, 0x10u, 0x00u,             // cmp dword ptr [rcx+10h], 0
            0x0Fu, 0x88u, 0x00u, 0x04u, 0x00u, 0x00u // js near +0x400
        };
        std::memcpy(img.data() + rva1, stub, sizeof(stub));
        // Target = rva1 + 14 + 0x400
        const std::size_t target = rva1 + 14u + 0x400u;
        img[target + 0u] = 0x90u; // leading nop before mov r8, imm64
        img[target + 1u] = 0x49u;
        img[target + 2u] = 0xB8u; // mov r8, imm64
        write_le<uint64_t>(img, target + 3u, hash1);
        write_rf(1u, rva1, rva1 + 0x20u);
    }

    // Native 2: backward `js short` (negative rel8 = -0x20) -> `mov rdx, imm64` (48 BA)
    constexpr uint32_t rva2 = 0x2600u;
    constexpr uint64_t hash2 = 0xCAFEBABEDEADBEEFULL;
    {
        const uint8_t stub[] = {
            0x83u, 0x79u, 0x10u, 0x00u,
            0x78u, static_cast<uint8_t>(static_cast<int8_t>(-0x20)),
        };
        std::memcpy(img.data() + rva2, stub, sizeof(stub));
        // Target = rva2 + 6 - 0x20 = rva2 - 0x1A
        const std::size_t target = rva2 - 0x1Au;
        img[target + 0u] = 0x48u;
        img[target + 1u] = 0xBAu; // mov rdx, imm64
        write_le<uint64_t>(img, target + 2u, hash2);
        write_rf(2u, rva2, rva2 + 0x10u);
    }

    // Native 3: backward `js near` (negative rel32 = -0x0180) -> `mov rdi, imm64` (48 BF)
    constexpr uint32_t rva3 = 0x2A00u;
    constexpr uint64_t hash3 = 0x0F1E2D3C4B5A6978ULL;
    {
        const uint8_t stub[] = {
            0x83u, 0x79u, 0x10u, 0x00u,
            0x0Fu, 0x88u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        std::memcpy(img.data() + rva3, stub, sizeof(stub));
        write_le<int32_t>(img, rva3 + 6u, -0x0180);
        // Target = rva3 + 10 - 0x180
        const std::size_t target = rva3 + 10u - 0x0180u;
        img[target + 0u] = 0x48u;
        img[target + 1u] = 0xBFu; // mov rdi, imm64
        write_le<uint64_t>(img, target + 2u, hash3);
        write_rf(3u, rva3, rva3 + 0x10u);
    }

    // Entry 4: regular non-native function (must be skipped)
    constexpr uint32_t rva4 = 0x3000u;
    {
        const uint8_t fn[] = {0x48u, 0x83u, 0xECu, 0x28u, 0x33u, 0xC0u, 0x48u, 0x83u, 0xC4u, 0x28u, 0xC3u};
        std::memcpy(img.data() + rva4, fn, sizeof(fn));
        write_rf(4u, rva4, rva4 + 0x10u);
    }

    // Entry 5: out-of-bounds `js near` jumping past image_size (must be safely rejected)
    constexpr uint32_t rva5 = 0x3100u;
    {
        const uint8_t stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x0Fu, 0x88u, 0x00u, 0x00u, 0x10u, 0x00u};
        std::memcpy(img.data() + rva5, stub, sizeof(stub));
        write_rf(5u, rva5, rva5 + 0x10u);
    }

    // Entry 6: begin_address == 0 (skipped)
    write_rf(6u, 0u, 0x10u);

    // Entry 7: begin_address >= image_size (skipped)
    write_rf(7u, image_size + 0x100u, image_size + 0x120u);

    // Entry 8: zero immediate hash (must be skipped)
    constexpr uint32_t rva8 = 0x3200u;
    {
        const uint8_t stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x04u, 0xC3u, 0x90u, 0x90u, 0x90u};
        std::memcpy(img.data() + rva8, stub, sizeof(stub));
        const std::size_t target = rva8 + 10u;
        img[target + 0u] = 0x48u;
        img[target + 1u] = 0xB9u;
        write_le<uint64_t>(img, target + 2u, 0ULL);
        write_rf(8u, rva8, rva8 + 0x20u);
    }

    // Entries 9 and 10: a short non-native function A directly before native B. B's
    // compare sits 36 bytes past A's start, inside the 64-byte search, so only A's own
    // end stops A from taking B's hash.
    constexpr uint32_t rva9 = 0x3400u;
    constexpr uint32_t rva10 = rva9 + 0x20u;
    constexpr uint64_t hash10 = 0x5A5A0000A5A51111ULL;
    {
        const uint8_t stub[] = {0x48u, 0x83u, 0xECu, 0x28u,
                                0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x10u, 0xC3u};
        std::memcpy(img.data() + rva10, stub, sizeof(stub));
        // Target = rva10 + 10 + 0x10
        const std::size_t target = rva10 + 0x1Au;
        img[target + 0u] = 0x48u;
        img[target + 1u] = 0xB9u;
        write_le<uint64_t>(img, target + 2u, hash10);
        write_rf(9u, rva9, rva10);
        write_rf(10u, rva10, rva10 + 0x30u);
    }

    const auto discovered = vise::linux_preload::scan_pdata_natives(img);
    EXPECT(discovered.size() == 5u);
    if (discovered.size() == 5u) {
        EXPECT(discovered[0].rva == rva0 && discovered[0].hash == hash0);
        EXPECT(discovered[1].rva == rva1 && discovered[1].hash == hash1);
        EXPECT(discovered[2].rva == rva2 && discovered[2].hash == hash2);
        EXPECT(discovered[3].rva == rva3 && discovered[3].hash == hash3);
        EXPECT(discovered[4].rva == rva10 && discovered[4].hash == hash10);
    }
    // Without the function end, A would claim B's hash; with it, A is rejected.
    {
        const uint8_t* begin = img.data();
        const uint8_t* end = begin + img.size();
        uint64_t out_a = 0u;
        EXPECT(vise::linux_preload::extract_gta6_native_hash_from_stub(
            begin + rva9, begin, end, 0u, out_a));
        EXPECT(out_a == hash10);
        out_a = 0u;
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            begin + rva9, begin, end, 0u, out_a, begin + rva10));
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            begin + rva10, begin, end, 0u, out_a, begin + rva10));
    }

    // Expected-hash verification mode
    uint64_t out = 0u;
    EXPECT(vise::linux_preload::extract_gta6_native_hash_from_stub(img, rva0, hash0, out));
    EXPECT(out == hash0);
    EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(img, rva0, hash1, out));
    EXPECT(vise::linux_preload::extract_gta6_native_hash_from_stub(img, rva1, hash1, out));
    EXPECT(out == hash1);

    // Invalid PE header rejection cases
    std::vector<uint8_t> truncated(32u, 0u);
    EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(truncated).has_value());

    auto pe32_img = img;
    write_le<uint16_t>(pe32_img, 0x80u + 4u + 20u, 0x010Bu); // PE32 instead of PE32+
    EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(pe32_img).has_value());

    auto bad_exc = img;
    write_le<uint32_t>(bad_exc, 0x80u + 4u + 20u + 112u + 3u * 8u, image_size);
    EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(bad_exc).has_value());
}

void test_inline_hook_portable_helpers()
{
    // Forward rel32 jump
    std::array<uint8_t, 5> rel_fwd{};
    EXPECT(vise::linux_preload::encode_rel32_jmp(0x143DE2550ULL, 0x143DF2550ULL, rel_fwd));
    EXPECT(rel_fwd[0] == 0xE9u);
    int32_t disp_fwd = 0;
    std::memcpy(&disp_fwd, rel_fwd.data() + 1u, sizeof(disp_fwd));
    EXPECT(disp_fwd == 0x0000FFFB);

    // Backward rel32 jump
    std::array<uint8_t, 5> rel_back{};
    EXPECT(vise::linux_preload::encode_rel32_jmp(0x143DE2550ULL, 0x143DE2500ULL, rel_back));
    int32_t disp_back = 0;
    std::memcpy(&disp_back, rel_back.data() + 1u, sizeof(disp_back));
    EXPECT(disp_back == -0x55);

    // Out-of-range > 2 GiB jump must fail cleanly
    std::array<uint8_t, 5> rel_far{};
    EXPECT(!vise::linux_preload::encode_rel32_jmp(0x143DE2550ULL, 0x7F8A00000000ULL, rel_far));

    // Absolute 14-byte jump encoding
    std::array<uint8_t, 14> abs_jmp{};
    vise::linux_preload::encode_abs_jmp64(0x7F8A12345678ULL, abs_jmp);
    EXPECT(abs_jmp[0] == 0xFFu && abs_jmp[1] == 0x25u);
    EXPECT(abs_jmp[2] == 0u && abs_jmp[3] == 0u && abs_jmp[4] == 0u && abs_jmp[5] == 0u);
    uint64_t decoded_target = 0u;
    std::memcpy(&decoded_target, abs_jmp.data() + 6u, sizeof(decoded_target));
    EXPECT(decoded_target == 0x7F8A12345678ULL);

    // Near-RIP gap finder against synthetic /proc/self/maps layout
    const auto maps = vise::linux_preload::parse_proc_maps(
        "140000000-140001000 r--p 00000000 00:00 0\n"
        "140001000-14b06b000 r-xp 00001000 00:00 0\n"
        "7f8a12340000-7f8a12380000 r-xp 00000000 fe:01 100 /lib/libvise_core.so\n");

    constexpr uint64_t hook_target = 0x143DE2550ULL;
    const auto gap = vise::linux_preload::find_near_rip_gap(maps, hook_target, 4096u, 4096u);
    EXPECT(gap.has_value());
    if (gap.has_value()) {
        EXPECT((*gap % 4096u) == 0u);
        std::array<uint8_t, 5> check_rel{};
        EXPECT(vise::linux_preload::encode_rel32_jmp(hook_target, *gap, check_rel));
        // Must not overlap any mapped entry
        for (const auto& entry : maps)
            EXPECT(!entry.contains(*gap, 4096u));
    }

    // Completely full window must return std::nullopt
    const auto full_maps = vise::linux_preload::parse_proc_maps(
        "0000000000010000-0000000300000000 rw-p 00000000 00:00 0\n");
    const auto no_gap = vise::linux_preload::find_near_rip_gap(
        full_maps, hook_target, 4096u, 4096u, 0x10000000ULL);
    EXPECT(!no_gap.has_value());
}

void test_proc_maps_edge_cases()
{
    // Proton/Wine paths with spaces, parentheses, (deleted), all perm modes, CRLF,
    // trailing whitespace on anonymous mappings, huge 64-bit addresses, max inode.
    constexpr std::string_view edge_fixture =
        "0000000140000000-0000000140001000 r--p 00000000 00:2e 1001 "
        "/home/deck/.local/share/Steam/steamapps/compatdata/271590/pfx/drive_c/"
        "Program Files (x86)/Rockstar Games/Grand Theft Auto VI (Scarlett)/game_scarlett_master.exe\r\n"
        "0000000140001000-0000000140002000 ---p 00001000 00:00 0\r\n"
        "0000000140002000-0000000140008000 r-xp 00002000 00:2e 1001 "
        "/home/deck/.local/share/Steam/steamapps/compatdata/271590/pfx/drive_c/"
        "Program Files (x86)/Rockstar Games/Grand Theft Auto VI (Scarlett)/game_scarlett_master.exe\r\n"
        "0000000140008000-0000000140009000 rwxp 00008000 00:00 0   \t  \n"
        "0000000140009000-000000014000a000 --xp 00009000 00:00 0\n"
        "00007f9910000000-00007f9910004000 r-xs 00000000 fe:0a 18446744073709551615 "
        "/mnt/My Games (NVMe)/Vice City (Test)/game_scarlett_master.exe (deleted)\n"
        "ffffffffff600000-ffffffffff601000 --xp 00000000 00:00 0 [vsyscall]\n"
        "FFFFFFFFFFFFE000-FFFFFFFFFFFFFFFF r-xp 00000000 Ab:Cd 77 [high-64]\n"
        "   \t\r\n"
        "\n"
        "1000-2000 r-xp 00000000 00:00\n"
        "1000-2000 r-xp 00000000\n"
        "10002000 r-xp 00000000 00:00 0\n"
        "-2000 r-xp 00000000 00:00 0\n"
        "1000- r-xp 00000000 00:00 0\n"
        "1000-2000-3000 r-xp 00000000 00:00 0\n"
        "1000-1000 r-xp 00000000 00:00 0\n"
        "10000000000000000-20000000000000000 r-xp 00000000 00:00 0\n"
        "1000-2000 r-x 00000000 00:00 0\n"
        "1000-2000 r-xpz 00000000 00:00 0\n"
        "1000-2000 x--- 00000000 00:00 0\n"
        "1000-2000 r-xp 00000000 0000 0\n"
        "1000-2000 r-xp 00000000 :00 0\n"
        "1000-2000 r-xp 00000000 00: 0\n"
        "1000-2000 r-xp 00000000 01:02:03 0\n"
        "1000-2000 r-xp 00000000 100000000:00 0\n"
        "1000-2000 r-xp 00000000 00:00 18446744073709551616\n"
        "1000-2000 r-xp 00000000 00:00 123abc\n"
        "1000-2000 r-xp g0000000 00:00 0\n";

    const auto maps = vise::linux_preload::parse_proc_maps(edge_fixture);
    EXPECT(maps.size() == 8u);
    if (maps.size() == 8u) {
        // Proton path with spaces & parentheses
        EXPECT(maps[0].pathname ==
               "/home/deck/.local/share/Steam/steamapps/compatdata/271590/pfx/drive_c/"
               "Program Files (x86)/Rockstar Games/Grand Theft Auto VI (Scarlett)/game_scarlett_master.exe");
        EXPECT(maps[0].dev_major == 0x00u && maps[0].dev_minor == 0x2Eu);

        // ---p guard page
        EXPECT(!maps[1].readable && !maps[1].writable && !maps[1].executable && maps[1].is_private);
        EXPECT(maps[1].is_anonymous());

        // rwxp anonymous mapping with trailing whitespace must still be anonymous
        EXPECT(maps[3].readable && maps[3].writable && maps[3].executable && maps[3].is_private);
        EXPECT(maps[3].is_anonymous());

        // --xp execute-only mapping
        EXPECT(!maps[4].readable && !maps[4].writable && maps[4].executable);

        // (deleted) mapping with max uint64 inode & shared flag
        EXPECT(maps[5].inode == std::numeric_limits<uint64_t>::max());
        EXPECT(!maps[5].is_private);
        EXPECT(maps[5].pathname ==
               "/mnt/My Games (NVMe)/Vice City (Test)/game_scarlett_master.exe (deleted)");

        // Huge 64-bit addresses & uppercase hex
        EXPECT(maps[6].start == 0xFFFFFFFFFF600000ULL);
        EXPECT(maps[6].end == 0xFFFFFFFFFF601000ULL);
        EXPECT(maps[6].pathname == "[vsyscall]");

        EXPECT(maps[7].start == 0xFFFFFFFFFFFFE000ULL);
        EXPECT(maps[7].end == 0xFFFFFFFFFFFFFFFFULL);
        EXPECT(maps[7].dev_major == 0xABu && maps[7].dev_minor == 0xCDu);
        EXPECT(maps[7].size() == 0x1FFFULL);
    }

    // Executability permission & overflow checks
    EXPECT(vise::linux_preload::is_range_executable(maps, 0x140002000ULL, 0x6000u)); // r-xp
    EXPECT(vise::linux_preload::is_range_executable(maps, 0x140008000ULL, 0x1000u)); // rwxp
    EXPECT(vise::linux_preload::is_range_executable(maps, 0x140007FF0ULL, 0x20u));   // straddles r-xp + rwxp
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x140001000ULL, 0x100u)); // ---p guard
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x140009000ULL, 0x100u)); // --xp not readable
    EXPECT(!vise::linux_preload::is_range_executable(maps, 0x140002000ULL, 0u));     // zero length
    EXPECT(!vise::linux_preload::is_range_executable(
        maps, std::numeric_limits<uint64_t>::max() - 0x10u, 0x20u));                 // u64 wrap
    EXPECT(!vise::linux_preload::has_executable_mapping_in_range(
        maps, std::numeric_limits<uint64_t>::max() - 0x10u, 0x20u));                 // u64 wrap
    EXPECT(!vise::linux_preload::has_executable_mapping_in_range(maps, 0x140002000ULL, 0u));

    // ProcMapEntry::contains overflow safety
    const vise::linux_preload::ProcMapEntry high_entry{
        0xFFFFFFFFFFFFE000ULL, 0xFFFFFFFFFFFFFFFFULL, true, false, true, true, 0u, 0u, 0u, 0u, ""};
    EXPECT(high_entry.contains(0xFFFFFFFFFFFFE000ULL, 0x1FFFULL));
    EXPECT(!high_entry.contains(0xFFFFFFFFFFFFE000ULL, 0x2000ULL));
    EXPECT(!high_entry.contains(0xFFFFFFFFFFFFE000ULL, 0u));
    EXPECT(!high_entry.contains(0xFFFFFFFFFFFFF000ULL, std::numeric_limits<uint64_t>::max()));

    // Non-adjacent split Wine/Proton/ReVIctory segments with ---p guard gaps
    constexpr uint32_t split_image_size = 0x10000u;
    constexpr uint32_t split_timestamp = 0x6AF783D4u;
    constexpr uint32_t split_tick_rva = 0x4100u;
    const std::vector<uint8_t> split_prologue = {0x40u, 0x53u, 0x48u, 0x83u, 0xECu, 0x20u};

    auto pe_bytes = build_synthetic_pe64(split_image_size, split_timestamp, 0x8000u, 24u);
    std::memcpy(pe_bytes.data() + split_tick_rva, split_prologue.data(), split_prologue.size());

    vise::core::Profile split_profile{};
    split_profile.build = "1.0.2.1";
    split_profile.executable = "game_scarlett_master.exe";
    split_profile.pe_image_size = split_image_size;
    split_profile.coff_timestamp = split_timestamp;
    split_profile.script_tick = vise::core::ScriptTickHook{
        split_tick_rva,
        split_prologue,
        static_cast<uint32_t>(split_prologue.size()),
    };

    constexpr uint64_t split_base = 0x0000000140000000ULL;
    // Notice: header r--p, then unmapped hole, then ---p guard, then r-xp .text, then rw-p .data.
    const auto split_maps = vise::linux_preload::parse_proc_maps(
        "0000000140000000-0000000140001000 r--p 00000000 00:2e 77 /mnt/Proton Games/game_scarlett_master.exe\n"
        "0000000140002000-0000000140003000 ---p 00002000 00:00 0\n"
        "0000000140004000-0000000140006000 r-xp 00004000 00:2e 77 /mnt/Proton Games/game_scarlett_master.exe\n"
        "0000000140008000-0000000140010000 rw-p 00008000 00:2e 77 /mnt/Proton Games/game_scarlett_master.exe\n");

    SyntheticMemorySpace split_space{};
    split_space.regions.push_back({split_base, pe_bytes.data(), pe_bytes.size()});

    const auto split_match = vise::linux_preload::find_mapped_pe_in_maps(
        split_maps, split_profile, &SyntheticMemorySpace::read, &split_space);
    EXPECT(split_match.has_value());
    if (split_match.has_value())
        EXPECT(static_cast<uint64_t>(split_match->base_address) == split_base);

    // script_tick landing in the ---p guard gap between split segments must be rejected.
    vise::core::Profile guard_tick_profile = split_profile;
    guard_tick_profile.script_tick->rva = 0x2100u;
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                split_maps, guard_tick_profile, &SyntheticMemorySpace::read, &split_space)
                .has_value());

    // script_tick RVA outside pe_image_size must be rejected even if an unrelated r-xp VMA follows.
    const auto trailing_exec_maps = vise::linux_preload::parse_proc_maps(
        "0000000140000000-0000000140001000 r--p 00000000 00:00 0\n"
        "0000000140004000-0000000140006000 r-xp 00004000 00:00 0\n"
        "0000000140010000-0000000140012000 r-xp 00000000 00:00 0\n");
    std::vector<uint8_t> extended_buf(0x12000u, 0u);
    std::memcpy(extended_buf.data(), pe_bytes.data(), pe_bytes.size());
    std::memcpy(extended_buf.data() + 0x10100u, split_prologue.data(), split_prologue.size());
    SyntheticMemorySpace extended_space{};
    extended_space.regions.push_back({split_base, extended_buf.data(), extended_buf.size()});

    vise::core::Profile oob_tick_profile = split_profile;
    oob_tick_profile.script_tick->rva = 0x10100u; // >= split_image_size
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                trailing_exec_maps, oob_tick_profile, &SyntheticMemorySpace::read, &extended_space)
                .has_value());

    // Adjacent unrelated r-xp immediately after rw-p heap buffer must NOT cause false positive.
    const auto adjacent_heap_maps = vise::linux_preload::parse_proc_maps(
        "0000000140000000-0000000140010000 rw-p 00000000 00:00 0 [heap]\n"
        "0000000140010000-0000000140020000 r-xp 00000000 00:00 0 /usr/lib/unrelated.so\n");
    vise::core::Profile no_tick_profile = split_profile;
    no_tick_profile.script_tick.reset();
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                adjacent_heap_maps, no_tick_profile, &SyntheticMemorySpace::read, &split_space)
                .has_value());

    // Kernel special mappings ([vdso], [stack:1234]) must be skipped.
    const auto special_maps = vise::linux_preload::parse_proc_maps(
        "0000000140000000-0000000140010000 r-xp 00000000 00:00 0 [vdso]\n"
        "0000000150000000-0000000150010000 r-xp 00000000 00:00 0 [stack:1234]\n");
    SyntheticMemorySpace special_space{};
    special_space.regions.push_back({0x140000000ULL, pe_bytes.data(), pe_bytes.size()});
    special_space.regions.push_back({0x150000000ULL, pe_bytes.data(), pe_bytes.size()});
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                special_maps, no_tick_profile, &SyntheticMemorySpace::read, &special_space)
                .has_value());

    // Null reader or zero image size must return std::nullopt cleanly.
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(split_maps, split_profile, nullptr, nullptr)
                .has_value());
    vise::core::Profile zero_size_profile = split_profile;
    zero_size_profile.pe_image_size = 0u;
    EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                split_maps, zero_size_profile, &SyntheticMemorySpace::read, &split_space)
                .has_value());
}

void test_pdata_scanner_edge_cases()
{
    constexpr uint32_t image_size = 0x6000u;
    constexpr uint32_t pdata_rva = 0x1000u;
    constexpr uint32_t pdata_size =
        static_cast<uint32_t>(3u * sizeof(vise::linux_preload::PeRuntimeFunction));
    auto base_img = build_synthetic_pe64(image_size, 0x6AF783D4u, pdata_rva, pdata_size);

    // 1. Header-only slice (4096 bytes) parses directory cleanly, while scan_pdata_natives
    // safely returns empty because .pdata starts at 0x1000 (end of slice).
    const std::span<const uint8_t> header_slice(base_img.data(), 4096u);
    const auto slice_dir = vise::linux_preload::parse_pe64_pdata_directory(header_slice);
    EXPECT(slice_dir.has_value());
    if (slice_dir.has_value()) {
        EXPECT(slice_dir->exception_rva == pdata_rva);
        EXPECT(slice_dir->exception_size == pdata_size);
        EXPECT(slice_dir->image_size == image_size);
    }
    EXPECT(vise::linux_preload::scan_pdata_natives(header_slice).empty());

    // 2. Corrupted e_lfanew values: negative, INT32_MIN, inside DOS header (<64), OOB, INT32_MAX.
    const int32_t bad_lfanew_values[] = {
        -1,
        std::numeric_limits<int32_t>::min(),
        0,
        4,
        60,
        63,
        static_cast<int32_t>(image_size),
        std::numeric_limits<int32_t>::max(),
    };
    for (int32_t bad_off : bad_lfanew_values) {
        auto corrupted = base_img;
        write_le<int32_t>(corrupted, 60u, bad_off);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(corrupted).has_value());
        EXPECT(vise::linux_preload::scan_pdata_natives(corrupted).empty());
    }

    // 3. Corrupted DOS / NT signatures.
    {
        auto bad_dos = base_img;
        bad_dos[0] = 0x00u;
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(bad_dos).has_value());

        auto bad_nt = base_img;
        bad_nt[0x80u + 1u] = static_cast<uint8_t>('X');
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(bad_nt).has_value());
    }

    // 4. Corrupted SizeOfOptionalHeader (too small, or larger than remaining buffer bytes).
    {
        auto small_opt = base_img;
        write_le<uint16_t>(small_opt, 0x80u + 4u + 16u, 140u); // < 144 min for exception dir
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(small_opt).has_value());

        auto huge_opt = base_img;
        write_le<uint16_t>(huge_opt, 0x80u + 4u + 16u, 0xFFFFu);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(
                    std::span<const uint8_t>(huge_opt.data(), 4096u))
                    .has_value());

        // Truncated right inside OptionalHeader (claims 240 bytes, only 200 available)
        const std::size_t trunc_len = 0x80u + 4u + 20u + 200u;
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(
                    std::span<const uint8_t>(base_img.data(), trunc_len))
                    .has_value());
    }

    // 5. Corrupted SizeOfImage == 0 or NumberOfRvaAndSizes <= 3.
    {
        auto zero_img_size = base_img;
        write_le<uint32_t>(zero_img_size, 0x80u + 4u + 20u + 56u, 0u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(zero_img_size).has_value());

        auto too_few_dirs = base_img;
        write_le<uint32_t>(too_few_dirs, 0x80u + 4u + 20u + 108u, 3u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(too_few_dirs).has_value());
    }

    // 6. Empty / too-small / out-of-bounds / wrapping .pdata directory.
    constexpr std::size_t exc_dir_off = 0x80u + 4u + 20u + 112u + 3u * 8u;
    {
        auto empty_pdata = base_img;
        write_le<uint32_t>(empty_pdata, exc_dir_off + 0u, 0u);
        write_le<uint32_t>(empty_pdata, exc_dir_off + 4u, 0u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(empty_pdata).has_value());

        auto tiny_pdata = base_img;
        write_le<uint32_t>(tiny_pdata, exc_dir_off + 4u, 11u); // < sizeof(PeRuntimeFunction)
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(tiny_pdata).has_value());

        auto oob_size = base_img;
        write_le<uint32_t>(oob_size, exc_dir_off + 0u, image_size - 12u);
        write_le<uint32_t>(oob_size, exc_dir_off + 4u, 24u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(oob_size).has_value());

        auto wrap_u32 = base_img;
        write_le<uint32_t>(wrap_u32, exc_dir_off + 0u, 0xFFFFF000u);
        write_le<uint32_t>(wrap_u32, exc_dir_off + 4u, 0x2000u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(wrap_u32).has_value());
    }

    // 7. Unaligned .pdata size (2 entries + 7 trailing bytes) & truncated mid-table buffer.
    {
        auto unaligned_img = build_synthetic_pe64(image_size, 0x6AF783D4u, pdata_rva, 31u);
        constexpr uint32_t rva_a = 0x2000u;
        constexpr uint64_t hash_a = 0xDEADBEEFCAFE0001ULL;
        const uint8_t stub_a[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x06u};
        std::memcpy(unaligned_img.data() + rva_a, stub_a, sizeof(stub_a));
        unaligned_img[rva_a + 12u] = 0x49u;
        unaligned_img[rva_a + 13u] = 0xBFu; // mov r15, imm64
        write_le<uint64_t>(unaligned_img, rva_a + 14u, hash_a);

        vise::linux_preload::PeRuntimeFunction rf0{rva_a, rva_a + 0x20u, 0x5000u};
        std::memcpy(unaligned_img.data() + pdata_rva, &rf0, sizeof(rf0));

        const auto found = vise::linux_preload::scan_pdata_natives(unaligned_img);
        EXPECT(found.size() == 1u);
        if (found.size() == 1u)
            EXPECT(found[0].rva == rva_a && found[0].hash == hash_a);

        // Truncate right in the middle of the .pdata table -> must safely return empty.
        const std::span<const uint8_t> mid_trunc(unaligned_img.data(), pdata_rva + 16u);
        EXPECT(vise::linux_preload::scan_pdata_natives(mid_trunc).empty());

        // Trailing bytes beyond SizeOfImage must not be scanned as valid stubs.
        auto oversized = unaligned_img;
        oversized.resize(image_size + 0x1000u, 0u);
        const uint32_t past_rva = image_size + 0x100u;
        std::memcpy(oversized.data() + past_rva, stub_a, sizeof(stub_a));
        oversized[past_rva + 12u] = 0x48u;
        oversized[past_rva + 13u] = 0xB8u;
        write_le<uint64_t>(oversized, past_rva + 14u, 0x123456789ABCDEF0ULL);
        vise::linux_preload::PeRuntimeFunction rf1{past_rva, past_rva + 0x20u, 0x5000u};
        std::memcpy(oversized.data() + pdata_rva + sizeof(rf0), &rf1, sizeof(rf1));
        const auto clamped_found = vise::linux_preload::scan_pdata_natives(oversized);
        EXPECT(clamped_found.size() == 1u);
    }

    // 8. Stub extractor pointer/bounds/edge-of-buffer tests.
    {
        uint64_t out_hash = 0u;
        std::array<uint8_t, 64> buf{};
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            nullptr, buf.data(), buf.data() + buf.size(), 0u, out_hash));
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            buf.data(), nullptr, buf.data() + buf.size(), 0u, out_hash));
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            buf.data(), buf.data(), nullptr, 0u, out_hash));
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            buf.data() + buf.size(), buf.data(), buf.data() + buf.size(), 0u, out_hash));
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            buf.data() + 4u, buf.data() + 16u, buf.data() + 8u, 0u, out_hash));

        // Exact last 10 bytes of image hold `mov rax, imm64` -> succeeds; 9 bytes left -> fails.
        std::vector<uint8_t> edge_buf(64u, 0x90u);
        const uint8_t short_stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 48u}; // target = 6 + 48 = 54 (64 - 10)
        std::memcpy(edge_buf.data(), short_stub, sizeof(short_stub));
        edge_buf[54u] = 0x48u;
        edge_buf[55u] = 0xB8u;
        write_le<uint64_t>(edge_buf, 56u, 0x0102030405060708ULL);

        EXPECT(vise::linux_preload::extract_gta6_native_hash_from_stub(edge_buf, 0u, 0u, out_hash));
        EXPECT(out_hash == 0x0102030405060708ULL);

        // Shrink by 1 byte so only 9 bytes remain at target -> must reject safely.
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(
            std::span<const uint8_t>(edge_buf.data(), 63u), 0u, 0u, out_hash));

        // Backward js short jumping before image_begin -> target_offset < 0 -> rejected.
        std::vector<uint8_t> neg_buf(32u, 0x90u);
        neg_buf[0] = 0x83u;
        neg_buf[1] = 0x79u;
        neg_buf[2] = 0x10u;
        neg_buf[3] = 0x00u;
        neg_buf[4] = 0x78u;
        neg_buf[5] = static_cast<uint8_t>(static_cast<int8_t>(-10)); // 6 - 10 = -4
        EXPECT(!vise::linux_preload::extract_gta6_native_hash_from_stub(neg_buf, 0u, 0u, out_hash));

        // Multiple mov r64, imm64 in hash block: expected_hash selects the second one.
        std::vector<uint8_t> multi_mov(64u, 0x90u);
        const uint8_t multi_stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x04u}; // target = 10
        std::memcpy(multi_mov.data(), multi_stub, sizeof(multi_stub));
        multi_mov[10u] = 0x48u;
        multi_mov[11u] = 0xB8u;
        write_le<uint64_t>(multi_mov, 12u, 0xAAAAAAAAAAAAAAAAULL);
        multi_mov[20u] = 0x49u;
        multi_mov[21u] = 0xBAu;
        write_le<uint64_t>(multi_mov, 22u, 0xBBBBBBBBBBBBBBBBULL);

        EXPECT(vise::linux_preload::extract_gta6_native_hash_from_stub(
            multi_mov, 0u, 0xBBBBBBBBBBBBBBBBULL, out_hash));
        EXPECT(out_hash == 0xBBBBBBBBBBBBBBBBULL);
    }
}

void test_inline_hook_edge_cases()
{
    constexpr uint64_t src = 0x0000000140000000ULL;
    constexpr uint64_t next_rip = src + 5ULL;

    // Exact +0x7FFFFFFF (INT32_MAX) forward rel32 boundary
    {
        std::array<uint8_t, 5> patch{};
        EXPECT(vise::linux_preload::encode_rel32_jmp(src, next_rip + 0x7FFFFFFFULL, patch));
        EXPECT(patch[0] == 0xE9u);
        EXPECT(patch[1] == 0xFFu && patch[2] == 0xFFu && patch[3] == 0xFFu && patch[4] == 0x7Fu);

        // +0x80000000 (1 byte past INT32_MAX) must fail
        std::array<uint8_t, 5> oob_fwd{};
        EXPECT(!vise::linux_preload::encode_rel32_jmp(src, next_rip + 0x80000000ULL, oob_fwd));
    }

    // Exact -0x80000000 (INT32_MIN) backward rel32 boundary
    {
        std::array<uint8_t, 5> patch{};
        EXPECT(vise::linux_preload::encode_rel32_jmp(src, next_rip - 0x80000000ULL, patch));
        EXPECT(patch[0] == 0xE9u);
        EXPECT(patch[1] == 0x00u && patch[2] == 0x00u && patch[3] == 0x00u && patch[4] == 0x80u);

        // -0x80000001 (1 byte past INT32_MIN) must fail
        std::array<uint8_t, 5> oob_back{};
        EXPECT(!vise::linux_preload::encode_rel32_jmp(src, next_rip - 0x80000001ULL, oob_back));
    }

    // Zero displacement and self-jump
    {
        std::array<uint8_t, 5> zero_patch{};
        EXPECT(vise::linux_preload::encode_rel32_jmp(src, next_rip, zero_patch));
        EXPECT(zero_patch == (std::array<uint8_t, 5>{0xE9u, 0x00u, 0x00u, 0x00u, 0x00u}));

        std::array<uint8_t, 5> self_patch{};
        EXPECT(vise::linux_preload::encode_rel32_jmp(src, src, self_patch));
        EXPECT(self_patch == (std::array<uint8_t, 5>{0xE9u, 0xFBu, 0xFFu, 0xFFu, 0xFFu}));
    }

    // High 64-bit source address wrap boundary (UINT64_MAX - 5 ok, UINT64_MAX - 4 rejected)
    {
        std::array<uint8_t, 5> high_patch{};
        const uint64_t max_src = std::numeric_limits<uint64_t>::max() - 5ULL;
        EXPECT(vise::linux_preload::encode_rel32_jmp(
            max_src, std::numeric_limits<uint64_t>::max(), high_patch));
        EXPECT(high_patch == (std::array<uint8_t, 5>{0xE9u, 0x00u, 0x00u, 0x00u, 0x00u}));

        EXPECT(!vise::linux_preload::encode_rel32_jmp(
            std::numeric_limits<uint64_t>::max() - 4ULL,
            std::numeric_limits<uint64_t>::max(),
            high_patch));
    }

    // encode_abs_jmp64 exact patch byte verification across boundary targets
    {
        std::array<uint8_t, 14> abs_zero{};
        vise::linux_preload::encode_abs_jmp64(0ULL, abs_zero);
        EXPECT(abs_zero == (std::array<uint8_t, 14>{
                               0xFFu, 0x25u, 0x00u, 0x00u, 0x00u, 0x00u,
                               0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u}));

        std::array<uint8_t, 14> abs_max{};
        vise::linux_preload::encode_abs_jmp64(std::numeric_limits<uint64_t>::max(), abs_max);
        EXPECT(abs_max == (std::array<uint8_t, 14>{
                              0xFFu, 0x25u, 0x00u, 0x00u, 0x00u, 0x00u,
                              0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}));
    }

    // find_near_rip_gap edge cases: zero params, huge max_distance overflow safety,
    // closest-gap preference, guard pages, unaligned maps, multi-page allocations.
    {
        const std::vector<vise::linux_preload::ProcMapEntry> empty_maps;
        EXPECT(!vise::linux_preload::find_near_rip_gap(empty_maps, src, 0u, 4096u).has_value());
        EXPECT(!vise::linux_preload::find_near_rip_gap(empty_maps, src, 4096u, 0u).has_value());
        EXPECT(!vise::linux_preload::find_near_rip_gap(empty_maps, src, 4096u, 4096u, 0u).has_value());

        // Huge max_distance (UINT64_MAX) must NOT overflow `max_distance + min_valid_addr`.
        const auto huge_dist_gap = vise::linux_preload::find_near_rip_gap(
            empty_maps, src, 4096u, 4096u, std::numeric_limits<uint64_t>::max());
        EXPECT(huge_dist_gap.has_value());
        if (huge_dist_gap.has_value()) {
            EXPECT((*huge_dist_gap % 4096u) == 0u);
            EXPECT(*huge_dist_gap == src);
        }

        // Low target below min_valid_addr (0x10000) clamps safely to >= 0x10000.
        const auto low_gap =
            vise::linux_preload::find_near_rip_gap(empty_maps, 0x2000ULL, 4096u, 4096u, 0x20000ULL);
        EXPECT(low_gap.has_value());
        if (low_gap.has_value())
            EXPECT(*low_gap >= 0x10000ULL);

        // Closest-gap preference: target inside [0x140000000, 0x140100000),
        // with gap right below at 0x13FFFF000 (distance ~0x1000) and farther gap above at 0x140100000.
        const auto asym_maps = vise::linux_preload::parse_proc_maps(
            "0000000140000000-0000000140100000 r-xp 00000000 00:00 0\n"
            "000000013f000000-000000013ffff000 ---p 00000000 00:00 0\n");
        const auto near_below = vise::linux_preload::find_near_rip_gap(
            asym_maps, 0x140000100ULL, 4096u, 4096u, 0x1000000ULL);
        EXPECT(near_below.has_value());
        if (near_below.has_value())
            EXPECT(*near_below == 0x13FFFF000ULL);

        // Same layout, but request 2 pages (8192 bytes) -> 4096-byte hole at 0x13FFFF000 is too small,
        // so it must skip that hole and pick 0x140100000 above!
        const auto two_page = vise::linux_preload::find_near_rip_gap(
            asym_maps, 0x140000100ULL, 4097u, 4096u, 0x1000000ULL);
        EXPECT(two_page.has_value());
        if (two_page.has_value())
            EXPECT(*two_page == 0x140100000ULL);
    }

    // LinuxInlineHook portable parameter validation & default state
    {
        vise::linux_preload::LinuxInlineHook hook;
        EXPECT(!hook.installed());
        EXPECT(hook.trampoline() == nullptr);
        EXPECT(!hook.used_near_relay());
        EXPECT(!hook.uninstall());

        std::array<uint8_t, 8> dummy_code{0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u};
        std::string err;

        EXPECT(!hook.install(nullptr, dummy_code.data(), dummy_code, 8u, &err));
        EXPECT(!err.empty());

        EXPECT(!hook.install(dummy_code.data(), nullptr, dummy_code, 8u, &err));
        EXPECT(!err.empty());

        EXPECT(!hook.install(dummy_code.data(), dummy_code.data(),
                             std::span<const uint8_t>(dummy_code.data(), 4u), 4u, &err));
        EXPECT(!err.empty());

        EXPECT(!hook.install(dummy_code.data(), dummy_code.data(), dummy_code, 65u, &err));
        EXPECT(!err.empty());

        EXPECT(!hook.install(dummy_code.data(), dummy_code.data(),
                             std::span<const uint8_t>(dummy_code.data(), 5u), 8u, &err));
        EXPECT(!err.empty());

        // Move construction & assignment preserve empty state cleanly
        vise::linux_preload::LinuxInlineHook moved(std::move(hook));
        EXPECT(!moved.installed());
        EXPECT(moved.trampoline() == nullptr);
    }
}

#if VISE_TEST_LINUX_X64

using SyntheticTargetFn = int64_t (*)(int64_t);

std::atomic<void*> g_published_trampoline{nullptr};
std::atomic<int> g_detour_calls{0};
std::atomic<int> g_null_trampoline_observations{0};

SyntheticTargetFn ptr_to_synthetic_fn(void* ptr) noexcept
{
    SyntheticTargetFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(void*));
    std::memcpy(&fn, &ptr, sizeof(fn));
    return fn;
}

void* synthetic_fn_to_ptr(SyntheticTargetFn fn) noexcept
{
    void* ptr = nullptr;
    static_assert(sizeof(fn) == sizeof(void*));
    std::memcpy(&ptr, &fn, sizeof(fn));
    return ptr;
}

int64_t synthetic_detour_add_100(int64_t x)
{
    g_detour_calls.fetch_add(1, std::memory_order_relaxed);
    void* raw = g_published_trampoline.load(std::memory_order_acquire);
    if (raw == nullptr) {
        g_null_trampoline_observations.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }
    const SyntheticTargetFn orig = ptr_to_synthetic_fn(raw);
    return orig(x) + 100;
}

#endif // VISE_TEST_LINUX_X64

void test_inline_hook_atomic_trampoline_publication()
{
    // Portable check: failed validation does not publish a trampoline pointer.
    {
        vise::linux_preload::LinuxInlineHook hook;
        std::array<uint8_t, 8> dummy{0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u};
        std::string err;
        std::atomic<void*> published{nullptr};
        EXPECT(!hook.install(nullptr, dummy.data(), dummy, dummy.size(), &err, &published));
        EXPECT(published.load(std::memory_order_acquire) == nullptr);
    }

#if VISE_TEST_LINUX_X64
    // 1. Live install publishes finalized trampoline atomically before patching target.
    {
        // Synthetic System V x86_64 function with a 16-byte register-saving prologue
        // (no RIP-relative instructions in patched region); returns rdi + 7.
        static constexpr uint8_t synthetic_code[] = {
            0x41u, 0x57u,                   // push r15
            0x41u, 0x56u,                   // push r14
            0x41u, 0x55u,                   // push r13
            0x41u, 0x54u,                   // push r12
            0x53u,                          // push rbx
            0x55u,                          // push rbp
            0x48u, 0x83u, 0xECu, 0x08u,     // sub rsp, 0x08
            0x90u, 0x90u,                   // nop; nop
            0x48u, 0x8Du, 0x47u, 0x07u,     // lea rax, [rdi + 7]
            0x48u, 0x83u, 0xC4u, 0x08u,     // add rsp, 0x08
            0x5Du,                          // pop rbp
            0x5Bu,                          // pop rbx
            0x41u, 0x5Cu,                   // pop r12
            0x41u, 0x5Du,                   // pop r13
            0x41u, 0x5Eu,                   // pop r14
            0x41u, 0x5Fu,                   // pop r15
            0xC3u,                          // ret
        };
        constexpr std::size_t patch_len = 16u;

        const long raw_page = sysconf(_SC_PAGESIZE);
        const std::size_t page_size = (raw_page > 0) ? static_cast<std::size_t>(raw_page) : 4096u;

        void* code_page = mmap(nullptr,
                               page_size,
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS,
                               -1,
                               0);
        EXPECT(code_page != MAP_FAILED);
        if (code_page != MAP_FAILED) {
            struct PageGuard {
                void* ptr;
                std::size_t size;
                ~PageGuard()
                {
                    if (ptr != nullptr && ptr != MAP_FAILED)
                        (void)munmap(ptr, size);
                }
            } page_guard{code_page, page_size};

            std::memcpy(code_page, synthetic_code, sizeof(synthetic_code));
            EXPECT(mprotect(code_page, page_size, PROT_READ | PROT_EXEC) == 0);
            __builtin___clear_cache(static_cast<char*>(code_page),
                                    static_cast<char*>(code_page) + sizeof(synthetic_code));

            const SyntheticTargetFn target_fn = ptr_to_synthetic_fn(code_page);
            EXPECT(target_fn(10) == 17);
            EXPECT(target_fn(-7) == 0);

            g_published_trampoline.store(nullptr, std::memory_order_release);
            g_detour_calls.store(0, std::memory_order_relaxed);
            g_null_trampoline_observations.store(0, std::memory_order_relaxed);

            vise::linux_preload::LinuxInlineHook hook;
            std::string err = "stale";
            const std::span<const uint8_t> expected_prologue(synthetic_code, patch_len);
            EXPECT(hook.install(code_page,
                                synthetic_fn_to_ptr(&synthetic_detour_add_100),
                                expected_prologue,
                                patch_len,
                                &err,
                                &g_published_trampoline));
            EXPECT(err.empty());
            EXPECT(hook.installed());
            EXPECT(hook.trampoline() != nullptr);
            EXPECT(g_published_trampoline.load(std::memory_order_acquire) == hook.trampoline());

            // Detour uses the atomically published trampoline with no post-install store.
            EXPECT(target_fn(10) == 117);
            EXPECT(target_fn(35) == 142);
            EXPECT(g_detour_calls.load(std::memory_order_relaxed) == 2);
            EXPECT(g_null_trampoline_observations.load(std::memory_order_relaxed) == 0);

            EXPECT(hook.uninstall());
            g_published_trampoline.store(nullptr, std::memory_order_release);
            EXPECT(std::memcmp(code_page, synthetic_code, sizeof(synthetic_code)) == 0);
            EXPECT(target_fn(10) == 17);
        }
    }

    // 2. Target patching failure (mprotect EACCES on read-only MAP_SHARED page)
    //    clears out_trampoline back to nullptr.
    {
        const int fd = open("/proc/self/exe", O_RDONLY);
        EXPECT(fd >= 0);
        if (fd >= 0) {
            const long raw_page = sysconf(_SC_PAGESIZE);
            const std::size_t page_size =
                (raw_page > 0) ? static_cast<std::size_t>(raw_page) : 4096u;
            void* ro_map = mmap(nullptr, page_size, PROT_READ, MAP_SHARED, fd, 0);
            (void)close(fd);
            EXPECT(ro_map != MAP_FAILED);
            if (ro_map != MAP_FAILED) {
                struct RoGuard {
                    void* ptr;
                    std::size_t size;
                    ~RoGuard()
                    {
                        if (ptr != nullptr && ptr != MAP_FAILED)
                            (void)munmap(ptr, size);
                    }
                } ro_guard{ro_map, page_size};

                std::array<uint8_t, 16> expected_prologue{};
                std::memcpy(expected_prologue.data(), ro_map, expected_prologue.size());

                std::atomic<void*> rollback_trampoline{
                    reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234u))};
                vise::linux_preload::LinuxInlineHook hook;
                std::string err;
                EXPECT(!hook.install(ro_map,
                                     synthetic_fn_to_ptr(&synthetic_detour_add_100),
                                     expected_prologue,
                                     expected_prologue.size(),
                                     &err,
                                     &rollback_trampoline));
                EXPECT(!err.empty());
                EXPECT(!hook.installed());
                EXPECT(hook.trampoline() == nullptr);
                EXPECT(rollback_trampoline.load(std::memory_order_acquire) == nullptr);
            }
        }
    }
#endif // VISE_TEST_LINUX_X64
}


#if defined(__linux__) && defined(__x86_64__)

using LiveTargetFn = int (*)(int);

LiveTargetFn g_live_trampoline = nullptr;
int g_live_detour_calls = 0;

int live_detour_add100(int value)
{
    ++g_live_detour_calls;
    if (g_live_trampoline != nullptr)
        return g_live_trampoline(value) + 100;
    return -1;
}

template <typename Dst, typename Src>
Dst bit_cast_ptr(Src src) noexcept
{
    static_assert(sizeof(Dst) == sizeof(Src));
    Dst dst{};
    std::memcpy(&dst, &src, sizeof(dst));
    return dst;
}

std::optional<vise::linux_preload::ProcMapEntry> find_live_map_entry(uint64_t addr)
{
    std::string maps_text;
    if (!vise::linux_preload::read_proc_self_maps(maps_text))
        return std::nullopt;
    for (const auto& entry : vise::linux_preload::parse_proc_maps(maps_text)) {
        if (entry.contains(addr, 1u))
            return entry;
    }
    return std::nullopt;
}

void test_live_x64_inline_hook_lifecycle()
{
    const long raw_page = sysconf(_SC_PAGESIZE);
    const std::size_t page_size = (raw_page > 0) ? static_cast<std::size_t>(raw_page) : 4096u;

    // Synthetic SysV x86_64 function: int fn(int x) { return x + 7; }
    // Bytes [0..4]:   add edi, 3; nop; nop        (5-byte boundary)
    // Bytes [5..15]:  add edi, 4; nop * 8         (16-byte boundary)
    // Bytes [16..18]: mov eax, edi; ret
    constexpr std::array<uint8_t, 19> stub_code{
        0x83u, 0xC7u, 0x03u, 0x90u, 0x90u,
        0x83u, 0xC7u, 0x04u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u,
        0x89u, 0xF8u, 0xC3u,
    };

    void* detour_ptr = bit_cast_ptr<void*>(&live_detour_add100);

    // 1. Single-page lifecycle: mismatch rejection, patch_len = 5 near-RIP relay,
    //    trampoline call, move ctor/assign on active hook, RAII restore, patch_len = 16.
    void* code_page = mmap(nullptr,
                           page_size,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS,
                           -1,
                           0);
    EXPECT(code_page != MAP_FAILED);
    if (code_page != MAP_FAILED) {
        std::memcpy(code_page, stub_code.data(), stub_code.size());
        EXPECT(mprotect(code_page, page_size, PROT_READ | PROT_EXEC) == 0);
        __builtin___clear_cache(static_cast<char*>(code_page),
                                static_cast<char*>(code_page) + stub_code.size());

        auto target_fn = bit_cast_ptr<LiveTargetFn>(code_page);
        EXPECT(target_fn(10) == 17);

        // Prologue mismatch must be rejected without modifying target bytes.
        {
            std::array<uint8_t, 5> bad_prologue{};
            std::memcpy(bad_prologue.data(), stub_code.data(), bad_prologue.size());
            bad_prologue[0] ^= 0xFFu;

            vise::linux_preload::LinuxInlineHook hook;
            std::string err;
            EXPECT(!hook.install(code_page, detour_ptr, bad_prologue, 5u, &err));
            EXPECT(!err.empty());
            EXPECT(!hook.installed());
            EXPECT(hook.trampoline() == nullptr);
            EXPECT(std::memcmp(code_page, stub_code.data(), stub_code.size()) == 0);
            EXPECT(target_fn(10) == 17);
        }

        // Active hook with patch_len = 5 (5-byte near-RIP relay), move ctor/assign, RAII restore.
        g_live_detour_calls = 0;
        g_live_trampoline = nullptr;
        {
            vise::linux_preload::LinuxInlineHook hook;
            std::string err;
            const std::span<const uint8_t> expected5(stub_code.data(), 5u);
            EXPECT(hook.install(code_page, detour_ptr, expected5, 5u, &err));
            EXPECT(err.empty());
            EXPECT(hook.installed());
            EXPECT(hook.used_near_relay());
            EXPECT(hook.trampoline() != nullptr);
            EXPECT(static_cast<const uint8_t*>(code_page)[0] == 0xE9u);

            g_live_trampoline = bit_cast_ptr<LiveTargetFn>(hook.trampoline());
            EXPECT(g_live_trampoline(10) == 17);
            EXPECT(g_live_detour_calls == 0);
            EXPECT(target_fn(10) == 117);
            EXPECT(g_live_detour_calls == 1);

            // Move construction transfers ownership cleanly while hook remains live.
            vise::linux_preload::LinuxInlineHook moved_ctor(std::move(hook));
            EXPECT(!hook.installed() && hook.trampoline() == nullptr && !hook.used_near_relay());
            EXPECT(moved_ctor.installed() && moved_ctor.used_near_relay());
            EXPECT(target_fn(20) == 127);
            EXPECT(g_live_detour_calls == 2);

            // Move assignment transfers ownership cleanly while hook remains live.
            vise::linux_preload::LinuxInlineHook moved_assign;
            moved_assign = std::move(moved_ctor);
            EXPECT(!moved_ctor.installed() && moved_ctor.trampoline() == nullptr);
            EXPECT(moved_assign.installed() && moved_assign.used_near_relay());
            EXPECT(target_fn(30) == 137);
            EXPECT(g_live_detour_calls == 3);
        }
        // Scope exit triggers RAII uninstall and restores exact original bytes.
        g_live_trampoline = nullptr;
        EXPECT(std::memcmp(code_page, stub_code.data(), stub_code.size()) == 0);
        EXPECT(target_fn(10) == 17);
        EXPECT(g_live_detour_calls == 3);

        // Active hook with patch_len = 16 (5-byte near-RIP relay + 11 NOPs).
        g_live_detour_calls = 0;
        {
            vise::linux_preload::LinuxInlineHook hook16;
            std::string err;
            const std::span<const uint8_t> expected16(stub_code.data(), 16u);
            EXPECT(hook16.install(code_page, detour_ptr, expected16, 16u, &err));
            EXPECT(err.empty());
            EXPECT(hook16.installed());
            EXPECT(hook16.used_near_relay());
            EXPECT(hook16.trampoline() != nullptr);

            const auto* patched = static_cast<const uint8_t*>(code_page);
            EXPECT(patched[0] == 0xE9u);
            for (std::size_t i = 5u; i < 16u; ++i)
                EXPECT(patched[i] == 0x90u);

            g_live_trampoline = bit_cast_ptr<LiveTargetFn>(hook16.trampoline());
            EXPECT(g_live_trampoline(10) == 17);
            EXPECT(target_fn(10) == 117);
            EXPECT(g_live_detour_calls == 1);

            EXPECT(hook16.uninstall());
            EXPECT(!hook16.installed());
            EXPECT(hook16.trampoline() == nullptr);
        }
        g_live_trampoline = nullptr;
        EXPECT(std::memcmp(code_page, stub_code.data(), stub_code.size()) == 0);
        EXPECT(target_fn(10) == 17);

        (void)munmap(code_page, page_size);
    }

    // 2. Two-page straddling patch across distinct r-xp (page 0) and rwxp (page 1) pages.
    void* two_pages = mmap(nullptr,
                           page_size * 2u,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS,
                           -1,
                           0);
    EXPECT(two_pages != MAP_FAILED);
    if (two_pages != MAP_FAILED) {
        auto* base_bytes = static_cast<uint8_t*>(two_pages);
        uint8_t* straddle_ptr = base_bytes + page_size - 4u;
        std::memcpy(straddle_ptr, stub_code.data(), stub_code.size());

        EXPECT(mprotect(base_bytes, page_size, PROT_READ | PROT_EXEC) == 0);
        EXPECT(mprotect(base_bytes + page_size, page_size, PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
        __builtin___clear_cache(reinterpret_cast<char*>(straddle_ptr),
                                reinterpret_cast<char*>(straddle_ptr + stub_code.size()));

        const auto page0_addr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(base_bytes));
        const auto page1_addr = page0_addr + page_size;

        auto verify_distinct_prots = [&]() {
            const auto p0 = find_live_map_entry(page0_addr);
            const auto p1 = find_live_map_entry(page1_addr);
            EXPECT(p0.has_value() && p1.has_value());
            if (p0.has_value())
                EXPECT(p0->readable && !p0->writable && p0->executable);
            if (p1.has_value())
                EXPECT(p1->readable && p1->writable && p1->executable);
        };

        verify_distinct_prots();

        auto straddle_fn = bit_cast_ptr<LiveTargetFn>(static_cast<void*>(straddle_ptr));
        EXPECT(straddle_fn(10) == 17);

        g_live_detour_calls = 0;
        g_live_trampoline = nullptr;
        {
            vise::linux_preload::LinuxInlineHook hook;
            std::string err;
            const std::span<const uint8_t> expected16(stub_code.data(), 16u);
            EXPECT(hook.install(straddle_ptr, detour_ptr, expected16, 16u, &err));
            EXPECT(err.empty());
            EXPECT(hook.installed());
            EXPECT(hook.trampoline() != nullptr);

            // Both pages must preserve their distinct original protections after install().
            verify_distinct_prots();

            g_live_trampoline = bit_cast_ptr<LiveTargetFn>(hook.trampoline());
            EXPECT(g_live_trampoline(10) == 17);
            EXPECT(straddle_fn(10) == 117);
            EXPECT(g_live_detour_calls == 1);

            EXPECT(hook.uninstall());
            EXPECT(!hook.installed());
        }
        g_live_trampoline = nullptr;

        // Both pages must preserve their distinct original protections after uninstall().
        verify_distinct_prots();
        EXPECT(std::memcmp(straddle_ptr, stub_code.data(), stub_code.size()) == 0);
        EXPECT(straddle_fn(10) == 17);

        (void)munmap(two_pages, page_size * 2u);
    }
}

#endif // defined(__linux__) && defined(__x86_64__)

void test_hardening_regressions()
{
    // 1. LinuxInlineHook::install() rejects self-hook, overlapping detour inside
    //    [target, target + patch_len), and 64-bit address wraparound.
    {
        vise::linux_preload::LinuxInlineHook hook;
        std::array<uint8_t, 16> code{};
        code.fill(0x90u);
        const std::span<const uint8_t> expected8(code.data(), 8u);
        std::string err;

        // target == detour
        EXPECT(!hook.install(code.data(), code.data(), expected8, 8u, &err));
        EXPECT(!err.empty());
        EXPECT(!hook.installed());

        // detour inside [target, target + patch_len)
        err.clear();
        EXPECT(!hook.install(code.data(), code.data() + 1u, expected8, 8u, &err));
        EXPECT(!err.empty());
        EXPECT(!hook.installed());

        err.clear();
        EXPECT(!hook.install(code.data(), code.data() + 7u, expected8, 8u, &err));
        EXPECT(!err.empty());
        EXPECT(!hook.installed());

        // target address wraparound (UINT64_MAX - 4 + 8 wraps 64-bit address space)
        err.clear();
        void* const wrapping_target = reinterpret_cast<void*>(
            static_cast<std::uintptr_t>(std::numeric_limits<uint64_t>::max() - 4u));
        EXPECT(!hook.install(wrapping_target, code.data(), expected8, 8u, &err));
        EXPECT(!err.empty());
        EXPECT(!hook.installed());
    }

    // 2. find_near_rip_gap() handles high-address lo_bound saturation without wrapping.
    {
        const std::vector<vise::linux_preload::ProcMapEntry> empty_maps;
        const uint64_t near_max = std::numeric_limits<uint64_t>::max() - 0x200ULL;
        EXPECT(!vise::linux_preload::find_near_rip_gap(
                    empty_maps, near_max, 4096u, 4096u, 0x100ULL)
                    .has_value());
    }

    // 3. find_mapped_pe_in_maps() rejects a zero-base mapping even with valid PE64 bytes.
    {
        constexpr uint32_t img_size = 0x4000u;
        constexpr uint32_t ts = 0x6AF783D4u;
        const auto pe_bytes = build_synthetic_pe64(img_size, ts, 0x2000u, 24u);

        vise::core::Profile profile{};
        profile.build = "1.0.2.1";
        profile.executable = "game_scarlett_master.exe";
        profile.pe_image_size = img_size;
        profile.coff_timestamp = ts;

        const std::vector<vise::linux_preload::ProcMapEntry> zero_base_maps = {
            vise::linux_preload::ProcMapEntry{
                0u, img_size, true, false, true, true, 0u, 0u, 0u, 0u, ""},
        };
        SyntheticMemorySpace space{};
        space.regions.push_back({0u, pe_bytes.data(), pe_bytes.size()});

        EXPECT(!vise::linux_preload::find_mapped_pe_in_maps(
                    zero_base_maps, profile, &SyntheticMemorySpace::read, &space)
                    .has_value());
    }

    // 4. parse_pe64_pdata_directory() rejects .pdata RVA overlapping PE headers.
    {
        // Headers end at 0x80 + 4 + 20 + 240 = 0x188; placing .pdata at 0x100 overlaps headers.
        const auto overlap_img = build_synthetic_pe64(0x4000u, 0x6AF783D4u, 0x100u, 24u);
        EXPECT(!vise::linux_preload::parse_pe64_pdata_directory(overlap_img).has_value());
        EXPECT(vise::linux_preload::scan_pdata_natives(overlap_img).empty());
    }

    // 5. scan_pdata_natives() skips RUNTIME_FUNCTION entries with inverted end_address
    //    (end_address != 0 && end_address <= begin_address) while keeping valid entries.
    {
        constexpr uint32_t img_size = 0x6000u;
        constexpr uint32_t pdata_rva = 0x1000u;
        constexpr uint32_t pdata_size =
            static_cast<uint32_t>(3u * sizeof(vise::linux_preload::PeRuntimeFunction));
        auto img = build_synthetic_pe64(img_size, 0x6AF783D4u, pdata_rva, pdata_size);

        const auto write_stub = [&](uint32_t rva, uint64_t hash) {
            const uint8_t stub[] = {0x83u, 0x79u, 0x10u, 0x00u, 0x78u, 0x06u};
            std::memcpy(img.data() + rva, stub, sizeof(stub));
            img[rva + 12u] = 0x48u;
            img[rva + 13u] = 0xB8u;
            write_le<uint64_t>(img, rva + 14u, hash);
        };

        constexpr uint32_t bad_equal_rva = 0x2000u;
        constexpr uint32_t bad_inverted_rva = 0x2100u;
        constexpr uint32_t good_rva = 0x2200u;
        constexpr uint64_t good_hash = 0xCAFEBABE11223344ULL;

        write_stub(bad_equal_rva, 0x1111111111111111ULL);
        write_stub(bad_inverted_rva, 0x2222222222222222ULL);
        write_stub(good_rva, good_hash);

        const std::array<vise::linux_preload::PeRuntimeFunction, 3> rfs{{
            {bad_equal_rva, bad_equal_rva, 0x4000u},            // end == begin -> invalid
            {bad_inverted_rva, bad_inverted_rva - 4u, 0x4000u}, // end < begin  -> invalid
            {good_rva, good_rva + 0x20u, 0x4000u},              // valid
        }};
        std::memcpy(img.data() + pdata_rva, rfs.data(), sizeof(rfs));

        const auto found = vise::linux_preload::scan_pdata_natives(img);
        EXPECT(found.size() == 1u);
        if (found.size() == 1u) {
            EXPECT(found[0].rva == good_rva);
            EXPECT(found[0].hash == good_hash);
        }
    }
}

} // namespace

int main()
{
    test_proc_maps_parsing();
    test_reject_rw_heap_and_match_executable_pe64();
    test_pdata_scanner_and_hash_extraction();
    test_inline_hook_portable_helpers();
    test_proc_maps_edge_cases();
    test_pdata_scanner_edge_cases();
    test_inline_hook_edge_cases();
    test_inline_hook_atomic_trampoline_publication();
    test_hardening_regressions();
#if defined(__linux__) && defined(__x86_64__)
    test_live_x64_inline_hook_lifecycle();
#endif

    if (g_failures != 0) {
        std::fprintf(stderr, "vise_linux_portability_tests: %d failure(s)\n", g_failures);
        return 1;
    }

    std::printf("vise_linux_portability_tests: all checks passed\n");
    return 0;
}
