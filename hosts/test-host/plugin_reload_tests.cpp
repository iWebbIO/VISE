#include <vise/offline_plugin_manager.hpp>

#include "fixtures.hpp"
#include "reload_fixtures.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string_view>
#include <vector>

#ifndef _WIN32
#  include <unistd.h>
#endif
#if defined(__linux__)
#  include <elf.h>
#endif

namespace {

using namespace std::chrono_literals;
using namespace vise::offline;
namespace fs = std::filesystem;

#ifdef _WIN32
constexpr auto extension = u8".asi";
constexpr const char* bridges[] = {"vise-menu.asi", "vise-luau.asi", "vise-vfs.asi", "vise-mnk.asi"};
#else
constexpr auto extension = u8".so";
constexpr const char* bridges[] = {"libvise-menu.so", "libvise-luau.so", "libvise-vfs.so", "libvise-mnk.so"};
#endif

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return false; \
} } while (false)

class TempDir {
public:
    TempDir()
    {
#ifdef _WIN32
        const auto pid = GetCurrentProcessId();
#else
        const auto pid = getpid();
#endif
        const auto stamp = PluginManager::Clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                ("vise-reload-" + std::to_string(pid) + "-" + std::to_string(stamp));
        fs::create_directory(path_);
    }

    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    fs::path plugin(std::string_view stem) const
    {
        auto file = path_ / stem;
        file += extension;
        return file;
    }

    const fs::path& path() const { return path_; }
    fs::path hot() const { return path_ / ".vise-hot"; }

private:
    fs::path path_;
};

struct Logs {
    static void capture(void* context, vise_log_level_t level, vise_str_view_t msg) noexcept
    {
        auto& logs = *static_cast<Logs*>(context);
        try {
            logs.messages.emplace_back(msg.data, msg.len);
            if (level == VISE_LOG_WARN)
                ++logs.warnings;
        } catch (...) {
            std::terminate();
        }
    }

    std::size_t count(std::string_view message) const
    {
        return static_cast<std::size_t>(std::count(messages.begin(), messages.end(), message));
    }

    std::vector<std::string> messages;
    unsigned warnings = 0;
};

bool copy(const char8_t* fixture, const fs::path& target)
{
    return fs::copy_file(fixture, target, fs::copy_options::overwrite_existing);
}

bool resident(const fs::path& path)
{
#ifdef _WIN32
    return GetModuleHandleW(path.c_str()) != nullptr;
#else
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (!handle)
        return false;
    dlclose(handle);
    return true;
#endif
}

std::vector<fs::path> shadows(const TempDir& temp)
{
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(temp.hot()))
        paths.push_back(entry.path());
    return paths;
}

bool break_binary_machine(const fs::path& path)
{
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
#ifdef _WIN32
    int32_t pe_offset = 0;
    file.seekg(0x3c);
    file.read(reinterpret_cast<char*>(&pe_offset), sizeof(pe_offset));
    file.seekp(static_cast<std::streamoff>(pe_offset) + 4);
#else
    file.seekp(18); // ELF e_machine
#endif
    file.put(0).put(0);
    return file.good();
}

#if defined(__linux__)
bool patch_elf_dynamic_entry(const fs::path& path, Elf64_Sxword tag, uint64_t new_value)
{
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    Elf64_Ehdr elf{};
    if (!file.read(reinterpret_cast<char*>(&elf), sizeof(elf)))
        return false;
    for (uint16_t i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr phdr{};
        file.seekg(static_cast<std::streamoff>(elf.e_phoff + uint64_t{i} * sizeof(phdr)));
        if (!file.read(reinterpret_cast<char*>(&phdr), sizeof(phdr)))
            return false;
        if (phdr.p_type != PT_DYNAMIC)
            continue;
        for (uint64_t pos = 0; pos < phdr.p_filesz / sizeof(Elf64_Dyn); ++pos) {
            const auto offset = phdr.p_offset + pos * sizeof(Elf64_Dyn);
            Elf64_Dyn dyn{};
            file.seekg(static_cast<std::streamoff>(offset));
            if (!file.read(reinterpret_cast<char*>(&dyn), sizeof(dyn)))
                return false;
            if (dyn.d_tag == DT_NULL)
                return false;
            if (dyn.d_tag == tag) {
                dyn.d_un.d_val = new_value;
                file.seekp(static_cast<std::streamoff>(offset));
                file.write(reinterpret_cast<const char*>(&dyn), sizeof(dyn));
                return file.good();
            }
        }
    }
    return false;
}

