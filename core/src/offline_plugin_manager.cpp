#include <vise/offline_plugin_manager.hpp>

#include "plugin_binary.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <limits>
#include <system_error>

#ifndef _WIN32
#  include <cerrno>
#  include <signal.h>
#  include <unistd.h>
#endif

namespace vise::offline {
namespace {

constexpr auto settle_window = std::chrono::milliseconds(300);
std::atomic<uint64_t> next_generation{1};

std::u8string ascii_lower(std::u8string value)
{
    for (auto& ch : value) {
        if (ch >= u8'A' && ch <= u8'Z')
            ch = static_cast<char8_t>(ch - u8'A' + u8'a');
    }
    return value;
}

bool is_bridge(const std::filesystem::path& path)
{
    auto name = ascii_lower(path.filename().u8string());
    if (name.ends_with(u8".asi")) {
        name.resize(name.size() - 4);
    } else if (name.starts_with(u8"lib") && name.ends_with(u8".so")) {
        name = name.substr(3, name.size() - 6);
    } else {
        return false;
    }
    return name == u8"vise-menu" || name == u8"vise-luau" ||
           name == u8"vise-vfs" || name == u8"vise-mnk";
}

std::filesystem::path normalized_path(const std::filesystem::path& path)
{
    std::error_code ec;
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    return ec ? path : normalized;
}

bool same_name(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
{
#ifdef _WIN32
    return ascii_lower(lhs.u8string()) == ascii_lower(rhs.u8string());
#else
    return lhs == rhs;
#endif
}

PluginLoadDiagnostic error(const std::filesystem::path& path, PluginLoadError kind,
                           vise_status_t status, std::string reason)
{
    PluginLoadDiagnostic result{};
    result.error = kind;
    result.status = status;
    result.plugin_name = plugin_display_name(path);
    result.message = "plugin '" + result.plugin_name + "': " + std::move(reason);
    return result;
}

uint32_t process_id() noexcept
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<uint32_t>(getpid());
#endif
}

bool process_has_exited(uint32_t pid) noexcept
{
    if (pid == 0 || pid == process_id())
        return false;
#ifdef _WIN32
    const auto process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process)
        return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return exited;
#else
    if (pid > static_cast<uint32_t>(std::numeric_limits<pid_t>::max()))
        return false;
    return kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH;
#endif
}

bool stale_shadow(const std::filesystem::path& path)
{
    const auto ext = ascii_lower(path.extension().u8string());
    if (ext != u8".asi" && ext != u8".so")
        return false;
    const auto stem = path.stem();
    const auto generation_suffix = stem.stem().extension().u8string();
    if (generation_suffix.size() < 2 ||
        !std::all_of(generation_suffix.begin() + 1, generation_suffix.end(),
                     [](char8_t ch) { return ch >= u8'0' && ch <= u8'9'; })) {
        return false;
    }
    const auto pid_suffix = stem.extension().u8string();
    if (pid_suffix.size() < 2)
        return false;
    const auto* first = reinterpret_cast<const char*>(pid_suffix.data() + 1);
    const auto* last = first + pid_suffix.size() - 1;
    uint32_t pid = 0;
    const auto match = std::from_chars(first, last, pid);
    return match.ec == std::errc{} && match.ptr == last && process_has_exited(pid);
}

} // namespace

PluginManager::PluginManager(Core& core)
    : PluginManager(core, Options{})
{
}

PluginManager::PluginManager(Core& core, Options options)
    : core_(core), shadow_copy_(options.shadow_copy || options.watch), watch_(options.watch),
      extension_(options.extension), dispatch_mutex_(options.dispatch_mutex)
{
}

PluginManager::~PluginManager()
{
    unload_all();
}

std::unique_lock<std::mutex> PluginManager::lock_dispatch() const
{
    return dispatch_mutex_ ? std::unique_lock(*dispatch_mutex_) : std::unique_lock<std::mutex>{};
}

bool PluginManager::matches_filename(const std::filesystem::path& path, std::string_view utf8)
{
#ifdef _WIN32
    const auto* begin = reinterpret_cast<const char8_t*>(utf8.data());
    return ascii_lower(path.filename().u8string()) ==
           ascii_lower(std::u8string(begin, utf8.size()));
#else
    return path.filename().native() == utf8;
#endif
}

std::optional<PluginManager::FileStamp> PluginManager::file_stamp(const std::filesystem::path& path)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) || ec)
        return std::nullopt;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec)
        return std::nullopt;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec)
        return std::nullopt;
    return FileStamp{size, mtime};
}