bool patch_elf_gnu_hash_header(const fs::path& path, std::size_t field_index, uint32_t new_value)
{
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    Elf64_Ehdr elf{};
    if (!file.read(reinterpret_cast<char*>(&elf), sizeof(elf)))
        return false;
    std::vector<Elf64_Phdr> phdrs(elf.e_phnum);
    Elf64_Phdr dynamic{};
    bool has_dynamic = false;
    for (std::size_t i = 0; i < phdrs.size(); ++i) {
        file.seekg(static_cast<std::streamoff>(elf.e_phoff + i * sizeof(Elf64_Phdr)));
        if (!file.read(reinterpret_cast<char*>(&phdrs[i]), sizeof(Elf64_Phdr)))
            return false;
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dynamic = phdrs[i];
            has_dynamic = true;
        }
    }
    if (!has_dynamic)
        return false;
    uint64_t gnu_hash_vaddr = 0;
    for (uint64_t pos = 0; pos < dynamic.p_filesz / sizeof(Elf64_Dyn); ++pos) {
        Elf64_Dyn dyn{};
        file.seekg(static_cast<std::streamoff>(dynamic.p_offset + pos * sizeof(dyn)));
        if (!file.read(reinterpret_cast<char*>(&dyn), sizeof(dyn)))
            return false;
        if (dyn.d_tag == DT_NULL)
            break;
        if (dyn.d_tag == DT_GNU_HASH) {
            gnu_hash_vaddr = dyn.d_un.d_ptr;
            break;
        }
    }
    if (gnu_hash_vaddr == 0)
        return false;
    for (const auto& seg : phdrs) {
        if (seg.p_type != PT_LOAD || gnu_hash_vaddr < seg.p_vaddr)
            continue;
        const auto delta = gnu_hash_vaddr - seg.p_vaddr;
        if (delta >= seg.p_filesz)
            continue;
        const auto base = seg.p_offset + delta;
        std::array<uint32_t, 4> header{};
        file.seekg(static_cast<std::streamoff>(base));
        if (!file.read(reinterpret_cast<char*>(header.data()), sizeof(header)))
            return false;
        header[field_index] = new_value;
        file.seekp(static_cast<std::streamoff>(base));
        file.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
        return file.good();
    }
    return false;
}
#endif

#ifdef _WIN32
bool write_pe_with_short_tail_export(const fs::path& target)
{
    constexpr uint32_t header_size = 0x200u;
    constexpr uint32_t section_rva = 0x1000u;
    constexpr uint32_t section_raw = 0x200u;
    constexpr uint32_t export_dir_size = sizeof(IMAGE_EXPORT_DIRECTORY);
    constexpr uint32_t names_rva = section_rva + export_dir_size;
    constexpr uint32_t name_str_rva = names_rva + sizeof(DWORD);
    // Place a 2-byte export name ("z\0") at the very end of the section raw data.
    constexpr uint32_t section_raw_size = export_dir_size + sizeof(DWORD) + 2u;

    std::vector<uint8_t> image(section_raw + section_raw_size, 0u);

    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    std::memcpy(image.data(), &dos, sizeof(dos));

    IMAGE_NT_HEADERS64 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt.FileHeader.NumberOfSections = 1;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt.OptionalHeader.SizeOfHeaders = header_size;
    nt.OptionalHeader.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress = section_rva;
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size = section_raw_size;
    std::memcpy(image.data() + dos.e_lfanew, &nt, sizeof(nt));

    IMAGE_SECTION_HEADER sec{};
    std::memcpy(sec.Name, ".edata", 6);
    sec.Misc.VirtualSize = section_raw_size;
    sec.VirtualAddress = section_rva;
    sec.SizeOfRawData = section_raw_size;
    sec.PointerToRawData = section_raw;
    const auto sec_off = static_cast<std::size_t>(dos.e_lfanew) +
                         offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                         nt.FileHeader.SizeOfOptionalHeader;
    std::memcpy(image.data() + sec_off, &sec, sizeof(sec));

    IMAGE_EXPORT_DIRECTORY exp{};
    exp.NumberOfNames = 1;
    exp.AddressOfNames = names_rva;
    std::memcpy(image.data() + section_raw, &exp, sizeof(exp));

    const DWORD name_rva_val = name_str_rva;
    std::memcpy(image.data() + section_raw + export_dir_size, &name_rva_val, sizeof(name_rva_val));
    image[section_raw + export_dir_size + sizeof(DWORD)] = static_cast<uint8_t>('z');
    image[section_raw + export_dir_size + sizeof(DWORD) + 1u] = 0u;

    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    return out.good();
}
#endif

bool test_swap()
{
    const TempDir temp;
    const auto source = temp.plugin("rebuild");
    fs::create_directory(temp.hot());
    auto stale = temp.hot() / "stale.17.2147483647";
    stale += extension;
    CHECK(copy(reload_old, stale));
    CHECK(copy(reload_old, source));

    Logs logs;
    Core core(&Logs::capture, &logs, true);
    std::mutex dispatch_mutex;
    PluginManager manager(core, {.shadow_copy = true, .extension = extension,
                                 .dispatch_mutex = &dispatch_mutex});
    CHECK(manager.load_directory(temp.path()).loaded == 1u);
    CHECK(!fs::exists(stale));
    const auto initial_shadows = shadows(temp);
    CHECK(initial_shadows.size() == 1u);
    const auto& old_shadow = initial_shadows.front();
    CHECK(!resident(source) && resident(old_shadow));
    const auto dispatch = [&] {
        const std::lock_guard lock(dispatch_mutex);
        return core.dispatch(0.1) == VISE_OK && core.dispatch_ui() == VISE_OK;
    };

    CHECK(copy(reload_new, source));
    {
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        CHECK(static_cast<bool>(output << "incomplete binary"));
    }
    CHECK(manager.reload_plugin(source).error == PluginLoadError::module_load_failed);
    CHECK(copy(missing_export_fixture, source));
    CHECK(manager.reload_plugin("rebuild").missing_export == "vise_plugin_init");
    CHECK(copy(reload_new, source));
    CHECK(break_binary_machine(source));
    const auto rejected_module = manager.reload_plugin(source);
    CHECK(rejected_module.error == PluginLoadError::module_load_failed);
    CHECK(logs.warnings == 3u && shadows(temp) == initial_shadows);
    CHECK(dispatch());
    CHECK(logs.count("reload tick old") == 1u && logs.count("reload ui old") == 1u);
    CHECK(logs.count("reload stop old") == 0u && resident(old_shadow));

    CHECK(copy(reload_new, source));
    CHECK(manager.reload_plugin(source).status == VISE_OK);
    const auto stopped = std::find(logs.messages.begin(), logs.messages.end(), "reload stop old");
    const auto started = std::find(logs.messages.begin(), logs.messages.end(), "reload init new");
    CHECK(stopped < started && started != logs.messages.end());
    CHECK(core.ui_count() == 1u);
    CHECK(dispatch());
    CHECK(logs.count("reload tick old") == 1u && logs.count("reload ui old") == 1u);
    CHECK(logs.count("reload tick new") == 1u && logs.count("reload ui new") == 1u);
    CHECK(resident(old_shadow) && shadows(temp).size() == 2u);

    CHECK(copy(rejected_fixture, source));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::init_failed);
    CHECK(manager.loaded_count() == 0u && core.ui_count() == 0u);
    CHECK(dispatch() && logs.count("rejected fixture tick") == 0u);
    CHECK(logs.count("reload stop new") == 1u);
    CHECK(copy(reload_new, source));
    CHECK(manager.reload_plugin(source).status == VISE_OK);
    CHECK(dispatch());
    CHECK(logs.count("reload tick new") == 2u && logs.count("reload ui new") == 2u);

    manager.unload_all();
    CHECK(!resident(old_shadow) && shadows(temp).empty());
    CHECK(dispatch() && logs.count("reload tick new") == 2u && core.ui_count() == 0u);
    return true;
}