std::vector<std::filesystem::path> PluginManager::scan(const std::filesystem::path& directory) const
{
    std::vector<std::filesystem::path> paths;
    std::error_code ec;
    // Only inspect immediate files. Shadow copies and all other subdirectories
    // stay outside the plugin search.
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code status_ec;
        if (ascii_lower(it->path().extension().u8string()) == extension_ &&
            std::filesystem::is_regular_file(it->symlink_status(status_ec))) {
            paths.push_back(it->path());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

PluginManager::LoadedPlugin* PluginManager::find_path(const std::filesystem::path& path)
{
    const auto found = std::find_if(plugins_.begin(), plugins_.end(), [&](const LoadedPlugin& plugin) {
        return same_name(plugin.path, path);
    });
    return found != plugins_.end() ? &*found : nullptr;
}

PluginManager::LoadedPlugin& PluginManager::add_plugin(const std::filesystem::path& path)
{
    return plugins_.emplace_back(LoadedPlugin{path, plugin_display_name(path), is_bridge(path),
                                             false, nullptr});
}

std::filesystem::path PluginManager::shadow_directory(const std::filesystem::path& plugins_dir)
{
    const auto directory = plugins_dir / ".vise-hot";
    if (std::find(cleaned_directories_.begin(), cleaned_directories_.end(), directory) !=
        cleaned_directories_.end()) {
        return directory;
    }
    cleaned_directories_.push_back(directory);
    std::error_code ec;
    if (std::filesystem::is_directory(std::filesystem::symlink_status(directory, ec))) {
        for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end;
             it.increment(ec)) {
            std::error_code file_ec;
            if (std::filesystem::is_regular_file(it->symlink_status(file_ec)) &&
                stale_shadow(it->path())) {
                std::filesystem::remove(it->path(), file_ec);
            }
        }
    }
    return directory;
}

PluginLoadDiagnostic PluginManager::load(LoadedPlugin& plugin, bool use_shadow, bool allow_plain,
                                         const std::optional<FileStamp>& stamp)
{
    using detail::PluginBinary;
    using enum PluginLoadError;
    const auto& source = plugin.path;
    auto target = source;
    bool shadow = false;
    bool plain = false;
    if (use_shadow) {
        const auto binary = detail::inspect_plugin_binary(source);
        if (binary == PluginBinary::unreadable)
            return error(source, source_busy, VISE_ERR_UNAVAILABLE, "cannot open for shared read");
        if (binary == PluginBinary::invalid)
            return error(source, module_load_failed, VISE_ERR_UNAVAILABLE, "invalid native binary");
        plain = binary == PluginBinary::plain;
        if (plain && !allow_plain) {
            auto result = error(source, missing_required_export, VISE_ERR_NOT_FOUND,
                                "missing required export 'vise_plugin_init'");
            result.missing_export = "vise_plugin_init";
            return result;
        }

        if (!plain) {
            const auto directory = shadow_directory(source.parent_path());
            std::error_code ec;
            std::filesystem::create_directory(directory, ec);
            if (ec || !std::filesystem::is_directory(std::filesystem::symlink_status(directory, ec)))
                return error(source, module_load_failed, VISE_ERR_UNAVAILABLE,
                             "cannot use the .vise-hot shadow directory");

            do {
                const auto generation = next_generation.fetch_add(1, std::memory_order_relaxed);
                auto filename = source.stem();
                filename += "." + std::to_string(generation) + "." + std::to_string(process_id());
                filename += source.extension();
                target = directory / filename;
                ec.clear();
                std::filesystem::copy_file(source, target, std::filesystem::copy_options::none, ec);
            } while (ec == std::errc::file_exists);
            const auto discard_copy = [&target]() {
                std::error_code ignored;
                std::filesystem::remove(target, ignored);
            };
            if (ec) {
                discard_copy();
                return error(source, module_load_failed, VISE_ERR_UNAVAILABLE,
                             "could not copy to .vise-hot (" + ec.message() + ")");
            }
            if (!stamp || stamp != file_stamp(source)) {
                discard_copy();
                return error(source, source_busy, VISE_ERR_UNAVAILABLE, "file changed during copy");
            }
            if (detail::inspect_plugin_binary(target) != PluginBinary::sdk) {
                discard_copy();
                return error(source, module_load_failed, VISE_ERR_UNAVAILABLE,
                             "shadow copy has an invalid header or lacks 'vise_plugin_init'");
            }
            shadow = true;
        }
    }

    auto module = std::make_unique<OfflineModule>(target, shadow);
    if (!module->loaded())
        return make_load_error(*module, source);
    const auto entry = plain ? nullptr : module->own_symbol<vise_plugin_entry_fn>("vise_plugin_init");
    if (!entry && (!allow_plain || shadow))
        return make_missing_export_error(*module, "vise_plugin_init", source);

    const auto shutdown = entry ? module->own_symbol<vise_plugin_shutdown_fn>("vise_plugin_shutdown")
                                : nullptr;
    auto candidate = std::make_unique<Generation>(core_, std::move(module));
    if (plugin.generation)
        retired_modules_.reserve(retired_modules_.size() + 1);

    // Native loading and export verification are complete. Serialize only the
    // session handover with tick and UI dispatch.
    const auto lock = lock_dispatch();
    if (plugin.generation) {
        plugin.generation->session.stop();
        retired_modules_.push_back(std::move(plugin.generation));
    }
    plugin.generation = std::move(candidate);
    plugin.plain = !entry;
    auto& generation = *plugin.generation;

    PluginLoadDiagnostic result{};
    result.plugin_name = plugin.display_name;
    result.plain = plugin.plain;
    if (entry && generation.session.start(entry, shutdown) != VISE_OK)
        return make_start_error(*generation.module, generation.session.start_diagnostic(), source);
    result.start = generation.session.start_diagnostic();
    return result;
}

PluginLoadDiagnostic PluginManager::load_plugin(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::is_regular_file(status)) {
        return error(path, PluginLoadError::module_load_failed, VISE_ERR_UNAVAILABLE,
                     std::filesystem::is_symlink(status) ? "symbolic links are not allowed" :
                     ec ? ec.message() : "path is not a readable regular file");
    }
    const auto normalized = normalized_path(path);
    auto* plugin = find_path(normalized);
    if (!plugin) {
        for (const auto& existing : plugins_) {
            if (std::filesystem::equivalent(existing.path, normalized, ec))
                return error(path, PluginLoadError::init_failed, VISE_ERR_ALREADY_REGISTERED,
                             "already loaded");
        }
        plugin = &add_plugin(normalized);
    }
    if (plugin->generation)
        return error(path, PluginLoadError::init_failed, VISE_ERR_ALREADY_REGISTERED, "already loaded");

    const bool shadow = shadow_copy_ && !plugin->protected_bridge;
    const auto stamp = shadow ? file_stamp(normalized) : std::nullopt;
    auto result = load(*plugin, shadow, true, stamp);
    if (watch_ && stamp && !result.plain) {
        observations_.insert_or_assign(normalized, Observation{
            *stamp, Clock::now(), result.error != PluginLoadError::source_busy});
    }
    return result;
}