bool test_settle()
{
    const TempDir temp;
    const auto source = temp.plugin("watched");
    const auto plain = temp.plugin("plain");
    CHECK(copy(reload_old, source));
    CHECK(copy(missing_export_fixture, plain));
    for (const auto* bridge : bridges)
        CHECK(copy(reload_old, temp.path() / bridge));
    fs::create_directory(temp.path() / ".hidden");
    CHECK(copy(reload_new, temp.path() / ".hidden" / source.filename()));

    Logs logs;
    Core core(&Logs::capture, &logs, true);
    PluginManager manager(core, {.watch = true, .extension = extension});
    const auto report = manager.load_directory(temp.path());
    CHECK(report.loaded == 5u && report.plain.size() == 1u && report.failures.empty());
    CHECK(manager.counts().reloadable == 1u && shadows(temp).size() == 1u);
    CHECK(resident(plain));
    for (const auto* bridge : bridges) {
        CHECK(resident(temp.path() / bridge));
        CHECK(manager.reload_plugin(bridge).status == VISE_ERR_NOT_SUPPORTED);
    }
    CHECK(manager.reload_plugin("plain").status == VISE_ERR_NOT_SUPPORTED);

    {
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        CHECK(static_cast<bool>(output << "linking"));
    }
    const auto now = PluginManager::Clock::now();
    manager.poll(now);
    manager.poll(now + 200ms);
    CHECK(logs.warnings == 0u && logs.count("reload stop old") == 0u);
    CHECK(copy(reload_new, source));
    const auto drop = temp.plugin("dropped");
    CHECK(copy(reload_new, drop));
    const auto dropped_plain = temp.plugin("dropped-plain");
    CHECK(copy(missing_export_fixture, dropped_plain));
    manager.poll(now + 290ms);
    manager.poll(now + 580ms);
    CHECK(logs.count("reload init new") == 0u && logs.count("reload stop old") == 0u);
    manager.poll(now + 610ms);
    manager.poll(now + 1s);
    CHECK(logs.count("reload init new") == 2u && logs.count("reload stop old") == 1u);
    CHECK(logs.warnings == 0u && manager.loaded_count() == 6u && shadows(temp).size() == 3u);
    CHECK(!resident(dropped_plain) && manager.plain_names() == report.plain);

    manager.reload_all_eligible();
    CHECK(logs.count("reload init new") == 4u && logs.count("reload stop old") == 1u);
    CHECK(logs.count("reload stop new") == 2u && manager.loaded_count() == 6u);
    return true;
}

bool test_recovery()
{
    const TempDir temp;
    const auto source = temp.plugin("quarantined");
    CHECK(copy(reload_fault, source));

    Logs logs;
    Core core(&Logs::capture, &logs, true);
    PluginManager manager(core, {.shadow_copy = true, .extension = extension});
    CHECK(manager.load_directory(temp.path()).loaded == 1u);
    const auto fault_shadow = shadows(temp).front();
    using FixtureHost = const vise_host_api_v1* (VISE_CALL*)();
    const auto query_host = manager.find_loaded_symbol<FixtureHost>("vise_reload_fixture_host");
    CHECK(query_host != nullptr);
    const auto* old_host = query_host();
    CHECK(old_host != nullptr);

    CHECK(core.dispatch(0.1) == VISE_OK);
    CHECK(core.dispatch(0.1) == VISE_OK && core.dispatch_ui() == VISE_OK);
    CHECK(logs.count("reload tick fault") == 1u && logs.count("reload ui fault") == 0u);
    CHECK(core.ui_count() == 0u);
    CHECK(manager.counts().failed == 1u && manager.counts().reloadable == 1u);

    CHECK(copy(reload_new, source));
    manager.poll(PluginManager::Clock::now() + 1s);
    CHECK(manager.loaded_count() == 0u);
    CHECK(manager.reload_plugin(source.filename()).status == VISE_OK);
    CHECK(manager.loaded_count() == 1u && resident(fault_shadow));
    CHECK(core.dispatch(0.1) == VISE_OK && core.dispatch_ui() == VISE_OK);
    CHECK(logs.count("reload tick new") == 1u && logs.count("reload ui new") == 1u);
    CHECK(logs.count("reload stop fault") == 0u);

    manager.unload_all();
    CHECK(resident(fault_shadow));
    CHECK(shadows(temp) == std::vector{fault_shadow});
    int32_t supported = 1;
    CHECK(old_host->query_capability(old_host->ctx, {"overlay", 7}, &supported) == VISE_OK && !supported);
    return true;
}