DirectoryLoadReport PluginManager::load_directory(const std::filesystem::path& directory)
{
    const auto root = normalized_path(directory);
    if (shadow_copy_)
        (void)shadow_directory(root);
    if (watch_)
        watch_directory_ = root;

    DirectoryLoadReport report{};
    for (const auto& path : scan(root)) {
        auto result = load_plugin(path);
        if (result.plain)
            report.plain.push_back(std::move(result.plugin_name));
        else if (result.status == VISE_OK)
            ++report.loaded;
        else
            report.failures.push_back(std::move(result));
    }
    return report;
}

PluginLoadDiagnostic PluginManager::reload(LoadedPlugin& plugin,
                                            const std::optional<FileStamp>& stamp, bool automatic)
{
    if (plugin.protected_bridge || plugin.plain)
        return error(plugin.path, PluginLoadError::init_failed, VISE_ERR_NOT_SUPPORTED,
                     "this module is ineligible for reload");
    auto result = stamp ? load(plugin, true, false, stamp) :
                          error(plugin.path, PluginLoadError::module_load_failed, VISE_ERR_UNAVAILABLE,
                                "source is missing or is not a regular file");
    if (result.status == VISE_OK) {
        core_.log(VISE_LOG_INFO, "reloaded plugin '" + plugin.display_name + "'");
    } else if (!automatic || result.error != PluginLoadError::source_busy) {
        core_.log(VISE_LOG_WARN, "native plugin reload failed: " + result.message);
    }
    return result;
}