bool test_hardening()
{
    const TempDir temp;
    const auto source = temp.plugin("hardened");
    {
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        CHECK(static_cast<bool>(output << "corrupt-at-boot"));
    }

    Logs logs;
    Core core(&Logs::capture, &logs, true);
    std::mutex dispatch_mutex;
    PluginManager manager(core, {.shadow_copy = true, .extension = extension,
                                 .dispatch_mutex = &dispatch_mutex});
    const auto boot_report = manager.load_directory(temp.path());
    CHECK(boot_report.loaded == 0u && boot_report.failures.size() == 1u);
    CHECK(manager.counts().failed == 1u && manager.counts().reloadable == 1u);

    // Replacing a failed-at-boot plugin and reloading all eligible plugins recovers it cleanly.
    CHECK(copy(reload_new, source));
    manager.reload_all_eligible();
    CHECK(manager.counts().loaded == 1u && manager.counts().failed == 0u &&
          manager.counts().reloadable == 1u);
    CHECK(core.dispatch(0.1) == VISE_OK && logs.count("reload tick new") == 1u);

    // Invalid UTF-8 in plugin_name must never throw and must return nullptr.
    using FixtureHost = const vise_host_api_v1* (VISE_CALL*)();
    CHECK(manager.find_loaded_symbol<FixtureHost>("vise_reload_fixture_host", "\xff\xfe.so") == nullptr);
    const auto valid_name = plugin_display_name(source);
    CHECK(manager.find_loaded_symbol<FixtureHost>("vise_reload_fixture_host", valid_name) != nullptr);

    const auto baseline_shadows = shadows(temp);
    CHECK(baseline_shadows.size() == 1u);

#if defined(__linux__)
    // Malformed ELF DT_SYMENT (both non-matching and explicit zero) must be rejected before shadow copying.
    CHECK(copy(reload_new, source));
    CHECK(patch_elf_dynamic_entry(source, DT_SYMENT, sizeof(Elf64_Sym) + 8u));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::module_load_failed);
    CHECK(shadows(temp) == baseline_shadows);

    CHECK(copy(reload_new, source));
    CHECK(patch_elf_dynamic_entry(source, DT_SYMENT, 0u));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::module_load_failed);
    CHECK(shadows(temp) == baseline_shadows);

    // Malformed ELF DT_GNU_HASH with bloom_count == 0 must be rejected.
    CHECK(copy(reload_new, source));
    CHECK(patch_elf_gnu_hash_header(source, 2u, 0u));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::module_load_failed);
    CHECK(shadows(temp) == baseline_shadows);

    // Malformed ELF DT_GNU_HASH with out-of-bounds bucket_count must be rejected.
    CHECK(copy(reload_new, source));
    CHECK(patch_elf_gnu_hash_header(source, 0u, 0x7fffffffu));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::module_load_failed);
    CHECK(shadows(temp) == baseline_shadows);
#elif defined(_WIN32)
    // Valid PE64 with a short export name ("z\0") at the very end of .edata must classify
    // as plain (missing_required_export on reload), not invalid (module_load_failed).
    CHECK(write_pe_with_short_tail_export(source));
    CHECK(manager.reload_plugin(source).error == PluginLoadError::missing_required_export);
    CHECK(shadows(temp) == baseline_shadows);
#endif

    // Active generation must remain healthy after rejected reloads.
    CHECK(core.dispatch(0.1) == VISE_OK && logs.count("reload tick new") == 2u);
    CHECK(manager.plain_names().empty());
    manager.unload_all();
    CHECK(shadows(temp).empty());
    return true;
}

} // namespace

int run_plugin_reload_test(std::string_view scenario)
{
    if (scenario == "swap")
        return test_swap() ? 0 : 1;
    if (scenario == "settle")
        return test_settle() ? 0 : 1;
    if (scenario == "recovery")
        return test_recovery() ? 0 : 1;
    if (scenario == "hardening")
        return test_hardening() ? 0 : 1;
    return 1;
}