PluginLoadDiagnostic PluginManager::reload_plugin(const std::filesystem::path& name_or_path)
{
    auto* plugin = find_path(normalized_path(name_or_path));
    if (!plugin && !name_or_path.has_parent_path()) {
        for (auto& candidate : plugins_) {
            if (!same_name(candidate.path.filename(), name_or_path) &&
                !same_name(candidate.path.stem(), name_or_path)) {
                continue;
            }
            if (plugin) {
                plugin = nullptr;
                break;
            }
            plugin = &candidate;
        }
    }
    if (plugin) {
        const auto stamp = file_stamp(plugin->path);
        auto result = reload(*plugin, stamp, false);
        if (watch_ && stamp && result.error != PluginLoadError::source_busy)
            observations_.insert_or_assign(plugin->path, Observation{*stamp, Clock::now(), true});
        return result;
    }
    const auto result = error(name_or_path, PluginLoadError::init_failed, VISE_ERR_NOT_FOUND,
                              "no unique plugin matches the name or path");
    core_.log(VISE_LOG_WARN, result.message);
    return result;
}

void PluginManager::reload_all_eligible()
{
    for (auto& plugin : plugins_) {
        if (!plugin.protected_bridge && !plugin.plain)
            (void)reload_plugin(plugin.path);
    }
}

void PluginManager::poll(Clock::time_point now)
{
    if (!watch_ || watch_directory_.empty())
        return;

    auto paths = scan(watch_directory_);
    std::erase_if(observations_, [&](const auto& observation) {
        return !std::binary_search(paths.begin(), paths.end(), observation.first);
    });
    for (const auto& path : paths) {
        auto* plugin = find_path(path);
        if (is_bridge(path) || (plugin && plugin->plain))
            continue;
        const auto stamp = file_stamp(path);
        if (!stamp)
            continue;
        auto [it, inserted] = observations_.try_emplace(path, Observation{*stamp, now, false});
        auto& observed = it->second;
        if (observed.stamp != *stamp)
            observed = {*stamp, now, false};
        if (inserted || observed.attempted || now - observed.stable_since < settle_window)
            continue;

        if (!plugin) {
            const auto binary = detail::inspect_plugin_binary(path);
            if (binary == detail::PluginBinary::unreadable)
                continue;
            if (binary == detail::PluginBinary::plain) {
                observed.attempted = true;
                continue;
            }
            plugin = &add_plugin(path);
        }
        const auto result = reload(*plugin, stamp, true);
        observed.attempted = result.error != PluginLoadError::source_busy;
    }
}

void PluginManager::release_generation(std::unique_ptr<Generation> generation) noexcept
{
    if (!generation || !generation->session.faulted())
        return;

    // A quarantined module may have left native threads or callbacks behind.
    // Retain both its code and its stopped host API for the life of the process.
    static std::atomic<Generation*> pinned{nullptr};
    auto* entry = generation.release();
    entry->pinned_next = pinned.load(std::memory_order_relaxed);
    while (!pinned.compare_exchange_weak(entry->pinned_next, entry,
                                         std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void PluginManager::unload_all() noexcept
{
    {
        const auto lock = lock_dispatch();
        for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
            if (it->generation)
                it->generation->session.stop();
        }
    }
    for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
        if (!it->plain)
            release_generation(std::move(it->generation));
    }
    while (!retired_modules_.empty()) {
        release_generation(std::move(retired_modules_.back()));
        retired_modules_.pop_back();
    }
    while (!plugins_.empty())
        plugins_.pop_back();
    observations_.clear();
    watch_directory_.clear();
    cleaned_directories_.clear();
}

PluginManager::Counts PluginManager::counts() const
{
    const auto lock = lock_dispatch();
    Counts result{};
    for (const auto& plugin : plugins_) {
        if (plugin.plain)
            continue;
        if (plugin.generation && plugin.generation->session.info())
            ++result.loaded;
        else
            ++result.failed;
        if (!plugin.protected_bridge)
            ++result.reloadable;
    }
    return result;
}

std::size_t PluginManager::loaded_count() const
{
    return counts().loaded;
}

std::vector<std::string> PluginManager::loaded_names() const
{
    const auto lock = lock_dispatch();
    std::vector<std::string> names;
    for (const auto& plugin : plugins_) {
        if (plugin.generation && plugin.generation->session.info())
            names.push_back(plugin.display_name);
    }
    return names;
}

std::vector<std::string> PluginManager::plain_names() const
{
    const auto lock = lock_dispatch();
    std::vector<std::string> names;
    for (const auto& plugin : plugins_) {
        if (plugin.plain)
            names.push_back(plugin.display_name);
    }
    return names;
}

} // namespace vise::offline
