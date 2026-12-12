#include <vise/offline_core.hpp>
#include <vise/text_labels.hpp>
#include <vise.hpp>
#include <vise_luau.h>

#include "../src/directory_watch.hpp"
#include "../src/guarded_read.hpp"
#include "../src/input_keys.hpp"
#include "../src/input_pad.hpp"
#include "../src/linux_evdev_input.hpp"
#include "../src/luau_config.hpp"
#include "../src/opus_audio.hpp"
#include "../src/storage.hpp"
#include <vise/offline_plugin.hpp>
#include "luau_ecosystem_config.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#if defined(__linux__)
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/input.h>
#include <sys/stat.h>
#include <linux/seccomp.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#endif

namespace {

using vise::offline::Core;

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (false)

struct Logs {
    std::vector<std::string> infos;
    std::vector<std::string> warns;
    std::vector<std::string> errors;
    unsigned reload_failures = 0;
    unsigned tick_failures = 0;
    unsigned ui_failures = 0;
    unsigned event_failures = 0;
    unsigned timer_failures = 0;
    unsigned unload_failures = 0;

    std::string_view last_info() const noexcept
    {
        return infos.empty() ? std::string_view{} : std::string_view(infos.back());
    }

    static void write(void* ctx, vise_log_level_t level, vise_str_view_t message) noexcept
    {
        auto& self = *static_cast<Logs*>(ctx);
        const auto text = vise::view(message);
        if (level == VISE_LOG_INFO) {
            self.infos.emplace_back(text);
        } else if (level == VISE_LOG_WARN) {
            self.warns.emplace_back(text);
        } else if (level == VISE_LOG_ERROR) {
            self.errors.emplace_back(text);
            if (text.starts_with("Luau reload rejected"))
                ++self.reload_failures;
            else if (text.starts_with("Luau tick failed"))
                ++self.tick_failures;
            else if (text.starts_with("Luau UI failed"))
                ++self.ui_failures;
            else if (text.starts_with("Luau event handler failed"))
                ++self.event_failures;
            else if (text.starts_with("Luau timer failed"))
                ++self.timer_failures;
            else if (text.starts_with("Luau unload failed"))
                ++self.unload_failures;
        }
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fputc('\n', stdout);
    }
};

struct Host {
    Logs logs;
    OfflineModule module{luau_plugin_path};
    Core core;

    explicit Host(bool overlay_enabled = true) : core(Logs::write, &logs, overlay_enabled) {}
    Core::Plugin plugin{core};
    vise_plugin_entry_fn init = module.symbol<vise_plugin_entry_fn>("vise_plugin_init");
    vise_plugin_shutdown_fn shutdown =
        module.symbol<vise_plugin_shutdown_fn>("vise_plugin_shutdown");
    vise_luau_queue_source_fn queue_source =
        module.symbol<vise_luau_queue_source_fn>("vise_luau_queue_source");
    vise_luau_watch_directory_fn watch_directory =
        module.symbol<vise_luau_watch_directory_fn>("vise_luau_watch_directory");
    vise_luau_set_ui_bridge_fn set_ui_bridge =
        module.symbol<vise_luau_set_ui_bridge_fn>("vise_luau_set_ui_bridge");
    vise_luau_dispatch_ui_fn dispatch_ui =
        module.symbol<vise_luau_dispatch_ui_fn>("vise_luau_dispatch_ui");
    vise_luau_set_gameui_bridge_fn set_gameui_bridge =
        module.symbol<vise_luau_set_gameui_bridge_fn>("vise_luau_set_gameui_bridge");

    bool start()
    {
        if (!module.loaded() || !init || !shutdown || !queue_source || !watch_directory)
            return false;
        return plugin.start(init, shutdown) == VISE_OK;
    }

    vise_status_t queue(std::string_view source)
    {
        return queue_source(vise::view(source));
    }

    vise_status_t watch(const std::filesystem::path& dir)
    {
        const auto utf8 = dir.u8string();
        const std::string path(utf8.begin(), utf8.end());
        return watch_directory(vise::view(path));
    }
};

class TempDir {
public:
    explicit TempDir(const char* prefix)
    {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto base = std::filesystem::path(luau_test_temp_base);
        std::error_code ec;
        std::filesystem::create_directories(base, ec);
        const auto candidate = base / (std::string(prefix) + "-" + std::to_string(nonce));
        if (std::filesystem::create_directory(candidate, ec) && !ec)
            path = candidate;
    }

    ~TempDir()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }

    bool write(const char* name, std::string_view content) const
    {
        std::ofstream out(path / name, std::ios::binary | std::ios::trunc);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        return !!out;
    }

    std::filesystem::path path;
};

bool read_file_text(const std::filesystem::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !out.empty();
}

bool unit_storage_and_input()
{
    // 1. Key name resolution tests.
    CHECK(vise::luau::resolve_virtual_key("F7") == 0x76);
    CHECK(vise::luau::resolve_virtual_key("f7") == 0x76);
    CHECK(vise::luau::resolve_virtual_key("F1") == 0x70);
    CHECK(vise::luau::resolve_virtual_key("F24") == 0x87);
    CHECK(vise::luau::resolve_virtual_key("W") == 0x57);
    CHECK(vise::luau::resolve_virtual_key("w") == 0x57);
    CHECK(vise::luau::resolve_virtual_key("0") == 0x30);
    CHECK(vise::luau::resolve_virtual_key("SPACE") == 0x20);
    CHECK(vise::luau::resolve_virtual_key("shift") == 0x10);
    CHECK(vise::luau::resolve_virtual_key("NUMPAD5") == 0x65);
    CHECK(vise::luau::resolve_virtual_key("ctrl") == 0x11);
    CHECK(vise::luau::resolve_virtual_key("ENTER") == 0x0D);
    CHECK(vise::luau::resolve_virtual_key("ESC") == 0x1B);
    CHECK(vise::luau::resolve_virtual_key("") == -1);
    CHECK(vise::luau::resolve_virtual_key("F0") == -1);
    CHECK(vise::luau::resolve_virtual_key("F25") == -1);
    CHECK(vise::luau::resolve_virtual_key("NOT_A_KEY") == -1);
    CHECK(vise::luau::resolve_virtual_key("THIS_NAME_IS_WAY_TOO_LONG") == -1);
    CHECK(!vise::luau::is_virtual_key_down_foreground(-1));
    CHECK(!vise::luau::is_virtual_key_down_foreground(256));

    // 1b. Gamepad button and axis names, and raw report normalization.
    {
        using namespace vise::luau;
        CHECK(resolve_pad_button("A") == pad_a);
        CHECK(resolve_pad_button("a") == pad_a);
        CHECK(resolve_pad_button("CROSS") == pad_a);
        CHECK(resolve_pad_button("B") == pad_b);
        CHECK(resolve_pad_button("Circle") == pad_b);
        CHECK(resolve_pad_button("X") == pad_x);
        CHECK(resolve_pad_button("SQUARE") == pad_x);
        CHECK(resolve_pad_button("Y") == pad_y);
        CHECK(resolve_pad_button("TRIANGLE") == pad_y);
        CHECK(resolve_pad_button("LB") == pad_left_shoulder);
        CHECK(resolve_pad_button("R1") == pad_right_shoulder);
        CHECK(resolve_pad_button("LT") == pad_left_trigger);
        CHECK(resolve_pad_button("r2") == pad_right_trigger);
        CHECK(resolve_pad_button("LS") == pad_left_stick);
        CHECK(resolve_pad_button("R3") == pad_right_stick);
        CHECK(resolve_pad_button("START") == pad_start);
        CHECK(resolve_pad_button("OPTIONS") == pad_start);
        CHECK(resolve_pad_button("BACK") == pad_back);
        CHECK(resolve_pad_button("VIEW") == pad_back);
        CHECK(resolve_pad_button("DPAD_UP") == pad_dpad_up);
        CHECK(resolve_pad_button("dpad_down") == pad_dpad_down);
        CHECK(resolve_pad_button("DPAD_LEFT") == pad_dpad_left);
        CHECK(resolve_pad_button("DPAD_RIGHT") == pad_dpad_right);
        CHECK(resolve_pad_button("") == 0u);
        CHECK(resolve_pad_button("NOT_A_BUTTON") == 0u);
        CHECK(resolve_pad_button("F7") == 0u);
        CHECK(resolve_pad_button("THIS_NAME_IS_WAY_TOO_LONG") == 0u);

        CHECK(resolve_pad_axis("LX") == static_cast<int>(pad_axis_lx));
        CHECK(resolve_pad_axis("ly") == static_cast<int>(pad_axis_ly));
        CHECK(resolve_pad_axis("RX") == static_cast<int>(pad_axis_rx));
        CHECK(resolve_pad_axis("RIGHT_Y") == static_cast<int>(pad_axis_ry));
        CHECK(resolve_pad_axis("LT") == static_cast<int>(pad_axis_lt));
        CHECK(resolve_pad_axis("R2") == static_cast<int>(pad_axis_rt));
        CHECK(resolve_pad_axis("") == -1);
        CHECK(resolve_pad_axis("A") == -1);
        CHECK(resolve_pad_axis("THIS_NAME_IS_WAY_TOO_LONG") == -1);

        CHECK(!PadState{}.connected);

        // Inside the dead zones and under the trigger threshold: nothing.
        const PadState idle = make_pad_state(0u, 30u, 0u, 7849, -7849, 8689, -8689);
        CHECK(idle.connected);
        CHECK(idle.buttons == 0u);
        CHECK(idle.axes[pad_axis_lx] == 0.0f && idle.axes[pad_axis_ly] == 0.0f);
        CHECK(idle.axes[pad_axis_rx] == 0.0f && idle.axes[pad_axis_ry] == 0.0f);
        CHECK(idle.axes[pad_axis_rt] == 0.0f);

        // Full deflection reaches exactly 1 / -1, including INT16_MIN.
        const PadState full = make_pad_state(0x1001u, 255u, 31u, 32767, -32768, -32768, 32767);
        CHECK(full.buttons == (pad_a | pad_dpad_up | pad_left_trigger | pad_right_trigger));
        CHECK(full.axes[pad_axis_lx] == 1.0f && full.axes[pad_axis_ly] == -1.0f);
        CHECK(full.axes[pad_axis_rx] == -1.0f && full.axes[pad_axis_ry] == 1.0f);
        CHECK(full.axes[pad_axis_lt] == 1.0f);
        CHECK(full.axes[pad_axis_rt] > 0.12f && full.axes[pad_axis_rt] < 0.13f);

        // Just past the dead zone starts near zero, halfway is about half.
        const PadState soft = make_pad_state(0u, 0u, 0u, 7850, 0, 0, 0);
        CHECK(soft.axes[pad_axis_lx] > 0.0f && soft.axes[pad_axis_lx] < 0.001f);
        const PadState half = make_pad_state(0u, 0u, 0u, 20308, 0, 0, 0);
        CHECK(half.axes[pad_axis_lx] > 0.49f && half.axes[pad_axis_lx] < 0.51f);

        // Nothing polls until a script asks.
        poll_pad_backend();
        CHECK(!current_pad_state().connected);
    }

    // 2. Path traversal & reserved device name protection.
    TempDir dir("unit-storage");
    CHECK(!dir.path.empty());

    const auto good = vise::luau::resolve_storage_path(dir.path, "super_powers");
    CHECK(good.has_value());
    CHECK(good->filename() == "super_powers.json");
    CHECK(good->parent_path().filename() == ".data");

    const auto good_dot = vise::luau::resolve_storage_path(dir.path, "mod.v2-beta");
    CHECK(good_dot.has_value());

    CHECK(!vise::luau::resolve_storage_path(dir.path, "").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, ".").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "..").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "../escape").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "..\\escape").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "sub/file").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "sub\\file").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "C:drive").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, ".hidden").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "trailing.").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "a..b").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "CON").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "nul").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "COM1").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "lpt9").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, "con.extra").has_value());
    CHECK(!vise::luau::resolve_storage_path(dir.path, std::string(65, 'a')).has_value());
    CHECK(!vise::luau::resolve_storage_path(std::filesystem::path("relative/dir"), "ok").has_value());

    // 3. JSON roundtrip + edge cases.
    vise::luau::DataObject root;
    root["flag"] = vise::luau::DataValue(true);
    root["count"] = vise::luau::DataValue(42.0);
    root["pi"] = vise::luau::DataValue(3.14159);
    root["text"] = vise::luau::DataValue(std::string("line1\n\"quoted\"\\tab\t"));
    root["list"] = vise::luau::DataValue(vise::luau::DataArray{
        vise::luau::DataValue(1.0),
        vise::luau::DataValue(false),
        vise::luau::DataValue(std::string("three")),
    });
    vise::luau::DataObject nested;
    nested["x"] = vise::luau::DataValue(-12.5);
    root["nested"] = vise::luau::DataValue(std::move(nested));

    std::string serialized;
    CHECK(vise::luau::serialize_json(vise::luau::DataValue(root), serialized));
    vise::luau::DataValue parsed;
    CHECK(vise::luau::parse_json(serialized, parsed));
    CHECK(parsed.is_object());
    CHECK(std::get<vise::luau::DataObject>(parsed.value) == root);

    // Malformed & oversized JSON rejection.
    vise::luau::DataValue bad;
    CHECK(!vise::luau::parse_json("", bad));
    CHECK(!vise::luau::parse_json("{unquoted:1}", bad));
    CHECK(!vise::luau::parse_json("[1,2,]", bad));
    CHECK(!vise::luau::parse_json("{\"a\":1} trailing", bad));

    // UTF-16 surrogate pair unescaping.
    vise::luau::DataValue emoji;
    CHECK(vise::luau::parse_json("\"\\uD83D\\uDE00\"", emoji));
    CHECK(emoji.is_string() && std::get<std::string>(emoji.value) == "\xF0\x9F\x98\x80");

    // UTF-8 BOM handling: single leading BOM accepted; BOM-only and double BOM rejected.
    {
        vise::luau::DataValue bom_parsed;
        CHECK(vise::luau::parse_json("\xEF\xBB\xBF{\"ok\":true}", bom_parsed));
        CHECK(bom_parsed.is_object());
        const auto& bom_obj = std::get<vise::luau::DataObject>(bom_parsed.value);
        CHECK(bom_obj.contains("ok") && bom_obj.at("ok") == vise::luau::DataValue(true));

        CHECK(!vise::luau::parse_json("\xEF\xBB\xBF", bad));
        CHECK(!vise::luau::parse_json("\xEF\xBB\xBF   \r\n", bad));
        CHECK(!vise::luau::parse_json("\xEF\xBB\xBF\xEF\xBB\xBF{}", bad));
    }

    // Embedded NUL via \u0000 rejected in strings, object keys, and menu bridge JSON.
    {
        CHECK(!vise::luau::parse_json("\"a\\u0000b\"", bad));
        CHECK(!vise::luau::parse_json("{\"k\\u0000\":1}", bad));
        CHECK(!vise::luau::parse_json("{\"nested\":{\"msg\":\"hi\\u0000\"}}", bad));
        CHECK(!vise::luau::write_menu_bridge_json("{\"menus\":[\"a\\u0000b\"]}", dir.path));
    }

    // Duplicate object keys rejected at root and nested levels (parse_json and ScriptStorage).
    {
        CHECK(!vise::luau::parse_json("{\"a\":1,\"a\":2}", bad));
        CHECK(!vise::luau::parse_json("{\"outer\":{\"k\":1,\"k\":2}}", bad));
        CHECK(!vise::luau::parse_json("[{\"x\":1,\"x\":2}]", bad));
    }

    // Nesting depth enforcement: empty containers respect max_depth and extreme max_depth is capped.
    {
        vise::luau::DataValue depth_val;
        CHECK(vise::luau::parse_json("42", depth_val, vise::luau::max_storage_bytes, 0u));
        CHECK(!vise::luau::parse_json("[]", depth_val, vise::luau::max_storage_bytes, 0u));
        CHECK(!vise::luau::parse_json("{}", depth_val, vise::luau::max_storage_bytes, 0u));
        CHECK(depth_val == vise::luau::DataValue(42.0));

        CHECK(vise::luau::parse_json("[]", depth_val, vise::luau::max_storage_bytes, 1u));
        CHECK(vise::luau::parse_json("[1,2]", depth_val, vise::luau::max_storage_bytes, 1u));
        CHECK(vise::luau::parse_json("{\"a\":1}", depth_val, vise::luau::max_storage_bytes, 1u));
        CHECK(!vise::luau::parse_json("[[]]", depth_val, vise::luau::max_storage_bytes, 1u));
        CHECK(!vise::luau::parse_json("{\"a\":{}}", depth_val, vise::luau::max_storage_bytes, 1u));

        CHECK(vise::luau::parse_json("[[]]", depth_val, vise::luau::max_storage_bytes, 2u));
        CHECK(vise::luau::parse_json("{\"a\":{\"b\":1}}", depth_val, vise::luau::max_storage_bytes, 2u));
        CHECK(!vise::luau::parse_json("[[[]]]", depth_val, vise::luau::max_storage_bytes, 2u));
        CHECK(!vise::luau::parse_json("{\"a\":{\"b\":{}}}", depth_val, vise::luau::max_storage_bytes, 2u));

        const std::string deep = std::string(70u, '[') + std::string(70u, ']');
        CHECK(!vise::luau::parse_json(deep, depth_val, vise::luau::max_storage_bytes,
                                      std::numeric_limits<std::size_t>::max(), 10000u));
    }

    // 4. ScriptStorage atomic persistence & cap enforcement.
    {
        vise::luau::ScriptStorage store(*good);
        CHECK(store.load());
        CHECK(store.set("greeting", vise::luau::DataValue(std::string("hello"))));
        CHECK(store.set("score", vise::luau::DataValue(99.5)));
        CHECK(store.keys().size() == 2u);

        // Oversized payload rejected without losing existing entries.
        vise::luau::DataObject big_obj;
        for (int i = 0; i < 6; ++i) {
            big_obj["k" + std::to_string(i)] =
                vise::luau::DataValue(std::string(14000, 'x'));
        }
        CHECK(!store.set("too_big", vise::luau::DataValue(std::move(big_obj))));
        CHECK(store.get("greeting") != nullptr);
    }

    // Three legal values together exceed the generic JSON parser's budget.
    // The store must accept its own output without relaxing other JSON callers.
    {
        const auto path = good->parent_path() / "large.json";
        vise::luau::ScriptStorage store(path);
        const vise::luau::DataArray values(vise::luau::max_data_nodes - 1u, vise::luau::DataValue(1.0));
        for (const char* key : {"first", "second", "third"})
            CHECK(store.set(key, vise::luau::DataValue(values)));
        std::string json;
        CHECK(read_file_text(path, json) && !vise::luau::parse_json(json, parsed));
        vise::luau::ScriptStorage reopened(path);
        CHECK(reopened.load() && reopened.size() == 3u);
        CHECK(reopened.get("third") && *reopened.get("third") == vise::luau::DataValue(values));
        std::ofstream(path, std::ios::trunc) << R"({"key":1,"key":2})";
        CHECK(!reopened.load() && reopened.size() == 0u);
        std::ofstream(path, std::ios::trunc) << R"({"outer":{"dup":1,"dup":2}})";
        CHECK(!reopened.load() && reopened.size() == 0u);
        std::ofstream(path, std::ios::trunc) << R"({"msg":"bad\u0000nul"})";
        CHECK(!reopened.load() && reopened.size() == 0u);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "\xEF\xBB\xBF" << R"({"bom":7})";
        CHECK(reopened.load() && reopened.size() == 1u);
        CHECK(reopened.get("bom") && *reopened.get("bom") == vise::luau::DataValue(7.0));
    }

#ifdef _WIN32
    // An open MSVC file stream denies delete sharing, including replacement.
    {
        const auto path = good->parent_path() / "busy.json";
        vise::luau::ScriptStorage store(path);
        CHECK(store.set("value", vise::luau::DataValue(1.0)));
        std::ifstream reader(path, std::ios::binary);
        CHECK(reader.is_open());
        CHECK(!store.set("value", vise::luau::DataValue(2.0)));
        CHECK(store.get("value") && *store.get("value") == vise::luau::DataValue(1.0));
        reader.close();
        vise::luau::ScriptStorage reopened(path);
        CHECK(reopened.load() && reopened.get("value") &&
              *reopened.get("value") == vise::luau::DataValue(1.0));
        for (const auto& entry : std::filesystem::directory_iterator(path.parent_path()))
            CHECK(entry.path().filename().string().find("busy.json.tmp.") != 0u);
        CHECK(store.set("value", vise::luau::DataValue(2.0)));
        CHECK(reopened.load() && reopened.get("value") &&
              *reopened.get("value") == vise::luau::DataValue(2.0));
    }
#endif

    // A commit failure leaves the destination snapshot intact.
    {
        const auto blocked = good->parent_path() / "blocked.json";
        vise::luau::ScriptStorage store(blocked);
        CHECK(store.set("score", vise::luau::DataValue(4.0)));
        auto staged = store.stage();
        CHECK(staged.set("score", vise::luau::DataValue(5.0)));
        CHECK(std::filesystem::remove(blocked));
        CHECK(std::filesystem::create_directory(blocked));
        CHECK(!store.commit(std::move(staged)));
        CHECK(store.get("score") && std::get<double>(store.get("score")->value) == 4.0);
        CHECK(std::filesystem::is_directory(blocked));
    }

    // Reload from disk in fresh instance.
    {
        vise::luau::ScriptStorage reloaded(*good);
        CHECK(reloaded.load());
        const auto* g = reloaded.get("greeting");
        const auto* s = reloaded.get("score");
        CHECK(g && g->is_string() && std::get<std::string>(g->value) == "hello");
        CHECK(s && s->is_number() && std::get<double>(s->value) == 99.5);
        CHECK(reloaded.remove("score"));
        CHECK(!reloaded.remove("score"));
        CHECK(reloaded.keys().size() == 1u);
        CHECK(reloaded.clear());
        CHECK(reloaded.keys().empty());
    }

    // Corrupt file recovery on load.
    {
        std::ofstream corrupt(*good, std::ios::binary | std::ios::trunc);
        corrupt << "{corrupt json!!!";
        corrupt.close();
        vise::luau::ScriptStorage store(*good);
        CHECK(!store.load());
        CHECK(store.keys().empty());
    }

    return true;
}

bool events_pubsub_and_hot_reload()
{
    TempDir dir("events-watch");
    CHECK(!dir.path.empty());

    // Script a: subscribes to "ping" and logs payload; also tests off().
    CHECK(dir.write("a.luau", R"(
        local count = 0
        local temp_tok = vise.events.on("temp", function()
            vise.log("temp should not fire")
        end)
        assert(type(temp_tok) == "number" and temp_tok >= 1)
        assert(vise.events.off(temp_tok) == true)
        assert(vise.events.off(temp_tok) == false)

        vise.events.on("ping", function(p)
            count += 1
            vise.log("a_v1:" .. tostring(count) .. ":" .. p.msg .. ":" .. tostring(p.nums[2]))
        end)
    )"));

    // Script b: emits "ping" and "temp" on each tick.
    CHECK(dir.write("b.luau", R"(
        local seq = 0
        vise.on_tick(function()
            seq += 1
            local t = vise.events.emit("temp", "ignored")
            assert(t == 0)
            local n = vise.events.emit("ping", { msg = "hi" .. tostring(seq), nums = { 10, 20, 30 } })
            vise.log("b_emitted:" .. tostring(n))
        end)
    )"));

    Host host;
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);

    // Two polls at 0.25s to confirm initial directory snapshot.
    CHECK(host.core.dispatch(0.0) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
          host.logs.event_failures == 0);
    CHECK(host.logs.infos.size() == 2u);
    CHECK(host.logs.infos[0] == "a_v1:1:hi1:20");
    CHECK(host.logs.infos[1] == "b_emitted:1");

    // Hot-reload a.luau -> old listener MUST be auto-cleaned, only v2 runs!
    CHECK(dir.write("a.luau", R"(
        vise.events.on("ping", function(p)
            vise.log("a_v2:" .. p.msg)
        end)
    )"));
    CHECK(host.core.dispatch(0.25) == VISE_OK); // Observe change
    CHECK(host.core.dispatch(0.25) == VISE_OK); // Confirm & reload + tick
    CHECK(host.logs.reload_failures == 0 && host.logs.event_failures == 0);
    // Find the last two info lines from the reloaded tick:
    CHECK(host.logs.infos.size() >= 2u);
    CHECK(host.logs.infos[host.logs.infos.size() - 2] == "a_v2:hi3");
    CHECK(host.logs.infos.back() == "b_emitted:1");

    // Rejected reload of a.luau: subscribes & emits before failing -> must NOT leak listener!
    CHECK(dir.write("a.luau", R"(
        vise.events.on("ping", function()
            vise.log("LEAKED_CANDIDATE")
        end)
        vise.events.emit("ping", { msg = "bad", nums = { 1, 2 } })
        local boom
        boom()
    )"));
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 1u);
    for (const auto& line : host.logs.infos) {
        CHECK(line != "LEAKED_CANDIDATE");
    }
    CHECK(host.logs.infos[host.logs.infos.size() - 2] == "a_v2:hi5");
    CHECK(host.logs.infos.back() == "b_emitted:1");

    // Delete a.luau -> subscription MUST be cleaned up automatically on unload!
    CHECK(std::filesystem::remove(dir.path / "a.luau"));
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.last_info() == "b_emitted:0");
    host.plugin.stop();

    // Error containment + recursion depth cap (queue-source host).
    Host host2;
    CHECK(host2.start());
    CHECK(host2.queue(R"(
        local ok_ro = pcall(function() vise.events.emit = nil end)
        assert(not ok_ro)

        local peer_ran = false
        vise.events.on("boom", function()
            error("listener failed")
        end)
        vise.events.on("boom", function(v)
            peer_ran = (v == "still_here")
        end)

        local depth_hit = false
        vise.events.on("loop", function(n)
            local ok, err = pcall(vise.events.emit, "loop", n + 1)
            if not ok and string.find(tostring(err), "recursion", 1, true) ~= nil then
                depth_hit = true
            end
        end)

        vise.on_tick(function()
            local delivered = vise.events.emit("boom", "still_here")
            assert(delivered == 2)
            assert(peer_ran == true)
            vise.events.emit("loop", 0)
            assert(depth_hit == true)
            vise.log("events_guard_ok")
        end)
    )") == VISE_OK);
    CHECK(host2.core.dispatch(0.016) == VISE_OK);
    CHECK(host2.logs.reload_failures == 0 && host2.logs.tick_failures == 0);
    CHECK(host2.logs.event_failures == 1u);
    CHECK(host2.logs.last_info() == "events_guard_ok");
    return true;
}

bool native_to_luau_event_channel()
{
    struct ReceivedEvent {
        std::string name;
        std::string payload;
    };
    struct NativeBridgeState {
        const vise_host_api_v1* host = nullptr;
        vise_handle_t sub_ask{};
        vise_handle_t sub_empty{};
        vise_handle_t sub_leaked{};
        std::vector<ReceivedEvent> received;
    };

    static NativeBridgeState* active_bridge = nullptr;

    const auto on_luau_event = [](void* user, vise_str_view_t name,
                                  vise_str_view_t payload) noexcept {
        auto& st = *static_cast<NativeBridgeState*>(user);
        const std::string name_str(vise::view(name));
        const std::string payload_str(vise::view(payload));
        st.received.push_back({name_str, payload_str});
        // Synchronously emit a reply back into Luau while Luau holds runtime_mutex:
        // verifies deadlock-free bidirectional ping-pong on the script tick thread.
        if (name_str == "luau:ask" && st.host) {
            (void)vise::Host(st.host).emit_event("native:reply", "{\"ack\":7}");
        }
    };

    const auto bridge_init = [](const vise_host_api_v1* host,
                                vise_plugin_info_v1* info) noexcept -> vise_status_t {
        const vise::Host api(host);
        if (const auto st = api.check(); st != VISE_OK)
            return st;
        if (!api.has_events())
            return VISE_ERR_NOT_SUPPORTED;
        if (const auto st = vise::fill_info(info, "native-event-bridge", "1.0.0", "test");
            st != VISE_OK) {
            return st;
        }
        active_bridge->host = host;
        return VISE_OK;
    };

    const auto bridge_shutdown = [](const vise_host_api_v1* host) noexcept {
        if (!active_bridge || active_bridge->host != host)
            return;
        const vise::Host api(host);
        if (vise_handle_valid(active_bridge->sub_ask))
            (void)api.unsubscribe_event(active_bridge->sub_ask);
        if (vise_handle_valid(active_bridge->sub_empty))
            (void)api.unsubscribe_event(active_bridge->sub_empty);
        if (vise_handle_valid(active_bridge->sub_leaked))
            (void)api.unsubscribe_event(active_bridge->sub_leaked);
        active_bridge->host = nullptr;
    };

    // Mock native invoked from inside a Luau event handler driven by a native plugin.
    int native_call_count = 0;
    const auto mock_native = [](void* user, vise::core::NativeCallContext& ctx) noexcept {
        ++*static_cast<int*>(user);
        ctx.return_count = 1u;
        ctx.returns[0] = 99u;
        return VISE_OK;
    };

    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(0x1122334455667788ULL, mock_native, &native_call_count,
                                   "TEST::PING_NATIVE") == VISE_OK);

    Host host;
    host.core.set_native_registry(&registry);
    CHECK(host.start());

    NativeBridgeState bridge{};
    active_bridge = &bridge;
    Core::Plugin native_plugin(host.core);
    CHECK(native_plugin.start(bridge_init, bridge_shutdown) == VISE_OK);
    const vise::Host native_api(bridge.host);
    CHECK(native_api.subscribe_event("luau:ask", on_luau_event, &bridge, &bridge.sub_ask) ==
          VISE_OK);
    CHECK(native_api.subscribe_event("luau:empty", on_luau_event, &bridge, &bridge.sub_empty) ==
          VISE_OK);
    CHECK(native_api.subscribe_event("luau:leaked", on_luau_event, &bridge, &bridge.sub_leaked) ==
          VISE_OK);

    CHECK(host.queue(R"(
        local ask_self_hits = 0
        local reply_ack = 0

        vise.events.on("native:spawn", function(p)
            assert(type(p) == "table")
            assert(p.model == "adder")
            assert(p.hp == 250)
            assert(p.flag == true)
            assert(p.tags[1] == "fast" and p.tags[2] == "red")
            local res = vise.native.call("TEST::PING_NATIVE", "->i32")
            assert(res == 99)
            vise.log("luau_got_spawn:" .. p.model .. ":" .. tostring(res))
        end)

        vise.events.on("native:nil", function(p)
            assert(p == nil)
            vise.log("luau_got_nil")
        end)

        vise.events.on("native:bg", function(p)
            assert(type(p) == "table" and p.from == "thread")
            vise.log("luau_got_bg:" .. p.from)
        end)

        vise.events.on("luau:ask", function(_p)
            ask_self_hits += 1
        end)

        vise.events.on("native:reply", function(p)
            assert(type(p) == "table" and p.ack == 7)
            reply_ack = p.ack
        end)

        local ran = false
        vise.on_tick(function()
            if ran then return end
            ran = true
            local n = vise.events.emit("luau:ask", { id = 7, label = "hello" })
            assert(n == 1)
            assert(ask_self_hits == 1) -- Must NOT double-deliver via host echo!
            assert(reply_ack == 7)     -- Synchronous native reply arrived inline!
            local e = vise.events.emit("luau:empty")
            assert(e == 0)
            vise.log("ping_pong_ok")
        end)
    )") == VISE_OK);

    // Tick 1: load script, run on_tick (Luau -> C++ -> Luau ping-pong).
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u &&
          host.logs.event_failures == 0u);
    CHECK(host.logs.last_info() == "ping_pong_ok");
    CHECK(bridge.received.size() == 2u);
    CHECK(bridge.received[0].name == "luau:ask");
    CHECK(bridge.received[0].payload == "{\"id\":7,\"label\":\"hello\"}");
    CHECK(bridge.received[1].name == "luau:empty");
    CHECK(bridge.received[1].payload.empty());

    // Emit from background thread + empty payload + malformed JSON (must drop safely).
    std::thread bg([&]() {
        (void)native_api.emit_event(
            "native:spawn",
            "{\"model\":\"adder\",\"hp\":250,\"flag\":true,\"tags\":[\"fast\",\"red\"]}");
        (void)native_api.emit_event("native:nil", "");
        (void)native_api.emit_event("native:bg", "{\"from\":\"thread\"}");
        (void)native_api.emit_event("native:spawn", "{broken_json");
    });
    bg.join();

    // Tick 2: drains queued native events into Luau on the script tick thread.
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.tick_failures == 0u && host.logs.event_failures == 0u);
    CHECK(native_call_count == 1);
    const auto has_info = [&](std::string_view needle) {
        for (const auto& s : host.logs.infos) {
            if (s == needle)
                return true;
        }
        return false;
    };
    CHECK(has_info("luau_got_spawn:adder:99"));
    CHECK(has_info("luau_got_nil"));
    CHECK(has_info("luau_got_bg:thread"));

    // Failed reload that calls vise.events.emit before erroring must NOT leak to native plugin.
    CHECK(host.queue(R"(
        vise.events.emit("luau:leaked", { bad = true })
        error("abort reload")
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.reload_failures == 1u);
    CHECK(bridge.received.size() == 2u);

    native_plugin.stop();
    host.plugin.stop();
    active_bridge = nullptr;
    return true;
}

bool storage_persistence_and_isolation()
{
    // Rejecting a script must discard its initialization writes. The next
    // replacement must see the old data, even after a clear and a failed edit.
    constexpr auto initial = R"(
        assert(vise.storage.set("score", 10))
        vise.on_tick(function() vise.log("score=" .. tostring(vise.storage.get("score"))) end)
    )";
    constexpr auto broken = R"(
        assert(vise.storage.get("score") == 10)
        assert(vise.storage.remove("score"))
        assert(vise.storage.set("scratch", 11))
        assert(vise.storage.clear())
        assert(vise.storage.set("score", 99))
        assert(vise.storage.get("score") == 99)
        error("abort storage migration")
    )";
    constexpr auto repaired = R"(
        assert(vise.storage.get("score") == 10)
        assert(vise.storage.set("score", 20))
        vise.log("migration committed")
    )";
    for (bool watched : {true, false}) {
        TempDir saves("storage-reload");
        CHECK(!saves.path.empty());
        const auto file = saves.path / ".data/save.json";
        Host host;
        CHECK(host.start());
        if (watched)
            CHECK(host.watch(saves.path) == VISE_OK);
        auto load = [&](const char* source) {
            if (watched) {
                if (!saves.write("save.luau", source) || host.core.dispatch(0.25) != VISE_OK)
                    return false;
            } else if (host.queue(source) != VISE_OK) {
                return false;
            }
            return host.core.dispatch(0.25) == VISE_OK;
        };
        CHECK(load(initial));
        CHECK(host.logs.last_info() == "score=10");
        std::string before, after;
        CHECK(!watched || read_file_text(file, before));
        CHECK(load(broken));
        CHECK(host.logs.reload_failures == 1 && host.logs.last_info() == "score=10");
        CHECK(host.logs.errors.back().find("abort storage migration") != std::string::npos);
        CHECK(!watched || (read_file_text(file, after) && before == after));
        CHECK(load(repaired));
        CHECK(host.logs.reload_failures == 1 && host.logs.last_info() == "migration committed");
        CHECK(!watched || (read_file_text(file, after) && after == R"({"score":20})"));
        host.plugin.stop();
    }

    TempDir dir("storage-watch");
    CHECK(!dir.path.empty());

    CHECK(dir.write("alpha.luau", R"(
        local ok_ro = pcall(function() vise.storage.set = nil end)
        assert(not ok_ro)
        local ok_bad_k = pcall(vise.storage.get, "")
        local ok_bad_v = pcall(vise.storage.set, "fn", function() end)
        local ok_nan = pcall(vise.storage.set, "nan", 0 / 0)
        assert(not ok_bad_k and not ok_bad_v and not ok_nan)

        assert(vise.storage.set("flag", true) == true)
        assert(vise.storage.set("num", 123.5) == true)
        assert(vise.storage.set("str", "Vice City") == true)
        assert(vise.storage.set("arr", { 1, 2, 3 }) == true)
        assert(vise.storage.set("obj", { name = "Home", x = 10.5, y = -20.25 }) == true)
        assert(vise.storage.set("ephemeral", "bye") == true)
        assert(vise.storage.remove("ephemeral") == true)
        assert(vise.storage.remove("ephemeral") == false)

        -- Storage allows 1024 nodes per value. Events keep their 512-node cap.
        local array = table.create(1023, 0)
        assert(vise.storage.set("large", array))
        assert(not pcall(vise.events.emit, "large", array))
        array[1024] = 0
        assert(not pcall(vise.storage.set, "too_many", array))
        assert(vise.storage.remove("large"))

        -- Cap check: > 64 KiB must fail cleanly without losing saved keys.
        local big = {}
        for i = 1, 6 do
            big["k" .. tostring(i)] = string.rep("z", 14000)
        end
        assert(vise.storage.set("oversized", big) == false)

        local ks = vise.storage.keys()
        assert(#ks == 5)
        vise.log("alpha_saved")
    )"));

    CHECK(dir.write("beta.luau", R"(
        -- Must be isolated from alpha.luau!
        assert(vise.storage.get("str") == nil)
        assert(vise.storage.set("str", "Beta Only") == true)
        vise.log("beta_saved")
    )"));

    // Session 1: write to disk.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.infos.size() == 2u);
        host.plugin.stop();
    }

    // Verify JSON files exist in <scripts_dir>/.data/ and no stray .tmp files exist.
    const auto data_dir = dir.path / ".data";
    CHECK(std::filesystem::is_regular_file(data_dir / "alpha.json"));
    CHECK(std::filesystem::is_regular_file(data_dir / "beta.json"));
    for (const auto& entry : std::filesystem::directory_iterator(data_dir)) {
        const auto fname = entry.path().filename().string();
        CHECK(fname.find(".tmp.") == std::string::npos);
    }

    // Session 2: brand new plugin instance reads persisted data from disk!
    CHECK(dir.write("alpha.luau", R"(
        assert(vise.storage.get("flag") == true)
        assert(vise.storage.get("num") == 123.5)
        assert(vise.storage.get("str") == "Vice City")
        local arr = vise.storage.get("arr")
        assert(type(arr) == "table" and #arr == 3 and arr[3] == 3)
        local obj = vise.storage.get("obj")
        assert(type(obj) == "table" and obj.name == "Home" and obj.x == 10.5 and obj.y == -20.25)
        assert(vise.storage.get("ephemeral") == nil)
        assert(vise.storage.get("oversized") == nil)
        assert(vise.storage.clear() == true)
        assert(#vise.storage.keys() == 0)
        vise.log("alpha_reloaded_and_cleared")
    )"));
    CHECK(dir.write("beta.luau", R"(
        assert(vise.storage.get("str") == "Beta Only")
        vise.log("beta_reloaded")
    )"));

    {
        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.infos.size() == 2u);
        CHECK(host.logs.infos[0] == "alpha_reloaded_and_cleared");
        CHECK(host.logs.infos[1] == "beta_reloaded");
        host.plugin.stop();
    }

    // Session 3: a save file that fails to load (corrupt JSON, or over the default 64 KiB
    // max_storage_bytes) must survive writes from the script and from its unload handler.
    const std::string corrupt = R"({"keep": tru)";
    const std::string oversized = "{\"big\":\"" + std::string(70000, 'z') + "\"}";
    CHECK(dir.write(".data/alpha.json", corrupt));
    CHECK(dir.write(".data/beta.json", oversized));
    const char* frozen_script = R"(
        assert(vise.storage.get("keep") == nil and vise.storage.get("big") == nil)
        assert(vise.storage.set("new", 1) == false)
        assert(vise.storage.remove("big") == false)
        assert(vise.storage.clear() == false)
        vise.on_unload(function(reason)
            vise.log("frozen unload:" .. reason .. ":" .. tostring(vise.storage.set("late", 2)))
        end)
        vise.log("frozen_ok")
    )";
    CHECK(dir.write("alpha.luau", frozen_script));
    CHECK(dir.write("beta.luau", frozen_script));
    {
        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.infos.size() == 2u);
        CHECK(host.logs.infos[0] == "frozen_ok" && host.logs.infos[1] == "frozen_ok");
        std::size_t frozen_warnings = 0;
        for (const auto& warn : host.logs.warns)
            frozen_warnings += warn.find("storage is read-only this session") != std::string::npos;
        CHECK(frozen_warnings == 2u);
        host.plugin.stop();
        CHECK(host.logs.unload_failures == 0);
        CHECK(std::count(host.logs.infos.begin(), host.logs.infos.end(),
                         "frozen unload:shutdown:false") == 2);
    }
    std::string alpha_after;
    std::string beta_after;
    CHECK(read_file_text(data_dir / "alpha.json", alpha_after) && alpha_after == corrupt);
    CHECK(read_file_text(data_dir / "beta.json", beta_after) && beta_after == oversized);

    return true;
}

bool input_offline_and_invalid_keys()
{
    Host host;
    CHECK(host.start());
    CHECK(host.queue(R"(
        local ok_ro = pcall(function() vise.input.is_down = nil end)
        assert(not ok_ro)

        -- Friendly names & numeric VKs return boolean (false when offline/not foreground).
        for _, key in ipairs({ "F7", "f7", "W", "w", "SPACE", "SHIFT", "NUMPAD5", "CTRL", "ENTER", 0x76, 0x20 }) do
            assert(type(vise.input.is_down(key)) == "boolean")
            assert(type(vise.input.just_pressed(key)) == "boolean")
        end

        -- Invalid key names & out-of-range numbers safely return false.
        for _, bad in ipairs({ "", "NO_SUCH_KEY", "F0", "F99", -1, 256, 1.5, 0 / 0 }) do
            assert(vise.input.is_down(bad) == false)
            assert(vise.input.just_pressed(bad) == false)
        end

        -- Wrong types raise pcall-catchable errors.
        local ok1 = pcall(vise.input.is_down, nil)
        local ok2 = pcall(vise.input.just_pressed, {})
        assert(not ok1 and not ok2)

        vise.on_tick(function()
            assert(vise.input.is_down("INVALID") == false)
            assert(vise.input.just_pressed("INVALID") == false)
            assert(type(vise.input.just_pressed("F2")) == "boolean")
            assert(type(vise.input.just_pressed("NUMPAD5")) == "boolean")
            vise.log("input_ok")
        end)
    )") == VISE_OK);

    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
    CHECK(host.logs.last_info() == "input_ok");
    host.plugin.stop();

    // Gamepad, no XInput module loaded: everything answers "no pad" without an error.
    {
        Host pad_host;
        CHECK(pad_host.start());
        CHECK(pad_host.queue(R"(
            assert(not pcall(function() vise.input.pad_is_down = nil end))
            assert(vise.input.pad_connected() == false)
            for _, button in ipairs({ "A", "a", "CROSS", "LB", "RT", "DPAD_UP", "START", "LS" }) do
                assert(vise.input.pad_is_down(button) == false)
                assert(vise.input.pad_just_pressed(button) == false)
            end
            for _, axis in ipairs({ "LX", "LY", "RX", "RY", "LT", "RT" }) do
                assert(vise.input.pad_axis(axis) == 0)
            end

            -- Unknown names answer false / 0; wrong types raise pcall-catchable errors.
            for _, bad in ipairs({ "", "NO_SUCH_BUTTON", "F7", "LX" }) do
                assert(vise.input.pad_is_down(bad) == false)
                assert(vise.input.pad_just_pressed(bad) == false)
            end
            assert(vise.input.pad_axis("") == 0)
            assert(vise.input.pad_axis("A") == 0)
            assert(not pcall(vise.input.pad_is_down, nil))
            assert(not pcall(vise.input.pad_just_pressed, 12))
            assert(not pcall(vise.input.pad_axis, {}))

            vise.on_tick(function()
                assert(vise.input.pad_connected() == false)
                assert(vise.input.pad_is_down("A") == false)
                assert(vise.input.pad_just_pressed("A") == false)
                assert(vise.input.pad_axis("LX") == 0)
                vise.log("pad_offline_ok")
            end)
        )") == VISE_OK);
        CHECK(pad_host.core.dispatch(0.016) == VISE_OK);
        CHECK(pad_host.core.dispatch(0.016) == VISE_OK);
        CHECK(pad_host.logs.reload_failures == 0 && pad_host.logs.tick_failures == 0);
        CHECK(pad_host.logs.last_info() == "pad_offline_ok");
        pad_host.plugin.stop();
    }

#ifdef _WIN32
    // Gamepad through a stand-in xinput1_4.dll: the plugin reads the XInput module the
    // process already has, so loading the fixture first is all it takes.
    {
        using FakeSetFn = void(__cdecl*)(std::uint32_t, int, std::uint16_t, std::uint8_t,
                                         std::uint8_t, std::int16_t, std::int16_t,
                                         std::int16_t, std::int16_t);
        using FakePollsFn = std::uint32_t(__cdecl*)(void);
        OfflineModule fake{luau_fake_xinput_path};
        CHECK(fake.loaded());
        const auto fake_set = fake.symbol<FakeSetFn>("fake_xinput_set");
        const auto fake_polls = fake.symbol<FakePollsFn>("fake_xinput_polls");
        CHECK(fake_set && fake_polls);

        TempDir dir("pad-watch");
        CHECK(!dir.path.empty());
        // Two scripts: each keeps its own pressed edge.
        const char* const reporter = R"(
            local name = "%s"
            vise.on_tick(function()
                local parts = {
                    tostring(vise.input.pad_connected()),
                    tostring(vise.input.pad_is_down("A")),
                    tostring(vise.input.pad_just_pressed("A")),
                    tostring(vise.input.pad_is_down("RT")),
                    tostring(vise.input.pad_just_pressed("dpad_left")),
                    string.format("%%.2f", vise.input.pad_axis("LX")),
                    string.format("%%.2f", vise.input.pad_axis("RY")),
                    string.format("%%.2f", vise.input.pad_axis("LT")),
                }
                vise.log(name .. " " .. table.concat(parts, " "))
            end)
        )";
        char source[2048]{};
        std::snprintf(source, sizeof(source), reporter, "p1");
        CHECK(dir.write("p1.luau", source));
        std::snprintf(source, sizeof(source), reporter, "p2");
        CHECK(dir.write("p2.luau", source));

        Host pad_host;
        CHECK(pad_host.start());
        CHECK(pad_host.watch(dir.path) == VISE_OK);
        const auto tick = [&pad_host] { return pad_host.core.dispatch(0.016) == VISE_OK; };
        const auto last_two = [&pad_host](std::string_view p1, std::string_view p2) {
            const auto& infos = pad_host.logs.infos;
            return infos.size() >= 2u && infos[infos.size() - 2] == p1 && infos.back() == p2;
        };

        // No pad plugged in yet; nothing was polled before a script asked.
        CHECK(fake_polls() == 0u);
        CHECK(pad_host.core.dispatch(0.0) == VISE_OK);
        CHECK(pad_host.core.dispatch(0.25) == VISE_OK);
        CHECK(pad_host.logs.reload_failures == 0 && pad_host.logs.tick_failures == 0);
        CHECK(last_two("p1 false false false false false 0.00 0.00 0.00",
                       "p2 false false false false false 0.00 0.00 0.00"));
        CHECK(fake_polls() == 4u); // one look at each slot, then no rescan for 500 ms
        CHECK(tick());
        CHECK(fake_polls() == 4u);

        // A pad on slot 1 with A held and the left stick pushed right is found on the next
        // rescan. "Just pressed" fires once, in both scripts.
        fake_set(1u, 1, 0x1000u, 0u, 0u, 32767, 0, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(tick());
        CHECK(last_two("p1 true true true false false 1.00 0.00 0.00",
                       "p2 true true true false false 1.00 0.00 0.00"));
        CHECK(tick());
        CHECK(last_two("p1 true true false false false 1.00 0.00 0.00",
                       "p2 true true false false false 1.00 0.00 0.00"));

        // Release A, pull both triggers, press D-pad left, pull the right stick down.
        fake_set(1u, 1, 0x0004u, 255u, 200u, 0, 0, 0, -32768);
        CHECK(tick());
        CHECK(last_two("p1 true false false true true 0.00 -1.00 1.00",
                       "p2 true false false true true 0.00 -1.00 1.00"));
        CHECK(tick());
        CHECK(last_two("p1 true false false true false 0.00 -1.00 1.00",
                       "p2 true false false true false 0.00 -1.00 1.00"));

        // Press A again: a new edge.
        fake_set(1u, 1, 0x1000u, 0u, 0u, 0, 0, 0, 0);
        CHECK(tick());
        CHECK(last_two("p1 true true true false false 0.00 0.00 0.00",
                       "p2 true true true false false 0.00 0.00 0.00"));

        // Unplugged: everything reads as released at once.
        fake_set(1u, 0, 0u, 0u, 0u, 0, 0, 0, 0);
        CHECK(tick());
        CHECK(last_two("p1 false false false false false 0.00 0.00 0.00",
                       "p2 false false false false false 0.00 0.00 0.00"));
        CHECK(pad_host.logs.reload_failures == 0 && pad_host.logs.tick_failures == 0);
        pad_host.plugin.stop();
    }
#endif
    return true;
}

struct MockShowcaseState {
    static constexpr uint64_t ped_lo = 0x1020304050607080ULL;
    static constexpr uint64_t ped_hi = 0x90A0B0C0D0E0F001ULL;
    static constexpr uint64_t veh_lo = 0x2233445566778899ULL;
    static constexpr uint64_t veh_hi = 0xAABBCCDDEEFF0011ULL;
    bool set_vel_called = false;
    bool teleport_called = false;
    bool heading_called = false;
    bool focus_called = false;
    bool clear_focus_called = false;
    bool weather_state_called = false;
    bool beaufort_called = false;
    int32_t last_beaufort = -99;
    bool last_beaufort_enable = false;
    bool gravity_well_called = false;
    bool delete_well_called = false;
    float well_x = 0.0f;
    float well_y = 0.0f;
    float well_z = 0.0f;
    float last_time_scale = 1.0f;
    bool entity_gravity_restored = false;
    bool veh_fixed_called = false;
    int tyre_fixed_count = 0;
    bool siren_called = false;
    bool fullbeam_called = false;
    float vel_x = 0.0f;
    float vel_y = 0.0f;
    float vel_z = 0.0f;
    float tp_x = 0.0f;
    float tp_y = 0.0f;
    float tp_z = 0.0f;
    float tp_heading = 0.0f;
};

vise_status_t mock_ped_id(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(MockShowcaseState::ped_lo, 0u);
    ctx.set_return_u64(MockShowcaseState::ped_hi, 1u);
    return VISE_OK;
}

vise_status_t mock_veh_handle(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(MockShowcaseState::veh_lo, 0u);
    ctx.set_return_u64(MockShowcaseState::veh_hi, 1u);
    return VISE_OK;
}

vise_status_t mock_forward_north(void*, vise::core::NativeCallContext& ctx) noexcept
{
    const uint32_t bx = std::bit_cast<uint32_t>(0.0f);
    const uint32_t by = std::bit_cast<uint32_t>(1.0f);
    const uint32_t bz = std::bit_cast<uint32_t>(0.0f);
    ctx.set_return_u64(static_cast<uint64_t>(bx) | (static_cast<uint64_t>(by) << 32u), 0u);
    ctx.set_return_u64(static_cast<uint64_t>(bz), 1u);
    return VISE_OK;
}

vise_status_t mock_zero_vec3(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(0u, 0u);
    ctx.set_return_u64(0u, 1u);
    return VISE_OK;
}

vise_status_t mock_set_focus(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->focus_called = true;
    return VISE_OK;
}

vise_status_t mock_clear_focus(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->clear_focus_called = true;
    return VISE_OK;
}

vise_status_t mock_set_weather_state(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->weather_state_called = true;
    return VISE_OK;
}

vise_status_t mock_beaufort(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = *static_cast<MockShowcaseState*>(user);
    st.beaufort_called = true;
    st.last_beaufort = ctx.arg_i32(0u);
    st.last_beaufort_enable = ctx.arg_u64(1u) != 0u;
    return VISE_OK;
}

vise_status_t mock_create_gravity_well(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = *static_cast<MockShowcaseState*>(user);
    // Signature: i32, h (2 slots), f32 x (slot 3), f32 y (slot 4), f32 z (slot 5), ...
    st.well_x = ctx.arg_f32(3u);
    st.well_y = ctx.arg_f32(4u);
    st.well_z = ctx.arg_f32(5u);
    st.gravity_well_called = true;
    ctx.set_return_i32(7, 0u);
    return VISE_OK;
}

vise_status_t mock_delete_gravity_well(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->delete_well_called = true;
    return VISE_OK;
}

vise_status_t mock_set_time_scale(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    static_cast<MockShowcaseState*>(user)->last_time_scale = ctx.arg_f32(0u);
    return VISE_OK;
}

vise_status_t mock_set_entity_gravity(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_u64(2u) != 0u)
        static_cast<MockShowcaseState*>(user)->entity_gravity_restored = true;
    return VISE_OK;
}

vise_status_t mock_set_vehicle_fixed(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->veh_fixed_called = true;
    return VISE_OK;
}

vise_status_t mock_set_tyre_fixed(void* user, vise::core::NativeCallContext&) noexcept
{
    ++static_cast<MockShowcaseState*>(user)->tyre_fixed_count;
    return VISE_OK;
}

vise_status_t mock_set_siren(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->siren_called = true;
    return VISE_OK;
}

vise_status_t mock_set_fullbeam(void* user, vise::core::NativeCallContext&) noexcept
{
    static_cast<MockShowcaseState*>(user)->fullbeam_called = true;
    return VISE_OK;
}

vise_status_t mock_return_true(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(1u, 0u);
    return VISE_OK;
}

vise_status_t mock_return_false(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(0u, 0u);
    return VISE_OK;
}

vise_status_t mock_noop(void*, vise::core::NativeCallContext&) noexcept
{
    return VISE_OK;
}

vise_status_t mock_null_handle(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(0u, 0u);
    ctx.set_return_u64(0u, 1u);
    return VISE_OK;
}

vise_status_t mock_coords(void*, vise::core::NativeCallContext& ctx) noexcept
{
    const uint32_t bx = std::bit_cast<uint32_t>(100.0f);
    const uint32_t by = std::bit_cast<uint32_t>(200.0f);
    const uint32_t bz = std::bit_cast<uint32_t>(25.0f);
    ctx.set_return_u64(static_cast<uint64_t>(bx) | (static_cast<uint64_t>(by) << 32u), 0u);
    ctx.set_return_u64(static_cast<uint64_t>(bz), 1u);
    return VISE_OK;
}

vise_status_t mock_cam_rot_rad(void*, vise::core::NativeCallContext& ctx) noexcept
{
    // 0 pitch, 0 roll, 0 rad yaw (+Y north).
    ctx.set_return_u64(0u, 0u);
    ctx.set_return_u64(0u, 1u);
    return VISE_OK;
}

vise_status_t mock_heading_rad(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_f32(1.5707963f, 0u); // pi/2 radians = 90 degrees
    return VISE_OK;
}

vise_status_t mock_speed(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_f32(10.0f, 0u);
    return VISE_OK;
}

vise_status_t mock_clock_hour(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_i32(18, 0u);
    return VISE_OK;
}

vise_status_t mock_clock_min(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_i32(45, 0u);
    return VISE_OK;
}

vise_status_t mock_set_velocity(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = *static_cast<MockShowcaseState*>(user);
    const uint64_t lo = ctx.arg_u64(2u);
    const uint64_t hi = ctx.arg_u64(3u);
    st.vel_x = std::bit_cast<float>(static_cast<uint32_t>(lo & 0xFFFFFFFFu));
    st.vel_y = std::bit_cast<float>(static_cast<uint32_t>(lo >> 32u));
    st.vel_z = std::bit_cast<float>(static_cast<uint32_t>(hi & 0xFFFFFFFFu));
    st.set_vel_called = true;
    return VISE_OK;
}

vise_status_t mock_set_coords_no_off(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = *static_cast<MockShowcaseState*>(user);
    const uint64_t lo = ctx.arg_u64(2u);
    const uint64_t hi = ctx.arg_u64(3u);
    st.tp_x = std::bit_cast<float>(static_cast<uint32_t>(lo & 0xFFFFFFFFu));
    st.tp_y = std::bit_cast<float>(static_cast<uint32_t>(lo >> 32u));
    st.tp_z = std::bit_cast<float>(static_cast<uint32_t>(hi & 0xFFFFFFFFu));
    st.teleport_called = true;
    return VISE_OK;
}

vise_status_t mock_set_heading(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = *static_cast<MockShowcaseState*>(user);
    st.tp_heading = ctx.arg_f32(2u);
    st.heading_called = true;
    return VISE_OK;
}

struct SimpleUiBridge {
    std::string click_label;
    std::vector<std::string> texts;
    std::vector<std::string> hud_texts;

    vise_luau_ui_bridge_v1 table() noexcept
    {
        vise_luau_ui_bridge_v1 b{};
        b.size = sizeof(b);
        b.ctx = this;
        b.begin_window = [](void*, const char*, float, float, float, float, uint32_t) -> int {
            return 1;
        };
        b.end_window = [](void*) {};
        b.text = [](void* ctx, const char* s) {
            static_cast<SimpleUiBridge*>(ctx)->texts.emplace_back(s ? s : "");
        };
        b.button = [](void* ctx, const char* label) -> int {
            auto& self = *static_cast<SimpleUiBridge*>(ctx);
            return (!self.click_label.empty() && label && self.click_label == label) ? 1 : 0;
        };
        b.checkbox = [](void*, const char*, int*) -> int { return 0; };
        b.slider_float = [](void*, const char*, float*, float, float) -> int { return 0; };
        b.slider_int = [](void*, const char*, int*, int, int) -> int { return 0; };
        b.separator = [](void*) {};
        b.same_line = [](void*) {};
        b.push_color = [](void*, uint32_t, float, float, float, float) {};
        b.pop_color = [](void*, int) {};
        b.draw_rect = [](void*, float, float, float, float, float, float, float, float, float) {};
        b.draw_text = [](void* ctx, float, float, const char* s, float, float, float, float) {
            static_cast<SimpleUiBridge*>(ctx)->hud_texts.emplace_back(s ? s : "");
        };
        b.draw_line = [](void*, float, float, float, float, float, float, float, float, float) {};
        return b;
    }
};

bool showcases_smoke()
{
    std::string super_src;
    std::string hud_src;
    std::string tour_src;
    std::string stunt_src;
    std::string storm_src;
    std::string grav_src;
    const auto examples_dir = std::filesystem::path(luau_examples_dir);
    CHECK(read_file_text(examples_dir / "super_powers.luau", super_src));
    CHECK(read_file_text(examples_dir / "session_logger_hud.luau", hud_src));
    CHECK(read_file_text(examples_dir / "leonida_tour.luau", tour_src));
    CHECK(read_file_text(examples_dir / "stunt_vehicle_plus.luau", stunt_src));
    CHECK(read_file_text(examples_dir / "storm_director.luau", storm_src));
    CHECK(read_file_text(examples_dir / "gravity_sandbox.luau", grav_src));

    TempDir dir("showcases");
    CHECK(!dir.path.empty());
    CHECK(dir.write("super_powers.luau", super_src));
    CHECK(dir.write("session_logger_hud.luau", hud_src));
    CHECK(dir.write("leonida_tour.luau", tour_src));
    CHECK(dir.write("stunt_vehicle_plus.luau", stunt_src));
    CHECK(dir.write("storm_director.luau", storm_src));
    CHECK(dir.write("gravity_sandbox.luau", grav_src));

    // Part A: offline mode (no natives) — all 6 showcase scripts compile, load, and tick cleanly.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.event_failures == 0);
        host.plugin.stop();
    }

    // Part B: with mock NativeRegistry + UI bridge + cross-script events + disk persistence.
    {
        MockShowcaseState st{};
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x6471F11FF69D8A77ULL, mock_ped_id, &st, "PLAYER::PLAYER_PED_ID") == VISE_OK);
        CHECK(reg.register_native(0x2DFE46C8D8A0DAA1ULL, mock_ped_id, &st, "PLAYER::GET_PLAYER_PED") == VISE_OK);
        CHECK(reg.register_native(0xE5D157829F6B52FEULL, mock_null_handle, &st, "PED::GET_VEHICLE_PED_IS_USING") == VISE_OK);
        CHECK(reg.register_native(0xD1F0E9882BD42914ULL, mock_return_true, &st, "ENTITY::DOES_ENTITY_EXIST") == VISE_OK);
        CHECK(reg.register_native(0x6C660BB25792A0F9ULL, mock_coords, &st, "ENTITY::GET_ENTITY_COORDS") == VISE_OK);
        CHECK(reg.register_native(0x91D0AAF83DCF226AULL, mock_heading_rad, &st, "ENTITY::GET_ENTITY_HEADING") == VISE_OK);
        CHECK(reg.register_native(0x5ACC207E04945AEFULL, mock_speed, &st, "ENTITY::GET_ENTITY_SPEED") == VISE_OK);
        CHECK(reg.register_native(0x53E25C7ADC65CCAEULL, mock_set_coords_no_off, &st, "ENTITY::SET_ENTITY_COORDS_NO_OFFSET") == VISE_OK);
        CHECK(reg.register_native(0xBA3B9AE430D463F9ULL, mock_set_heading, &st, "ENTITY::SET_ENTITY_HEADING") == VISE_OK);
        CHECK(reg.register_native(0x294E68AB82610485ULL, mock_noop, &st, "ENTITY::FREEZE_ENTITY_POSITION") == VISE_OK);
        CHECK(reg.register_native(0x6188D2D66A786EC4ULL, mock_return_true, &st, "ENTITY::PLACE_ENTITY_ON_GROUND_PROPERLY") == VISE_OK);
        CHECK(reg.register_native(0xEC63BA54940423B9ULL, mock_return_true, &st, "ENTITY::HAS_COLLISION_LOADED_AROUND_POSITION") == VISE_OK);
        CHECK(reg.register_native(0x9D5FCC36F5C8DF0EULL, mock_noop, &st, "STREAMING::REQUEST_COLLISION_AT_COORD") == VISE_OK);
        CHECK(reg.register_native(0xAF2E76B07C5728E9ULL, mock_noop, &st, "STREAMING::REQUEST_ADDITIONAL_COLLISION_AT_COORD") == VISE_OK);
        CHECK(reg.register_native(0x99BABF1DDA091077ULL, mock_set_focus, &st, "STREAMING::SET_FOCUS_POS_AND_VEL") == VISE_OK);
        CHECK(reg.register_native(0x1B6C104179335083ULL, mock_clear_focus, &st, "STREAMING::CLEAR_FOCUS") == VISE_OK);
        CHECK(reg.register_native(0x3D4E6E6637D30DF7ULL, mock_clock_hour, &st, "CLOCK::GET_CLOCK_HOURS") == VISE_OK);
        CHECK(reg.register_native(0x47DC2440B1E9DDCEULL, mock_clock_min, &st, "CLOCK::GET_CLOCK_MINUTES") == VISE_OK);
        CHECK(reg.register_native(0x4C80A64DFE011982ULL, mock_return_true, &st, "PED::IS_PED_ON_FOOT") == VISE_OK);
        CHECK(reg.register_native(0x3BD903475A3C78C9ULL, mock_noop, &st, "ENTITY::SET_ENTITY_INVINCIBLE") == VISE_OK);
        CHECK(reg.register_native(0xA95AB1D54ED7C88FULL, mock_noop, &st, "PED::SET_PED_CAN_RAGDOLL") == VISE_OK);
        CHECK(reg.register_native(0x5AF5C62EF7A407F0ULL, mock_noop, &st, "PED::SET_PED_MOVE_RATE_OVERRIDE") == VISE_OK);
        CHECK(reg.register_native(0xB68DFF497791C813ULL, mock_return_false, &st, "ENTITY::IS_ENTITY_IN_AIR") == VISE_OK);
        CHECK(reg.register_native(0xFF5F4068312543A6ULL, mock_return_false, &st, "PED::IS_PED_JUMPING") == VISE_OK);
        CHECK(reg.register_native(0x0E3B205C046D5EFDULL, mock_return_false, &st, "PED::IS_PED_FALLING") == VISE_OK);
        CHECK(reg.register_native(0x0667F0282335E6E2ULL, mock_return_false, &st, "PED::IS_PED_PERFORMING_MELEE_ACTION") == VISE_OK);
        CHECK(reg.register_native(0xF467A691A6ACDFDFULL, mock_coords, &st, "CAMERA::GET_GAMEPLAY_CAM_COORD") == VISE_OK);
        CHECK(reg.register_native(0xA7D6A859FDAD2D4AULL, mock_cam_rot_rad, &st, "CAMERA::GET_GAMEPLAY_CAM_ROT") == VISE_OK);
        CHECK(reg.register_native(0x91692E90E3664484ULL, mock_set_velocity, &st, "ENTITY::SET_ENTITY_VELOCITY") == VISE_OK);
        CHECK(reg.register_native(0xA44F6468DBED263FULL, mock_forward_north, &st, "ENTITY::GET_ENTITY_FORWARD_VECTOR") == VISE_OK);
        CHECK(reg.register_native(0x95BE623A0D24F67EULL, mock_zero_vec3, &st, "ENTITY::GET_ENTITY_SPEED_VECTOR") == VISE_OK);
        CHECK(reg.register_native(0x5EF7C058F31248D7ULL, mock_set_entity_gravity, &st, "ENTITY::SET_ENTITY_HAS_GRAVITY") == VISE_OK);
        CHECK(reg.register_native(0x588ADBCC60B33179ULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_GRAVITY") == VISE_OK);
        CHECK(reg.register_native(0xCF8DF71A16CBEA4CULL, mock_create_gravity_well, &st, "PED::CREATE_GRAVITY_WELL") == VISE_OK);
        CHECK(reg.register_native(0xB43F5E0F3C2A7E5CULL, mock_delete_gravity_well, &st, "PED::_DELETE_GRAVITY_WELL") == VISE_OK);
        CHECK(reg.register_native(0x3811EA41E678F3BFULL, mock_return_true, &st, "PED::_DOES_GRAVITY_WELL_EXIST") == VISE_OK);
        CHECK(reg.register_native(0xAF7AB7A9697D509FULL, mock_set_time_scale, &st, "MISC::SET_TIME_SCALE") == VISE_OK);
        CHECK(reg.register_native(0x5E2192A205C1C357ULL, mock_set_weather_state, &st, "MISC::SET_CURR_WEATHER_STATE") == VISE_OK);
        CHECK(reg.register_native(0x9001C33C7F5C670EULL, mock_noop, &st, "MISC::CLEAR_OVERRIDE_WEATHER") == VISE_OK);
        CHECK(reg.register_native(0xECE1B51627A201A3ULL, mock_noop, &st, "MISC::CLEAR_WEATHER_TYPE_PERSIST") == VISE_OK);
        CHECK(reg.register_native(0x247EEB5028B53208ULL, mock_noop, &st, "MISC::_SET_WEATHER_TYPE_FROZEN") == VISE_OK);
        CHECK(reg.register_native(0xD97CF029E6C203FAULL, mock_noop, &st, "MISC::SET_RAIN") == VISE_OK);
        CHECK(reg.register_native(0x23FB56602FF3D27DULL, mock_noop, &st, "MISC::SET_WIND_SPEED") == VISE_OK);
        CHECK(reg.register_native(0xAEF05F7FC9624A4DULL, mock_noop, &st, "MISC::FORCE_LIGHTNING_FLASH") == VISE_OK);
        CHECK(reg.register_native(0x077EC09603F21411ULL, mock_beaufort, &st, "WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE") == VISE_OK);
        CHECK(reg.register_native(0x72311B09CC69CACFULL, mock_noop, &st, "WATER::SET_CALMED_WAVE_HEIGHT_SCALER") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        SimpleUiBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.watch(dir.path) == VISE_OK);

        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);

        // 1. super_powers: Click "Dash Now (NUMPAD5)" -> next tick dashes & emits telemetry!
        ui.click_label = "Dash Now (NUMPAD5)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(st.set_vel_called);
        CHECK(std::fabs(st.vel_y - 36.0f) < 0.01f); // Radians yaw=0 -> +Y north!

        // 2. session_logger_hud: Click "Save Current Spot (NUMPAD0)" -> persists warp spot!
        ui.click_label = "Save Current Spot (NUMPAD0)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(std::filesystem::is_regular_file(dir.path / ".data" / "super_powers.json"));
        CHECK(std::filesystem::is_regular_file(dir.path / ".data" / "session_logger_hud.json"));

        // 3. leonida_tour: Click "Next (]) >" -> streams collision, teleports, settles, persists!
        ui.click_label = "Next (]) >";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        for (int i = 0; i < 6; ++i)
            CHECK(host.core.dispatch(0.10) == VISE_OK);
        CHECK(st.focus_called);
        CHECK(st.teleport_called);
        CHECK(st.clear_focus_called);
        CHECK(std::filesystem::is_regular_file(dir.path / ".data" / "leonida_tour.json"));

        // 4. storm_director: Click "Hurricane" -> sets weather state + Beaufort 12, then clean restore!
        ui.click_label = "Hurricane";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.05) == VISE_OK);
        CHECK(st.weather_state_called);
        CHECK(st.beaufort_called);
        CHECK(st.last_beaufort == 12 && st.last_beaufort_enable);
        CHECK(std::filesystem::is_regular_file(dir.path / ".data" / "storm_director.json"));

        ui.click_label = "Restore Natural (-)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.05) == VISE_OK);
        CHECK(st.last_beaufort == -1 && !st.last_beaufort_enable);

        // 5. gravity_sandbox: Spawn Gravity Well ahead of +Y cam aim, toggle Bullet-Time, then Restore All!
        ui.click_label = "Spawn Gravity Well (Y)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.05) == VISE_OK);
        CHECK(st.gravity_well_called);
        CHECK(st.well_y > 210.0f); // cam_y=200 + 14m * +Y (radians yaw=0)!
        CHECK(std::filesystem::is_regular_file(dir.path / ".data" / "gravity_sandbox.json"));

        ui.click_label = "Bullet-Time: OFF (P)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.05) == VISE_OK);
        CHECK(std::fabs(st.last_time_scale - 0.35f) < 0.01f);

        ui.click_label = "Restore All (;)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.05) == VISE_OK);
        CHECK(st.delete_well_called);
        CHECK(st.entity_gravity_restored);
        CHECK(std::fabs(st.last_time_scale - 1.0f) < 0.01f);

        // Verify session_logger_hud HUD received cross-script telemetry & heading 90 deg!
        ui.click_label.clear();
        ui.hud_texts.clear();
        CHECK(host.dispatch_ui(0) == VISE_OK);
        bool saw_telemetry_event = false;
        bool saw_heading_90 = false;
        for (const auto& line : ui.hud_texts) {
            if (line.find("gravity_sandbox.") != std::string::npos ||
                line.find("storm_director.") != std::string::npos ||
                line.find("leonida_tour.") != std::string::npos)
                saw_telemetry_event = true;
            if (line.find("90") != std::string::npos)
                saw_heading_90 = true;
        }
        CHECK(saw_telemetry_event);
        CHECK(saw_heading_90);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.ui_failures == 0 && host.logs.event_failures == 0);

        host.plugin.stop();
        host.core.set_native_registry(nullptr);
    }

    // Part C: stunt_vehicle_plus in-vehicle mock smoke (Rocket Boost, Car Jump, 6-Tyre Repair, Lightshow).
    {
        TempDir veh_dir("showcases-veh");
        CHECK(!veh_dir.path.empty());
        CHECK(veh_dir.write("stunt_vehicle_plus.luau", stunt_src));

        MockShowcaseState st{};
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x2DFE46C8D8A0DAA1ULL, mock_ped_id, &st, "PLAYER::GET_PLAYER_PED") == VISE_OK);
        CHECK(reg.register_native(0xE5D157829F6B52FEULL, mock_veh_handle, &st, "PED::GET_VEHICLE_PED_IS_USING") == VISE_OK);
        CHECK(reg.register_native(0xD1F0E9882BD42914ULL, mock_return_true, &st, "ENTITY::DOES_ENTITY_EXIST") == VISE_OK);
        CHECK(reg.register_native(0x6C660BB25792A0F9ULL, mock_coords, &st, "ENTITY::GET_ENTITY_COORDS") == VISE_OK);
        CHECK(reg.register_native(0x5ACC207E04945AEFULL, mock_speed, &st, "ENTITY::GET_ENTITY_SPEED") == VISE_OK);
        CHECK(reg.register_native(0xA44F6468DBED263FULL, mock_forward_north, &st, "ENTITY::GET_ENTITY_FORWARD_VECTOR") == VISE_OK);
        CHECK(reg.register_native(0x95BE623A0D24F67EULL, mock_zero_vec3, &st, "ENTITY::GET_ENTITY_SPEED_VECTOR") == VISE_OK);
        CHECK(reg.register_native(0x91692E90E3664484ULL, mock_set_velocity, &st, "ENTITY::SET_ENTITY_VELOCITY") == VISE_OK);
        CHECK(reg.register_native(0xF8608BD96BB7A1E7ULL, mock_noop, &st, "VEHICLE::_SET_NITROUS_LEVEL") == VISE_OK);
        CHECK(reg.register_native(0xD69AB11FF2A2EE6AULL, mock_return_true, &st, "VEHICLE::IS_VEHICLE_ON_ALL_WHEELS") == VISE_OK);
        CHECK(reg.register_native(0x562E51A9867EED7DULL, mock_set_vehicle_fixed, &st, "VEHICLE::SET_VEHICLE_FIXED") == VISE_OK);
        CHECK(reg.register_native(0xE96DF8FD94B93678ULL, mock_set_tyre_fixed, &st, "VEHICLE::SET_VEHICLE_TYRE_FIXED") == VISE_OK);
        CHECK(reg.register_native(0xCAEF901A142F5B16ULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_TYRES_CAN_BURST") == VISE_OK);
        CHECK(reg.register_native(0x116EA2F58A73CB9FULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_DIRT_LEVEL") == VISE_OK);
        CHECK(reg.register_native(0x5575CDEB38C8B5A0ULL, mock_noop, &st, "VEHICLE::_SET_INTERIOR_DIRT_LEVEL") == VISE_OK);
        CHECK(reg.register_native(0x64F3F1110638A77EULL, mock_noop, &st, "VEHICLE::_RESET_ALL_VEHICLE_DIRT") == VISE_OK);
        CHECK(reg.register_native(0x74B9AB107423A466ULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_ENGINE_HEALTH") == VISE_OK);
        CHECK(reg.register_native(0x3465D18749B305EBULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_ENGINE_ON") == VISE_OK);
        CHECK(reg.register_native(0xFE1F80AD8D9CCCDAULL, mock_return_true, &st, "VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY") == VISE_OK);
        CHECK(reg.register_native(0xBF8DB1700AE93DC1ULL, mock_set_siren, &st, "VEHICLE::SET_VEHICLE_SIREN") == VISE_OK);
        CHECK(reg.register_native(0x9408EC238C9C66B2ULL, mock_set_fullbeam, &st, "VEHICLE::SET_VEHICLE_FULLBEAM") == VISE_OK);
        CHECK(reg.register_native(0x330984446DA4D737ULL, mock_noop, &st, "VEHICLE::_SET_VEHICLE_ALL_LIGHTS_ON") == VISE_OK);
        CHECK(reg.register_native(0x1561A233A564614AULL, mock_noop, &st, "VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        SimpleUiBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.watch(veh_dir.path) == VISE_OK);

        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);

        // Rocket Burst -> forward +Y velocity
        ui.click_label = "Rocket Burst (Hold X)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(st.set_vel_called && st.vel_y > 10.0f);

        // Car Jump -> upward +Z velocity
        ui.click_label = "Car Jump (B)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(st.vel_z >= 11.0f);

        // Flip & 6-Tyre Repair
        ui.click_label = "Flip & 6-Tyre Repair (V)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(st.veh_fixed_called);
        CHECK(st.tyre_fixed_count == 6);

        // Siren & Fullbeam Lightshow
        ui.click_label = "Start Lightshow (H)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(st.siren_called && st.fullbeam_called);
        CHECK(std::filesystem::is_regular_file(veh_dir.path / ".data" / "stunt_vehicle_plus.json"));

        ui.click_label.clear();
        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.ui_failures == 0 && host.logs.event_failures == 0);

        host.plugin.stop();
        host.core.set_native_registry(nullptr);
    }

    // Part D: native_inspector.luau + protagonist_switcher.luau offline + mock runtime tests.
    {
        std::string inspector_src;
        std::string switcher_src;
        CHECK(read_file_text(examples_dir / "native_inspector.luau", inspector_src));
        CHECK(read_file_text(examples_dir / "protagonist_switcher.luau", switcher_src));

        TempDir dev_dir("showcases-dev-toolkit");
        CHECK(!dev_dir.path.empty());
        CHECK(dev_dir.write("native_inspector.luau", inspector_src));
        CHECK(dev_dir.write("protagonist_switcher.luau", switcher_src));

        // D.1: Offline mode (no natives) — both scripts load, tick, and render cleanly.
        {
            Host host;
            CHECK(host.start());
            CHECK(host.watch(dev_dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.core.dispatch(0.016) == VISE_OK);
            CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
                  host.logs.event_failures == 0);
            host.plugin.stop();
        }

        // D.2: Mock 1.0.2.1 native runtime exercising bookmarks, snapshots, streaming warp,
        //      and safe Path A protagonist swapping (both partner ped & PersChar fallback).
        CHECK(dev_dir.write("test_observer.luau", R"(
            local want_dump = false
            local want_swap_jason = false

            vise.events.on("inspector:snapshot", function(p)
                assert(type(p) == "table")
                assert(type(p.heading_rad) == "number" and type(p.heading_deg) == "number")
                vise.log(string.format(
                    "obs_snap:%s:%s:%d:%s:%s:%d",
                    tostring(p.tag),
                    tostring(p.protagonist),
                    math.floor(p.heading_deg + 0.5),
                    tostring(p.ped_model),
                    tostring(p.vehicle_model),
                    math.floor(p.bookmark_count)
                ))
            end)

            vise.events.on("protagonist:swapped", function(p)
                assert(type(p) == "table")
                vise.log(string.format(
                    "obs_swap:%s->%s:%d:%s:%s",
                    tostring(p.from),
                    tostring(p.to),
                    math.floor(p.swap_count),
                    tostring(p.method),
                    tostring(p.resolve_source)
                ))
            end)

            vise.on_tick(function()
                if want_dump then
                    want_dump = false
                    vise.events.emit("inspector:dump", { tag = "remote" })
                end
                if want_swap_jason then
                    want_swap_jason = false
                    vise.events.emit("protagonist:swap", "jason")
                end
            end)

            vise.ui.on_menu(function()
                vise.ui.window("Observer", function()
                    if vise.ui.button("Emit Inspector Dump") then
                        want_dump = true
                    end
                    if vise.ui.button("Emit Protagonist Swap") then
                        want_swap_jason = true
                    end
                end)
            end)
        )"));

        constexpr uint32_t kJasonHash = 0x072B3FF4u;
        constexpr uint32_t kLuciaHash = 0xD058819Fu;
        constexpr uint64_t kJasonPedLo = 0x1111222233334444ULL;
        constexpr uint64_t kJasonPedHi = 0x5555666677778888ULL;
        constexpr uint64_t kLuciaPedLo = 0xAAAABBBBCCCCDDDDULL;
        constexpr uint64_t kLuciaPedHi = 0xEEEEFFFF11112222ULL;
        constexpr uint64_t kPersCharLo = 0x4242424242424242ULL;
        constexpr uint64_t kPersCharHi = 0x2424242424242424ULL;
        constexpr uint64_t kPedModel = 0x6B13B6B43F959856ULL;
        constexpr uint64_t kVehModel = 0x4892BE1F9E76DE37ULL;

        struct MockToolkitState {
            MockShowcaseState base{};
            uint32_t active_char = kJasonHash;
            uint32_t partner_char = kLuciaHash;
            bool partner_direct_available = true;
            bool perschar_ready = false;
            bool switch_ready = false;
            bool query_perschar_called = false;
            bool get_perschar_ped_called = false;
            int swap_calls = 0;
            bool swap_args_valid = true;
        };

        auto mock_active_ped = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            const auto& tk = *static_cast<MockToolkitState*>(u);
            if (tk.active_char == kJasonHash) {
                ctx.set_return_u64(kJasonPedLo, 0u);
                ctx.set_return_u64(kJasonPedHi, 1u);
            } else {
                ctx.set_return_u64(kLuciaPedLo, 0u);
                ctx.set_return_u64(kLuciaPedHi, 1u);
            }
            return VISE_OK;
        };
        auto mock_char_hash = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            ctx.set_return_u64(static_cast<MockToolkitState*>(u)->active_char, 0u);
            return VISE_OK;
        };
        auto mock_partner_hash = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            ctx.set_return_u64(static_cast<MockToolkitState*>(u)->partner_char, 0u);
            return VISE_OK;
        };
        auto mock_partner_ped = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            const auto& tk = *static_cast<MockToolkitState*>(u);
            if (!tk.partner_direct_available) {
                ctx.set_return_u64(0u, 0u);
                ctx.set_return_u64(0u, 1u);
                return VISE_OK;
            }
            if (tk.partner_char == kLuciaHash) {
                ctx.set_return_u64(kLuciaPedLo, 0u);
                ctx.set_return_u64(kLuciaPedHi, 1u);
            } else {
                ctx.set_return_u64(kJasonPedLo, 0u);
                ctx.set_return_u64(kJasonPedHi, 1u);
            }
            return VISE_OK;
        };
        auto mock_perschar_ready = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            ctx.set_return_u64(static_cast<MockToolkitState*>(u)->perschar_ready ? 1u : 0u, 0u);
            return VISE_OK;
        };
        auto mock_query_perschar = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& tk = *static_cast<MockToolkitState*>(u);
            tk.query_perschar_called = true;
            if (tk.perschar_ready) {
                ctx.set_return_u64(kPersCharLo, 0u);
                ctx.set_return_u64(kPersCharHi, 1u);
            } else {
                ctx.set_return_u64(0u, 0u);
                ctx.set_return_u64(0u, 1u);
            }
            return VISE_OK;
        };
        auto mock_perschar_ped = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& tk = *static_cast<MockToolkitState*>(u);
            tk.get_perschar_ped_called = true;
            if (ctx.arg_u64(0u) == kPersCharLo &&
                ctx.arg_u64(1u) == kPersCharHi) {
                if (tk.partner_char == kLuciaHash) {
                    ctx.set_return_u64(kLuciaPedLo, 0u);
                    ctx.set_return_u64(kLuciaPedHi, 1u);
                } else {
                    ctx.set_return_u64(kJasonPedLo, 0u);
                    ctx.set_return_u64(kJasonPedHi, 1u);
                }
            } else {
                ctx.set_return_u64(0u, 0u);
                ctx.set_return_u64(0u, 1u);
            }
            return VISE_OK;
        };
        auto mock_switch_ready = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            ctx.set_return_u64(static_cast<MockToolkitState*>(u)->switch_ready ? 1u : 0u, 0u);
            return VISE_OK;
        };
        auto mock_change_player_to_ped = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& tk = *static_cast<MockToolkitState*>(u);
            // Exact 5-arg ABI: playerIdx=0, targetPed(slots 1..2), bKeepTasks=0, p3=0, p4=0
            const int32_t player_idx = ctx.arg_i32(0u);
            const uint64_t ped_lo = ctx.arg_u64(1u);
            const uint64_t ped_hi = ctx.arg_u64(2u);
            const uint64_t b_keep = ctx.arg_u64(3u);
            const uint64_t p3 = ctx.arg_u64(4u);
            const uint64_t p4 = ctx.arg_u64(5u);
            const bool expected_lucia =
                (tk.partner_char == kLuciaHash &&
                 ped_lo == kLuciaPedLo && ped_hi == kLuciaPedHi);
            const bool expected_jason =
                (tk.partner_char == kJasonHash &&
                 ped_lo == kJasonPedLo && ped_hi == kJasonPedHi);
            if (player_idx != 0 || !(expected_lucia || expected_jason) ||
                b_keep != 0u || p3 != 0u || p4 != 0u) {
                tk.swap_args_valid = false;
            }
            ++tk.swap_calls;
            std::swap(tk.active_char, tk.partner_char);
            ctx.set_return_u64(1u, 0u);
            return VISE_OK;
        };
        auto mock_entity_model = [](void*, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            const uint64_t lo = ctx.arg_u64(0u);
            if (lo == MockShowcaseState::veh_lo)
                ctx.set_return_u64(kVehModel, 0u);
            else
                ctx.set_return_u64(kPedModel, 0u);
            return VISE_OK;
        };

        MockToolkitState tk{};
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x2DFE46C8D8A0DAA1ULL, mock_active_ped, &tk, "PLAYER::GET_PLAYER_PED") == VISE_OK);
        CHECK(reg.register_native(0x6BB683FC651CCE47ULL, mock_char_hash, &tk, "PLAYER::_GET_PLAYER_CHARACTER_HASH") == VISE_OK);
        CHECK(reg.register_native(0xD619914E19AA62DDULL, mock_partner_hash, &tk, "PLAYER::_GET_PARTNER_PLAYER_CHARACTER_HASH") == VISE_OK);
        CHECK(reg.register_native(0xDA47D31E9BE29968ULL, mock_partner_ped, &tk, "PLAYER::_GET_PARTNER_PED") == VISE_OK);
        CHECK(reg.register_native(0xCD0642905E055F22ULL, mock_perschar_ready, &tk, "PERSCHAR::_IS_PERSISTENT_CHARACTER_ENTITY_READY") == VISE_OK);
        CHECK(reg.register_native(0xCFF4391AEED220A9ULL, mock_query_perschar, &tk, "PERSCHAR::_QUERY_PERSCHAR_INDEX_FROM_HASH") == VISE_OK);
        CHECK(reg.register_native(0x9351E011CE38F58EULL, mock_perschar_ped, &tk, "PERSCHAR::_GET_PERSCHAR_PED_INDEX") == VISE_OK);
        CHECK(reg.register_native(0xDDDB538E4C474272ULL, mock_return_false, &tk, "PLAYER::_GET_PLAYER_CHARACTER_SWAP_ACTIVE") == VISE_OK);
        CHECK(reg.register_native(0x317FC19343F91A7BULL, mock_switch_ready, &tk, "PLAYER::_IS_PROTAGONIST_PED_READY_FOR_SWITCH") == VISE_OK);
        CHECK(reg.register_native(0x0AB768C90340657CULL, mock_change_player_to_ped, &tk, "PLAYER::_CHANGE_PLAYER_TO_PED") == VISE_OK);
        CHECK(reg.register_native(0xD1F0E9882BD42914ULL, mock_return_true, &tk.base, "ENTITY::DOES_ENTITY_EXIST") == VISE_OK);
        CHECK(reg.register_native(0x6C660BB25792A0F9ULL, mock_coords, &tk.base, "ENTITY::GET_ENTITY_COORDS") == VISE_OK);
        CHECK(reg.register_native(0x91D0AAF83DCF226AULL, mock_heading_rad, &tk.base, "ENTITY::GET_ENTITY_HEADING") == VISE_OK);
        CHECK(reg.register_native(0x6DEF2C9A2589560CULL, mock_entity_model, &tk, "ENTITY::GET_ENTITY_MODEL") == VISE_OK);
        CHECK(reg.register_native(0x5ACC207E04945AEFULL, mock_speed, &tk.base, "ENTITY::GET_ENTITY_SPEED") == VISE_OK);
        CHECK(reg.register_native(0xE5D157829F6B52FEULL, mock_veh_handle, &tk.base, "PED::GET_VEHICLE_PED_IS_USING") == VISE_OK);
        CHECK(reg.register_native(0x294E68AB82610485ULL, mock_noop, &tk.base, "ENTITY::FREEZE_ENTITY_POSITION") == VISE_OK);
        CHECK(reg.register_native(0x99BABF1DDA091077ULL, mock_set_focus, &tk.base, "STREAMING::SET_FOCUS_POS_AND_VEL") == VISE_OK);
        CHECK(reg.register_native(0xAF2E76B07C5728E9ULL, mock_noop, &tk.base, "STREAMING::REQUEST_ADDITIONAL_COLLISION_AT_COORD") == VISE_OK);
        CHECK(reg.register_native(0x9D5FCC36F5C8DF0EULL, mock_noop, &tk.base, "STREAMING::REQUEST_COLLISION_AT_COORD") == VISE_OK);
        CHECK(reg.register_native(0xEC63BA54940423B9ULL, mock_return_true, &tk.base, "ENTITY::HAS_COLLISION_LOADED_AROUND_POSITION") == VISE_OK);
        CHECK(reg.register_native(0x53E25C7ADC65CCAEULL, mock_set_coords_no_off, &tk.base, "ENTITY::SET_ENTITY_COORDS_NO_OFFSET") == VISE_OK);
        CHECK(reg.register_native(0xBA3B9AE430D463F9ULL, mock_set_heading, &tk.base, "ENTITY::SET_ENTITY_HEADING") == VISE_OK);
        CHECK(reg.register_native(0x6188D2D66A786EC4ULL, mock_return_true, &tk.base, "ENTITY::PLACE_ENTITY_ON_GROUND_PROPERLY") == VISE_OK);
        CHECK(reg.register_native(0xFE1F80AD8D9CCCDAULL, mock_return_true, &tk.base, "VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY") == VISE_OK);
        CHECK(reg.register_native(0x1B6C104179335083ULL, mock_clear_focus, &tk.base, "STREAMING::CLEAR_FOCUS") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        SimpleUiBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.watch(dev_dir.path) == VISE_OK);

        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);

        auto has_log = [&](std::string_view needle) {
            for (const auto& line : host.logs.infos) {
                if (line.find(needle) != std::string::npos)
                    return true;
            }
            return false;
        };

        // 1. native_inspector: Bookmark current spot -> persists to native_inspector.json
        ui.click_label = "Bookmark Now (F6)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        const auto inspector_json_path = dev_dir.path / ".data" / "native_inspector.json";
        CHECK(std::filesystem::is_regular_file(inspector_json_path));
        std::string inspector_json;
        CHECK(read_file_text(inspector_json_path, inspector_json));
        CHECK(inspector_json.find("\"bookmarks\"") != std::string::npos);
        CHECK(inspector_json.find("\"Jason\"") != std::string::npos);
        CHECK(inspector_json.find("0x6B13B6B43F959856") != std::string::npos);
        CHECK(inspector_json.find("0x4892BE1F9E76DE37") != std::string::npos);

        // 2. native_inspector: Dump Snapshot -> emits "inspector:snapshot" with radians->90deg!
        ui.click_label = "Dump Snapshot (F7)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(has_log("obs_snap:menu:Jason:90:0x6B13B6B43F959856:0x4892BE1F9E76DE37:1"));

        // 3. native_inspector: Programmatic "inspector:dump" event from peer script!
        ui.click_label = "Emit Inspector Dump";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(has_log("obs_snap:remote:Jason:90:0x6B13B6B43F959856:0x4892BE1F9E76DE37:1"));

        // 4. native_inspector: Cycle & Warp Bookmark -> collision-streaming teleport with radian heading!
        ui.click_label = "Cycle & Warp Bookmark (F8)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        for (int i = 0; i < 6; ++i)
            CHECK(host.core.dispatch(0.10) == VISE_OK);
        CHECK(tk.base.focus_called);
        CHECK(tk.base.teleport_called);
        CHECK(tk.base.heading_called);
        CHECK(std::fabs(tk.base.tp_heading - 1.5707963f) < 0.01f);
        CHECK(tk.base.clear_focus_called);

        // 5. protagonist_switcher: Refuses swap cleanly when partner ped is not ready!
        tk.switch_ready = false;
        ui.click_label = "Swap to Partner (F9)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(tk.swap_calls == 0);
        CHECK(has_log("not ready for switch"));

        // 6. protagonist_switcher: Safe Path A swap Jason -> Lucia via _GET_PARTNER_PED!
        tk.switch_ready = true;
        tk.partner_direct_available = true;
        ui.click_label = "Swap to Partner (F9)";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(tk.swap_calls == 1);
        CHECK(tk.swap_args_valid);
        CHECK(has_log("obs_swap:Jason->Lucia:1:path_a_sync:partner_ped"));
        const auto switcher_json_path = dev_dir.path / ".data" / "protagonist_switcher.json";
        CHECK(std::filesystem::is_regular_file(switcher_json_path));
        std::string switcher_json;
        CHECK(read_file_text(switcher_json_path, switcher_json));
        CHECK(switcher_json.find("\"swap_count\"") != std::string::npos);

        // 7. protagonist_switcher: PersChar fallback (_QUERY_PERSCHAR_INDEX_FROM_HASH ->
        //    _GET_PERSCHAR_PED_INDEX) triggered via cross-script "protagonist:swap" event!
        tk.partner_direct_available = false;
        tk.perschar_ready = true;
        ui.click_label = "Emit Protagonist Swap";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(tk.query_perschar_called);
        CHECK(tk.get_perschar_ped_called);
        CHECK(tk.swap_calls == 2);
        CHECK(tk.swap_args_valid);
        CHECK(has_log("obs_swap:Lucia->Jason:2:path_a_sync:perschar_lookup"));

        ui.click_label.clear();
        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.ui_failures == 0 && host.logs.event_failures == 0);

        host.plugin.stop();
        host.core.set_native_registry(nullptr);
    }

    // Part E: chaos_sandbox.luau offline + mock 1.0.2.1 runtime tests (Ghost Town 0x,
    //         Leonida Rush Hour 3x cap + density, 4-cell Clear Area, vise.timer.every waves).
    {
        std::string chaos_src;
        CHECK(read_file_text(examples_dir / "chaos_sandbox.luau", chaos_src));

        TempDir chaos_dir("showcases-chaos");
        CHECK(!chaos_dir.path.empty());
        CHECK(chaos_dir.write("chaos_sandbox.luau", chaos_src));

        // E.1: Offline mode (no natives) — loads cleanly and showcases vise.joaat + vise.mm3_64.
        {
            Host host;
            CHECK(host.start());
            CHECK(host.watch(chaos_dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.core.dispatch(0.016) == VISE_OK);
            CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
                  host.logs.timer_failures == 0 && host.logs.event_failures == 0);
            bool saw_offline = false;
            for (const auto& line : host.logs.infos) {
                if (line.find("chaos_sandbox: offline mode") != std::string::npos &&
                    line.find("0xB677829F") != std::string::npos &&
                    line.find("0x4892BE1F9E76DE37") != std::string::npos) {
                    saw_offline = true;
                }
            }
            CHECK(saw_offline);
            host.plugin.stop();
        }

        // E.2: Mock 1.0.2.1 runtime with observer script for events & fast timer interval.
        CHECK(chaos_dir.write("z_chaos_observer.luau", R"(
            local want_fast_interval = false
            vise.events.on("chaos_sandbox:wave", function(p)
                assert(type(p) == "table")
                vise.log(string.format(
                    "chaos_obs_wave:%d:%s:0x%08X:%d:%s:%s:%s",
                    math.floor(p.wave_count),
                    tostring(p.name),
                    math.floor(p.weather_hash),
                    math.floor(p.beaufort),
                    tostring(p.model_name),
                    tostring(p.model_hash64),
                    tostring(p.model_valid)
                ))
            end)
            vise.events.on("chaos_sandbox:cleared", function(p)
                assert(type(p) == "table")
                vise.log(string.format("chaos_obs_clear:%d:%.0f", math.floor(p.clear_count), p.radius))
            end)
            vise.on_tick(function()
                if want_fast_interval then
                    want_fast_interval = false
                    vise.events.emit("chaos_sandbox:set_interval", 50)
                end
            end)
            vise.ui.on_menu(function()
                vise.ui.window("ChaosObserver", function()
                    if vise.ui.button("Set Fast Wave Interval") then
                        want_fast_interval = true
                    end
                end)
            end)
        )"));

        struct MockChaosState {
            float last_veh_cap = -1.0f;
            float last_veh_mult = -1.0f;
            float last_road_mult = -1.0f;
            float last_ped_mult = -1.0f;
            float last_scen_mult = -1.0f;
            float last_wander_mult = -1.0f;
            bool clear_veh_pop_called = false;
            bool clear_ped_pop_called = false;
            bool fill_veh_pop_called = false;
            bool fill_ped_pop_called = false;
            bool clear_area_called = false;
            uint32_t clear_area_args = 0u;
            float clear_area_radius = 0.0f;
            uint64_t clear_area_mask = 999u;
            uint32_t last_weather_hash = 0u;
            int32_t last_beaufort = -99;
            int lightning_count = 0;
            uint64_t last_model_probe = 0u;
        };

        auto mock_veh_cap = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_veh_cap = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_veh_mult = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_veh_mult = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_road_mult = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_road_mult = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_ped_mult = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_ped_mult = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_scen_mult = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_scen_mult = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_wander_mult = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_wander_mult = ctx.arg_f32(0u);
            return VISE_OK;
        };
        auto mock_clear_veh_pop = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->clear_veh_pop_called = true;
            return VISE_OK;
        };
        auto mock_clear_ped_pop = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->clear_ped_pop_called = true;
            return VISE_OK;
        };
        auto mock_fill_veh_pop = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->fill_veh_pop_called = true;
            return VISE_OK;
        };
        auto mock_fill_ped_pop = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->fill_ped_pop_called = true;
            return VISE_OK;
        };
        auto mock_clear_area = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& cs = *static_cast<MockChaosState*>(u);
            cs.clear_area_called = true;
            cs.clear_area_args = ctx.arg_count;
            cs.clear_area_radius = ctx.arg_f32(2u);
            cs.clear_area_mask = ctx.arg_u64(3u);
            return VISE_OK;
        };
        auto mock_weather_type = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_weather_hash = static_cast<uint32_t>(ctx.arg_u64(0u));
            return VISE_OK;
        };
        auto mock_chaos_beaufort = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_beaufort = ctx.arg_i32(0u);
            return VISE_OK;
        };
        auto mock_lightning = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            ++static_cast<MockChaosState*>(u)->lightning_count;
            return VISE_OK;
        };
        auto mock_is_model_valid = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            static_cast<MockChaosState*>(u)->last_model_probe = ctx.arg_u64(0u);
            ctx.set_return_u64(1u, 0u);
            return VISE_OK;
        };

        MockChaosState cs{};
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x6471F11FF69D8A77ULL, mock_ped_id, &cs, "PLAYER::PLAYER_PED_ID") == VISE_OK);
        CHECK(reg.register_native(0x6C660BB25792A0F9ULL, mock_coords, &cs, "ENTITY::GET_ENTITY_COORDS") == VISE_OK);
        CHECK(reg.register_native(0x5500241FDEFFE663ULL, mock_veh_cap, &cs, "VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP") == VISE_OK);
        CHECK(reg.register_native(0x03D84ECC9F9C8B14ULL, mock_veh_mult, &cs, "VEHICLE::SET_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME") == VISE_OK);
        CHECK(reg.register_native(0x48E24B3273B0167DULL, mock_road_mult, &cs, "VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_ON_ROADS_THIS_FRAME") == VISE_OK);
        CHECK(reg.register_native(0xDDC1721536129101ULL, mock_clear_veh_pop, &cs, "VEHICLE::_CLEAR_AMBIENT_VEHICLE_POPULATION") == VISE_OK);
        CHECK(reg.register_native(0xCFD94ED0E00FF24BULL, mock_fill_veh_pop, &cs, "VEHICLE::INSTANTLY_FILL_VEHICLE_POPULATION") == VISE_OK);
        CHECK(reg.register_native(0x20E10293D13ADD21ULL, mock_ped_mult, &cs, "PED::SET_PED_DENSITY_MULTIPLIER_THIS_FRAME") == VISE_OK);
        CHECK(reg.register_native(0x5E3FC76785AA9EBCULL, mock_scen_mult, &cs, "PED::SET_SCENARIO_PED_DENSITY_MULTIPLIER_THIS_FRAME") == VISE_OK);
        CHECK(reg.register_native(0x1DF591DA54F2AAC0ULL, mock_wander_mult, &cs, "PED::_SET_WANDERING_PED_DENSITY_MULTIPLIER_THIS_FRAME") == VISE_OK);
        CHECK(reg.register_native(0x61911F28A157AEF7ULL, mock_clear_ped_pop, &cs, "PED::_CLEAR_ALL_PED_POPULATION") == VISE_OK);
        CHECK(reg.register_native(0xF06B837EB8A6338CULL, mock_fill_ped_pop, &cs, "PED::INSTANTLY_FILL_PED_POPULATION") == VISE_OK);
        CHECK(reg.register_native(0x15882A4EC477D569ULL, mock_clear_area, &cs, "MISC::CLEAR_AREA") == VISE_OK);
        CHECK(reg.register_native(0x01F6A4A5A6E8B0E5ULL, mock_weather_type, &cs, "MISC::SET_WEATHER_TYPE") == VISE_OK);
        CHECK(reg.register_native(0x9001C33C7F5C670EULL, mock_noop, &cs, "MISC::CLEAR_OVERRIDE_WEATHER") == VISE_OK);
        CHECK(reg.register_native(0xECE1B51627A201A3ULL, mock_noop, &cs, "MISC::CLEAR_WEATHER_TYPE_PERSIST") == VISE_OK);
        CHECK(reg.register_native(0x247EEB5028B53208ULL, mock_noop, &cs, "MISC::_SET_WEATHER_TYPE_FROZEN") == VISE_OK);
        CHECK(reg.register_native(0x23FB56602FF3D27DULL, mock_noop, &cs, "MISC::SET_WIND_SPEED") == VISE_OK);
        CHECK(reg.register_native(0xAEF05F7FC9624A4DULL, mock_lightning, &cs, "MISC::FORCE_LIGHTNING_FLASH") == VISE_OK);
        CHECK(reg.register_native(0x077EC09603F21411ULL, mock_chaos_beaufort, &cs, "WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE") == VISE_OK);
        CHECK(reg.register_native(0xF848F103C6D37271ULL, mock_is_model_valid, &cs, "STREAMING::IS_MODEL_VALID") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        SimpleUiBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.watch(chaos_dir.path) == VISE_OK);

        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);

        auto has_chaos_log = [&](std::string_view needle) {
            for (const auto& line : host.logs.infos) {
                if (line.find(needle) != std::string::npos)
                    return true;
            }
            return false;
        };

        // 1. Toggle Ghost Town Mode (0x) -> zeroes cap & all 5 per-frame density setters!
        ui.click_label = "Ghost Town Mode (0x) [NUM4]";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(cs.clear_veh_pop_called && cs.clear_ped_pop_called);
        CHECK(std::fabs(cs.last_veh_cap - 0.0f) < 0.001f);
        CHECK(std::fabs(cs.last_veh_mult - 0.0f) < 0.001f);
        CHECK(std::fabs(cs.last_road_mult - 0.0f) < 0.001f);
        CHECK(std::fabs(cs.last_ped_mult - 0.0f) < 0.001f);
        CHECK(std::fabs(cs.last_scen_mult - 0.0f) < 0.001f);
        CHECK(std::fabs(cs.last_wander_mult - 0.0f) < 0.001f);

        // 2. Toggle Leonida Rush Hour (3x Chaos) -> raises persistent cap to 3.0f & sets 3.0f!
        ui.click_label = "Leonida Rush Hour (3x Chaos) [NUM7]";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(cs.fill_veh_pop_called && cs.fill_ped_pop_called);
        CHECK(std::fabs(cs.last_veh_cap - 3.0f) < 0.001f);
        CHECK(std::fabs(cs.last_veh_mult - 3.0f) < 0.001f);
        CHECK(std::fabs(cs.last_road_mult - 3.0f) < 0.001f);
        CHECK(std::fabs(cs.last_ped_mult - 3.0f) < 0.001f);

        // 3. Clear Area (100m) -> exact 4-cell MISC::CLEAR_AREA!
        ui.click_label = "Clear Area (100m) [DEL]";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(cs.clear_area_called);
        CHECK(cs.clear_area_args == 4u);
        CHECK(std::fabs(cs.clear_area_radius - 100.0f) < 0.01f);
        CHECK(cs.clear_area_mask == 0u);
        CHECK(has_chaos_log("chaos_obs_clear:1:100"));

        // 4. Timed Chaos Events via vise.timer.every -> fires hurricane & rain waves with joaat + mm3_64!
        ui.click_label = "Set Fast Wave Interval";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);

        ui.click_label = "Start Timed Chaos Events [*]";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK); // Starts 50ms vise.timer.every
        CHECK(host.core.dispatch(0.060) == VISE_OK); // Wave #1: Hurricane Surge (THUNDER, B12, rhino)
        CHECK(cs.last_weather_hash == 0xB677829Fu);
        CHECK(cs.last_beaufort == 12);
        CHECK(cs.lightning_count == 1);
        CHECK(cs.last_model_probe == 0x833F7939ECB6A4E3ULL);
        CHECK(has_chaos_log("chaos_obs_wave:1:Hurricane Surge:0xB677829F:12:rhino:0x833F7939ECB6A4E3:true"));

        CHECK(host.core.dispatch(0.060) == VISE_OK); // Wave #2: Tropical Downpour (RAIN, B8, alligator)
        CHECK(cs.last_weather_hash == 0x54A69840u);
        CHECK(cs.last_beaufort == 8);
        CHECK(cs.last_model_probe == 0xE16499EB1B7A6734ULL);
        CHECK(has_chaos_log("chaos_obs_wave:2:Tropical Downpour:0x54A69840:8:a_c_alligator_01:0xE16499EB1B7A6734:true"));

        // 5. Restore Normal -> resets cap to 1.0f, Beaufort to -1, cancels timer, persists JSON!
        ui.click_label = "Restore Normal [/]";
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(std::fabs(cs.last_veh_cap - 1.0f) < 0.001f);
        CHECK(cs.last_beaufort == -1);

        // Verify cancelled timer never fires a 3rd wave.
        CHECK(host.core.dispatch(0.200) == VISE_OK);
        CHECK(!has_chaos_log("chaos_obs_wave:3:"));
        CHECK(std::filesystem::is_regular_file(chaos_dir.path / ".data" / "chaos_sandbox.json"));

        ui.click_label.clear();
        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.ui_failures == 0 && host.logs.event_failures == 0 &&
              host.logs.timer_failures == 0);

        host.plugin.stop();
        host.core.set_native_registry(nullptr);
    }

    return true;
}

#if defined(__linux__)
// What a child with process_vm_readv refused reads: memory the parent set up before the fork.
struct RefusedReadInputs {
    const char* text = nullptr;         // "Vice City"
    const char* ends_at_edge = nullptr; // "abc", its terminator on the last readable byte
    const char* runs_out = nullptr;     // three readable bytes, then an unreadable page
    const char* pages = nullptr;        // readable pages of text, terminated at the very end
    std::size_t pages_size = 0;
    char* room = nullptr;               // pages_size bytes to copy into
};

constexpr int refusal_not_set_up = 77;

// Runs in a forked child. Makes the kernel refuse process_vm_readv with `refusal`, the way
// container and Flatpak seccomp profiles do, then expects the guarded reads to behave as
// they do everywhere else. Returns 0, the number of the first check that failed, or
// refusal_not_set_up when this system does not allow the filter.
int guarded_reads_with_vm_read_refused(int refusal, const RefusedReadInputs& in) noexcept
{
    sock_filter filter[] = {
        {static_cast<std::uint16_t>(BPF_LD | BPF_W | BPF_ABS), 0, 0,
         static_cast<std::uint32_t>(offsetof(seccomp_data, nr))},
        {static_cast<std::uint16_t>(BPF_JMP | BPF_JEQ | BPF_K), 0, 1,
         static_cast<std::uint32_t>(__NR_process_vm_readv)},
        {static_cast<std::uint16_t>(BPF_RET | BPF_K), 0, 0,
         static_cast<std::uint32_t>(SECCOMP_RET_ERRNO |
                                    (static_cast<std::uint32_t>(refusal) & SECCOMP_RET_DATA))},
        {static_cast<std::uint16_t>(BPF_RET | BPF_K), 0, 0,
         static_cast<std::uint32_t>(SECCOMP_RET_ALLOW)},
    };
    sock_fprog program{static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])), filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1ul, 0ul, 0ul, 0ul) != 0 ||
        prctl(PR_SET_SECCOMP, static_cast<unsigned long>(SECCOMP_MODE_FILTER), &program) != 0) {
        return refusal_not_set_up;
    }
    char probe = 0;
    const iovec local{&probe, 1u};
    const iovec remote{const_cast<char*>(in.text), 1u};
    errno = 0;
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != -1 || errno != refusal)
        return refusal_not_set_up;

    using vise::luau::read_bytes;
    using vise::luau::read_c_string;
    const auto addr = [](const void* p) noexcept {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    };
    int check = 0;
    const auto failed = [&check](bool held) noexcept {
        ++check;
        return !held;
    };
    char out[64] = {};

    // 1-2: readable memory is read.
    if (failed(read_bytes(addr(in.text), out, 4u) && std::memcmp(out, "Vice", 4u) == 0))
        return check;
    auto got = read_c_string(addr(in.text), out, sizeof(out));
    if (failed(got.ok && got.length == 9u && std::memcmp(out, "Vice City", 9u) == 0))
        return check;
    // 3-4: an unreadable page is reported, not faulted on.
    if (failed(!read_bytes(addr(in.runs_out + 3), out, 1u)))
        return check;
    if (failed(!read_c_string(addr(in.runs_out + 3), out, sizeof(out)).ok))
        return check;
    // 5-9: reads stop exactly at the edge of what is readable.
    if (failed(read_bytes(addr(in.runs_out), out, 3u) && std::memcmp(out, "xxx", 3u) == 0))
        return check;
    if (failed(!read_bytes(addr(in.runs_out), out, 4u)))
        return check;
    got = read_c_string(addr(in.ends_at_edge), out, sizeof(out));
    if (failed(got.ok && got.length == 3u && std::memcmp(out, "abc", 3u) == 0))
        return check;
    if (failed(!read_c_string(addr(in.runs_out), out, sizeof(out)).ok))
        return check;
    got = read_c_string(addr(in.runs_out), out, 3u);
    if (failed(got.ok && got.length == 3u && std::memcmp(out, "xxx", 3u) == 0))
        return check;
    // 10-11: a read spanning several pages.
    if (failed(read_bytes(addr(in.pages), in.room, in.pages_size) &&
               std::memcmp(in.room, in.pages, in.pages_size) == 0)) {
        return check;
    }
    got = read_c_string(addr(in.pages), in.room, in.pages_size);
    if (failed(got.ok && got.length == in.pages_size - 1u))
        return check;
    // 12: an address above where x86-64 user space ends is refused, not faulted on.
    if (failed(!read_bytes(0x0000800000000000ull, out, 1u)))
        return check;
    return 0;
}

// Runs the checks above in a child of their own (a seccomp filter cannot be taken off again)
// and returns what they returned, or -1 when the child could not be run or did not exit
// normally: a read that faulted ends it with a signal.
int run_with_vm_read_refused(int refusal, const RefusedReadInputs& in) noexcept
{
    const pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0)
        _exit(guarded_reads_with_vm_read_refused(refusal, in));
    int status = 0;
    pid_t waited = 0;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}
#endif

bool runtime_diagnostics_and_telemetry()
{
#if defined(_WIN32)
    constexpr std::string_view expected_platform = "windows";
#elif defined(__linux__)
    constexpr std::string_view expected_platform = "linux";
#else
    constexpr std::string_view expected_platform = "unknown";
#endif

    // Part 1: Queue-source mode verifying version(), platform(), stats() tick progression,
    // active_listeners matching events.on/off, storage_keys matching storage.set/remove/clear,
    // and finite non-negative uptime_ms / last_tick_us / max_tick_us.
    {
        Host host;
        CHECK(host.start());

        std::string script = R"(
            local function is_finite_nonneg(v)
                return type(v) == "number" and v == v and v >= 0 and v < math.huge
            end

            -- Read-only protection on global vise table fields.
            local ok_v = pcall(function() vise.version = nil end)
            local ok_p = pcall(function() vise.platform = nil end)
            local ok_s = pcall(function() vise.stats = nil end)
            assert(not ok_v and not ok_p and not ok_s)

            -- vise.version()
            local ver = vise.version()
            assert(type(ver) == "table")
            assert(ver.version == "0.2.0")
            assert(ver.abi_major == 1)
            assert(ver.abi_minor == 4)
            assert(ver.engine == "luau")

            -- vise.platform()
            local plat = vise.platform()
            assert(plat == ")";
        script += expected_platform;
        script += R"(")

            local init_tok = vise.events.on("diag:init", function() end)
            assert(type(init_tok) == "number" and init_tok >= 1)

            local step = 0
            local prev_ticks = 0
            local prev_uptime = -1
            local prev_max_us = -1
            local tok_b = 0

            vise.on_tick(function()
                step += 1
                local s = vise.stats()
                assert(type(s) == "table")
                assert(is_finite_nonneg(s.uptime_ms))
                assert(is_finite_nonneg(s.last_tick_us))
                assert(is_finite_nonneg(s.max_tick_us))
                assert(s.max_tick_us >= s.last_tick_us)
                assert(s.uptime_ms >= prev_uptime)
                assert(s.max_tick_us >= prev_max_us)
                assert(s.ticks > prev_ticks)
                assert(s.scripts_loaded == 1)

                prev_ticks = s.ticks
                prev_uptime = s.uptime_ms
                prev_max_us = s.max_tick_us

                if step == 1 then
                    assert(s.ticks == 1)
                    assert(s.active_listeners == 1)
                    assert(s.storage_keys == 0)

                    -- Verify active_listeners tracks events.on / events.off live.
                    local tok_a = vise.events.on("diag:a", function() end)
                    tok_b = vise.events.on("diag:b", function() end)
                    assert(vise.stats().active_listeners == 3)
                    assert(vise.events.off(tok_a) == true)
                    assert(vise.stats().active_listeners == 2)
                    assert(vise.events.off(tok_a) == false)
                    assert(vise.stats().active_listeners == 2)

                    -- Verify storage_keys tracks set / overwrite / remove / nil-delete.
                    assert(vise.storage.set("alpha", 42) == true)
                    assert(vise.stats().storage_keys == 1)
                    assert(vise.storage.set("beta", "hello") == true)
                    assert(vise.stats().storage_keys == 2)
                    assert(vise.storage.set("alpha", 99) == true)
                    assert(vise.stats().storage_keys == 2)
                    assert(vise.storage.remove("alpha") == true)
                    assert(vise.stats().storage_keys == 1)
                    assert(vise.storage.set("beta", nil) == true)
                    assert(vise.stats().storage_keys == 0)

                    assert(vise.storage.set("gamma", true) == true)
                    assert(vise.storage.set("delta", { 1, 2, 3 }) == true)
                    assert(vise.stats().storage_keys == 2)
                    vise.log("diag_step_1_ok")
                elseif step == 2 then
                    assert(s.ticks == 2)
                    assert(s.active_listeners == 2)
                    assert(s.storage_keys == 2)
                    assert(vise.events.off(tok_b) == true)
                    assert(vise.events.off(init_tok) == true)
                    assert(vise.stats().active_listeners == 0)
                    assert(vise.storage.clear() == true)
                    assert(vise.stats().storage_keys == 0)
                    vise.log("diag_step_2_ok")
                elseif step == 3 then
                    assert(s.ticks == 3)
                    assert(s.active_listeners == 0)
                    assert(s.storage_keys == 0)
                    vise.log("diag_step_3_ok")
                end
            end)
        )";

        CHECK(host.queue(script) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.event_failures == 0);
        CHECK(host.logs.infos.size() == 3u);
        CHECK(host.logs.infos[0] == "diag_step_1_ok");
        CHECK(host.logs.infos[1] == "diag_step_2_ok");
        CHECK(host.logs.infos[2] == "diag_step_3_ok");
        host.plugin.stop();
    }

    // Part 2: Watch-directory multi-script + HUD callback + script unload tracking.
    {
        TempDir dir("diag-watch");
        CHECK(!dir.path.empty());

        CHECK(dir.write("a.luau", R"(
            assert(vise.storage.set("a1", 1) == true)
            assert(vise.storage.set("a2", 2) == true)
            vise.events.on("diag:multi", function() end)

            vise.on_tick(function()
                local s = vise.stats()
                assert(s.uptime_ms >= 0 and s.uptime_ms == s.uptime_ms and s.uptime_ms < math.huge)
                assert(s.last_tick_us >= 0 and s.last_tick_us == s.last_tick_us and s.last_tick_us < math.huge)
                assert(s.max_tick_us >= s.last_tick_us and s.max_tick_us < math.huge)
                vise.log(string.format(
                    "multi:%d:%d:%d:%d",
                    math.floor(s.ticks),
                    math.floor(s.scripts_loaded),
                    math.floor(s.active_listeners),
                    math.floor(s.storage_keys)
                ))
            end)

            vise.ui.on_hud(function()
                local s = vise.stats()
                vise.ui.draw_text(
                    0, 0,
                    string.format("hud:%d:%d:%d",
                        math.floor(s.scripts_loaded),
                        math.floor(s.active_listeners),
                        math.floor(s.storage_keys)),
                    1, 1, 1, 1
                )
            end)
        )"));

        CHECK(dir.write("b.luau", R"(
            assert(vise.storage.set("b1", "only") == true)
            vise.events.on("diag:multi", function() end)
            vise.events.on("diag:other", function() end)
        )"));

        Host host;
        CHECK(host.start());
        SimpleUiBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.watch(dir.path) == VISE_OK);

        // Two polls at 0.25s load both scripts (ticks 1 and 2).
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "multi:2:2:3:3");

        // HUD callback also observes accurate stats without errors.
        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.ui_failures == 0);
        CHECK(ui.hud_texts.size() == 1u && ui.hud_texts[0] == "hud:2:3:3");

        // Remove b.luau and poll twice -> scripts_loaded=1, active_listeners=1, storage_keys=2.
        CHECK(std::filesystem::remove(dir.path / "b.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "multi:4:1:1:2");

        host.plugin.stop();
    }

    // Part 3: Native pack_native_args() rejects NaN/Inf on f32 and all 3 vec3 components.
    {
        unsigned f32_calls = 0;
        unsigned vec3_calls = 0;
        auto mock_f32 = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            ++(*static_cast<unsigned*>(u));
            return VISE_OK;
        };
        auto mock_vec3 = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            ++(*static_cast<unsigned*>(u));
            return VISE_OK;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x1111111111111111ULL, mock_f32, &f32_calls, "TEST::SET_F32") ==
              VISE_OK);
        CHECK(reg.register_native(0x2222222222222222ULL, mock_vec3, &vec3_calls,
                                  "TEST::SET_VEC3") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                local nan = 0 / 0
                local inf = math.huge
                local ninf = -math.huge
                local ovf = 1e300

                assert(not pcall(vise.native.call, "TEST::SET_F32", "f32->", nan))
                assert(not pcall(vise.native.call, "TEST::SET_F32", "f32->", inf))
                assert(not pcall(vise.native.call, "TEST::SET_F32", "f32->", ninf))
                assert(not pcall(vise.native.call, "TEST::SET_F32", "f32->", ovf))
                vise.native.call("TEST::SET_F32", "f32->", 1.5)

                assert(not pcall(vise.native.call, "TEST::SET_VEC3", "vec3->", nan, 0, 0))
                assert(not pcall(vise.native.call, "TEST::SET_VEC3", "vec3->", 0, inf, 0))
                assert(not pcall(vise.native.call, "TEST::SET_VEC3", "vec3->", 0, 0, ninf))
                assert(not pcall(vise.native.call, "TEST::SET_VEC3", "vec3->", 0, 0, ovf))
                vise.native.call("TEST::SET_VEC3", "vec3->", 1.0, -2.5, 3.25)

                vise.log("native_finite_ok")
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_finite_ok");
        CHECK(f32_calls == 1u && vec3_calls == 1u);
        host.plugin.stop();
    }

    // Part 3b: buf arguments pass the address of a Luau buffer's bytes; buf returns, empty
    // buffers and non-buffer values are rejected before the native runs.
    {
        struct BufSeen {
            unsigned calls = 0;
            std::string text;
            uint64_t second = 0;
        } seen;
        auto mock_buf = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& s = *static_cast<BufSeen*>(u);
            ++s.calls;
            const auto* bytes =
                reinterpret_cast<const char*>(static_cast<std::uintptr_t>(ctx.arg_u64(0)));
            s.text = bytes ? std::string(bytes + 0x28) : std::string();
            s.second = ctx.arg_u64(1);
            return VISE_OK;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x3333333333333333ULL, mock_buf, &seen, "TEST::TAKE_BUF") ==
              VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                local text = "Hello"
                local b = buffer.create(0x28 + #text + 1)
                buffer.writestring(b, 0x28, text)
                assert(not pcall(vise.native.call, "TEST::TAKE_BUF", "->buf"))
                assert(not pcall(vise.native.call, "TEST::TAKE_BUF", "buf,u32->", buffer.create(0), 7))
                assert(not pcall(vise.native.call, "TEST::TAKE_BUF", "buf,u32->", "Hello", 7))
                vise.native.call("TEST::TAKE_BUF", "buf,u32->", b, 7)
                vise.log("native_buf_ok")
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_buf_ok");
        CHECK(seen.calls == 1u && seen.text == "Hello" && seen.second == 7u);
        host.plugin.stop();
    }

    // Part 3b2: game code reads and writes vector out-params with aligned 16-byte moves
    // (movaps), so every buf argument reaches the native 16-byte aligned, whatever the size of
    // the Luau buffer, and what the native wrote there is in the Luau buffer afterwards. One
    // buffer passed twice is one address, as it always was.
    {
        struct AlignSeen {
            unsigned calls = 0;
            unsigned misaligned = 0;
            unsigned twice_calls = 0;
            unsigned twice_apart = 0;
        } aligned_seen;
        auto mock_aligned = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& s = *static_cast<AlignSeen*>(u);
            ++s.calls;
            const auto vec_addr = static_cast<std::uintptr_t>(ctx.arg_u64(0));
            const auto word_addr = static_cast<std::uintptr_t>(ctx.arg_u64(1));
            if ((vec_addr & 15u) != 0u || (word_addr & 15u) != 0u) {
                ++s.misaligned;
                return VISE_OK;
            }
            auto* vec = reinterpret_cast<float*>(vec_addr);
            const float in = vec[0];
            vec[0] = in + 1.0f;
            vec[1] = 2.0f;
            vec[2] = 3.0f;
            vec[3] = 0.0f;
            *reinterpret_cast<uint32_t*>(word_addr) = 0xABCD1234u;
            return VISE_OK;
        };
        // Writes through its first argument only.
        auto mock_twice = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& s = *static_cast<AlignSeen*>(u);
            ++s.twice_calls;
            const auto first = static_cast<std::uintptr_t>(ctx.arg_u64(0));
            if (first != static_cast<std::uintptr_t>(ctx.arg_u64(1)))
                ++s.twice_apart;
            *reinterpret_cast<float*>(first) = 7.0f;
            return VISE_OK;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x3434343434343434ULL, mock_aligned, &aligned_seen,
                                  "TEST::ALIGNED_OUT") == VISE_OK);
        CHECK(reg.register_native(0x3535353535353535ULL, mock_twice, &aligned_seen,
                                  "TEST::SAME_TWICE") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                for _, size in { 16, 20, 24, 28, 32, 40, 1500 } do
                    local v = buffer.create(size)
                    local w = buffer.create(4)
                    buffer.writef32(v, 0, 41)
                    if size > 16 then
                        buffer.writeu8(v, 16, 0x5A)
                    end
                    vise.native.call("TEST::ALIGNED_OUT", "buf,buf->", v, w)
                    assert(buffer.readf32(v, 0) == 42 and buffer.readf32(v, 4) == 2 and buffer.readf32(v, 8) == 3)
                    assert(buffer.readu32(w, 0) == 0xABCD1234)
                    if size > 16 then
                        assert(buffer.readu8(v, 16) == 0x5A)
                    end
                end
                for _, size in { 16, 20, 24 } do
                    local v = buffer.create(size)
                    vise.native.call("TEST::SAME_TWICE", "buf,buf->", v, v)
                    assert(buffer.readf32(v, 0) == 7)
                end
                vise.log("native_buf_aligned_ok")
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_buf_aligned_ok");
        CHECK(aligned_seen.calls == 7u && aligned_seen.misaligned == 0u);
        CHECK(aligned_seen.twice_calls == 3u && aligned_seen.twice_apart == 0u);
        host.plugin.stop();
    }

    // Part 3b3: sbuf arguments are script structs: an 8-byte header, then fields 16-byte
    // aligned after it, so the address the native gets is 8 past a 16-byte boundary. The fields
    // the native writes are in the Luau buffer afterwards. A buffer passed as buf and as sbuf in
    // one call cannot sit at both alignments and is refused before the native runs.
    {
        struct StructSeen {
            unsigned calls = 0;
            unsigned misplaced = 0;
        } struct_seen;
        auto mock_struct = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& s = *static_cast<StructSeen*>(u);
            ++s.calls;
            const auto addr = static_cast<std::uintptr_t>(ctx.arg_u64(0));
            if ((addr & 15u) != 8u) {
                ++s.misplaced;
                return VISE_OK;
            }
            auto* field = reinterpret_cast<float*>(addr + 8u);
            field[0] = field[0] + 1.0f;
            field[1] = 5.0f;
            return VISE_OK;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x3636363636363636ULL, mock_struct, &struct_seen,
                                  "TEST::SCRIPT_STRUCT") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                for _, size in { 24, 32, 40, 72 } do
                    local s = buffer.create(size)
                    buffer.writef32(s, 8, 41)
                    vise.native.call("TEST::SCRIPT_STRUCT", "sbuf->", s)
                    assert(buffer.readf32(s, 8) == 42 and buffer.readf32(s, 12) == 5)
                end
                assert(not pcall(vise.native.call, "TEST::SCRIPT_STRUCT", "->sbuf"))
                assert(not pcall(vise.native.call, "TEST::SCRIPT_STRUCT", "sbuf->", buffer.create(0)))
                local both = buffer.create(32)
                assert(not pcall(vise.native.call, "TEST::SCRIPT_STRUCT", "sbuf,buf->", both, both))
                vise.log("native_sbuf_ok")
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_sbuf_ok");
        CHECK(struct_seen.calls == 4u && struct_seen.misplaced == 0u);
        host.plugin.stop();
    }

    // The text label getter only receives a real buffer and an in-bounds size.
    {
        unsigned calls = 0u;
        auto mock_get = [](void* user, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            ++*static_cast<unsigned*>(user);
            constexpr char words[] = "Label";
            if (ctx.arg_i32(2) == static_cast<int32_t>(sizeof(words))) {
                std::memcpy(ctx.arg_ptr(1), words, sizeof(words));
                ctx.set_return_i32(static_cast<int32_t>(sizeof(words) - 1u));
            }
            return VISE_OK;
        };
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(vise::core::text_label_get_native_hash, mock_get, &calls,
                                  vise::core::text_label_get_native_name) == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                local name = "VISE::_GET_TEXT_LABEL"
                local hash = "0x5649534554584C47"
                local sig = "u32,buf,i32->i32"
                local out = buffer.create(6)
                assert(not pcall(vise.native.call, name, sig, 1, out, 7))
                assert(not pcall(vise.native.call, hash, sig, 1, out, 7))
                assert(not pcall(vise.native.call, name, sig, 1, out, 0))
                assert(not pcall(vise.native.call, name, sig, 1, out, -1))
                assert(not pcall(vise.native.call, hash, "u32,str,i32->i32", 1, "", 1))
                for _, target in { name, hash } do
                    assert(vise.native.call(target, sig, 1, out, buffer.len(out)) == 5)
                    assert(buffer.readstring(out, 0, 5) == "Label")
                    assert(buffer.readu8(out, 5) == 0)
                end
                vise.log("text_label_buffer_ok")
            end)
        )") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "text_label_buffer_ok");
        CHECK(calls == 2u);
        host.plugin.stop();
    }

#if defined(_WIN32) || defined(__linux__)
    // Part 3c: str arguments pass a private NUL-terminated copy of a Luau string; str returns
    // read the C string a native points at, and answer nil when there is none to read.
    // (Reading memory that may not be there is implemented for Windows and Linux.)
    {
        // Two pages, the second one unreadable, to put a string right at the edge.
        struct EdgePages {
            enum : std::size_t { page = 0x1000u };
            char* first = nullptr;
            EdgePages() noexcept
            {
#if defined(_WIN32)
                void* mem =
                    VirtualAlloc(nullptr, 2u * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                DWORD old = 0;
                if (mem &&
                    VirtualProtect(static_cast<char*>(mem) + page, page, PAGE_NOACCESS, &old)) {
                    first = static_cast<char*>(mem);
                }
#else
                void* mem = mmap(nullptr, 2u * page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (mem != MAP_FAILED &&
                    mprotect(static_cast<char*>(mem) + page, page, PROT_NONE) == 0) {
                    first = static_cast<char*>(mem);
                }
#endif
                if (first)
                    std::memset(first, 'x', page);
            }
            ~EdgePages()
            {
                if (!first)
                    return;
#if defined(_WIN32)
                VirtualFree(first, 0, MEM_RELEASE);
#else
                munmap(first, 2u * page);
#endif
            }
            EdgePages(const EdgePages&) = delete;
            EdgePages& operator=(const EdgePages&) = delete;
        };
        const auto addr = [](const void* p) noexcept {
            return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
        };
        using vise::luau::read_c_string;

        static const char city[] = "Vice City";
        std::array<char, 64> out{};
        auto got = read_c_string(addr(city), out.data(), out.size());
        CHECK(got.ok && got.length == 9u && std::string_view(out.data(), got.length) == city);
        // More text than room: cut at the room given, still a string.
        got = read_c_string(addr(city), out.data(), 4u);
        CHECK(got.ok && got.length == 4u && std::string_view(out.data(), 4u) == "Vice");
        // No address, addresses nothing is mapped at, no room.
        CHECK(!read_c_string(0u, out.data(), out.size()).ok);
        CHECK(!read_c_string(0x1000u, out.data(), out.size()).ok);
        CHECK(!read_c_string(0xFFFF800000000000ull, out.data(), out.size()).ok);
        CHECK(!read_c_string(0x0000800000000000ull, out.data(), out.size()).ok);
        CHECK(!read_c_string(addr(city), out.data(), 0u).ok);
        CHECK(!read_c_string(addr(city), nullptr, 8u).ok);

        // A string ending on the last readable byte is read whole. Text that runs into the
        // unreadable page is not a string, unless the room given ends before the page does.
        EdgePages ends_ok;
        EdgePages runs_out;
        CHECK(ends_ok.first != nullptr && runs_out.first != nullptr);
        char* tail_ok = ends_ok.first + EdgePages::page - 4u;
        std::memcpy(tail_ok, "abc", 4u);
        char* tail_bad = runs_out.first + EdgePages::page - 3u;
        got = read_c_string(addr(tail_ok), out.data(), out.size());
        CHECK(got.ok && got.length == 3u && std::string_view(out.data(), 3u) == "abc");
        CHECK(!read_c_string(addr(tail_ok + 4), out.data(), out.size()).ok);
        CHECK(!read_c_string(addr(tail_bad), out.data(), out.size()).ok);
        got = read_c_string(addr(tail_bad), out.data(), 3u);
        CHECK(got.ok && got.length == 3u && std::string_view(out.data(), 3u) == "xxx");

        // Text spanning several readable pages.
        std::vector<char> pages(3u * EdgePages::page, 'y');
        pages.back() = '\0';
        std::vector<char> room(pages.size());
        got = read_c_string(addr(pages.data()), room.data(), room.size());
        CHECK(got.ok && got.length == pages.size() - 1u);
        CHECK(std::equal(room.begin(), room.begin() + static_cast<std::ptrdiff_t>(got.length),
                         pages.begin()));

        // read_bytes copies the whole block or reports nothing readable.
        using vise::luau::read_bytes;
        std::array<char, 8> block{};
        CHECK(read_bytes(addr(city), block.data(), 4u) &&
              std::string_view(block.data(), 4u) == "Vice");
        CHECK(!read_bytes(0u, block.data(), 4u));
        CHECK(!read_bytes(0x1000u, block.data(), 4u));
        CHECK(!read_bytes(0xFFFF800000000000ull, block.data(), 4u));
        CHECK(!read_bytes(0x0000800000000000ull, block.data(), 4u));
        CHECK(!read_bytes(addr(city), nullptr, 4u));
        CHECK(!read_bytes(addr(city), block.data(), 0u));
        CHECK(read_bytes(addr(tail_bad), block.data(), 3u) &&
              std::string_view(block.data(), 3u) == "xxx");
        CHECK(!read_bytes(addr(tail_bad), block.data(), 4u));
        std::vector<char> copy(pages.size());
        CHECK(read_bytes(addr(pages.data()), copy.data(), copy.size()) && copy == pages);

#if defined(__linux__)
        {
            bool linux_reads_ok = true;
#if defined(MAP_FIXED_NOREPLACE)
            // Linux user space reaches above the highest Windows user address. A page up
            // there, when this kernel and memory layout give one, reads like any other.
            void* const want =
                reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x7FFFFFFF0000ull));
            void* const high = mmap(want, EdgePages::page, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (high == want) {
                std::memcpy(high, "top", 4u);
                const bool bytes_ok = read_bytes(addr(high), block.data(), 4u) &&
                                      std::string_view(block.data(), 3u) == "top";
                const auto text = read_c_string(addr(high), out.data(), out.size());
                munmap(high, EdgePages::page);
                if (!bytes_ok || !text.ok || text.length != 3u) {
                    std::fprintf(stderr, "a readable page at 0x7fffffff0000 was not read\n");
                    linux_reads_ok = false;
                }
            } else {
                if (high != MAP_FAILED)
                    munmap(high, EdgePages::page);
                std::fprintf(stderr,
                             "note: no page to be had at 0x7fffffff0000, read not checked\n");
            }
#endif
            // Container and Flatpak seccomp profiles refuse process_vm_readv with EPERM or
            // ENOSYS. The reads must work there too, and still report unreadable memory
            // instead of faulting on it.
            const RefusedReadInputs inputs{city,         tail_ok,      tail_bad,
                                           pages.data(), pages.size(), copy.data()};
            for (const int refusal : {EPERM, ENOSYS}) {
                const int result = run_with_vm_read_refused(refusal, inputs);
                if (result == refusal_not_set_up) {
                    std::fprintf(stderr,
                                 "note: no seccomp filter to be had, reads with "
                                 "process_vm_readv refused (errno %d) not checked\n",
                                 refusal);
                } else if (result != 0) {
                    std::fprintf(stderr,
                                 "reads with process_vm_readv refused (errno %d): "
                                 "check %d failed\n",
                                 refusal, result);
                    linux_reads_ok = false;
                }
            }
            CHECK(linux_reads_ok);
        }
#endif

#if defined(_WIN32)
        // A guard page is left alone: reading it would take the guard away from its owner.
        {
            void* guard = VirtualAlloc(nullptr, EdgePages::page, MEM_RESERVE | MEM_COMMIT,
                                       PAGE_READWRITE | PAGE_GUARD);
            CHECK(guard != nullptr);
            CHECK(!read_c_string(addr(guard), out.data(), out.size()).ok);
            CHECK(!read_bytes(addr(guard), out.data(), 4u));
            MEMORY_BASIC_INFORMATION mbi{};
            CHECK(VirtualQuery(guard, &mbi, sizeof(mbi)) != 0 && (mbi.Protect & PAGE_GUARD) != 0u);
            VirtualFree(guard, 0, MEM_RELEASE);
        }
#endif

        struct StrNatives {
            std::vector<std::string> texts;
            uint64_t second = 0;
            std::array<uint64_t, 7> give{};
        } natives;
        const std::string long_text(5000u, 'x');
        natives.give = {addr(city),    0u,             0x1000u, addr(long_text.c_str()),
                        addr(tail_ok), addr(tail_bad), addr("")};
        auto mock_take = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            auto& s = *static_cast<StrNatives*>(u);
            auto* text = reinterpret_cast<char*>(static_cast<std::uintptr_t>(ctx.arg_u64(0)));
            s.texts.emplace_back(text ? text : "<null>");
            s.second = ctx.arg_u64(1);
            // The native owns these bytes for the call: writing to them must not reach Luau.
            if (text && text[0] != '\0')
                text[0] = '#';
            return VISE_OK;
        };
        auto mock_give = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            const auto& s = *static_cast<const StrNatives*>(u);
            const auto index = static_cast<std::size_t>(ctx.arg_u64(0));
            const uint64_t address = index < s.give.size() ? s.give[index] : 0u;
            return ctx.set_return_u64(address, 0) && ctx.set_return_u64(address, 1)
                       ? VISE_OK
                       : VISE_ERR_INVALID_ARG;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x4444444444444444ULL, mock_take, &natives, "TEST::TAKE_STR") ==
              VISE_OK);
        CHECK(reg.register_native(0x5555555555555555ULL, mock_give, &natives, "TEST::GIVE_STR") ==
              VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                local text = "Hello"
                assert(not pcall(vise.native.call, "TEST::TAKE_STR", "str,u32->", 5, 7))
                assert(not pcall(vise.native.call, "TEST::TAKE_STR", "str,u32->", buffer.create(4), 7))
                assert(not pcall(vise.native.call, "TEST::TAKE_STR", "str,u32->", nil, 7))
                assert(not pcall(vise.native.call, "TEST::TAKE_STR", "str,u32->", "a\0b", 7))
                assert(not pcall(vise.native.call, "TEST::TAKE_STR", "str,u32->", text))
                vise.native.call("TEST::TAKE_STR", "string,u32->", "", 9)
                vise.native.call("TEST::TAKE_STR", "str,u32->", text, 7)
                assert(text == "Hello" and string.byte(text, 1) == 72)

                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 0) == "Vice City")
                assert(vise.native.call("TEST::GIVE_STR", "i32->string", 0) == "Vice City")
                assert(select("#", vise.native.call("TEST::GIVE_STR", "i32->str", 1)) == 1)
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 1) == nil)
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 2) == nil)
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 3) == string.rep("x", 4096))
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 4) == "abc")
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 5) == nil)
                assert(vise.native.call("TEST::GIVE_STR", "i32->str", 6) == "")
                local a, b = vise.native.call("TEST::GIVE_STR", "i32->str,str", 0)
                assert(a == "Vice City" and b == "Vice City")
                local n, s = vise.native.call("TEST::GIVE_STR", "i32->u64,str", 1)
                assert(n == "0x0000000000000000" and s == nil)

                -- vise.memory reads what an address from a native points at, or gives nil.
                local at = vise.native.call("TEST::GIVE_STR", "i32->u64", 0)
                local bytes = vise.memory.read(at, 4)
                assert(buffer.len(bytes) == 4 and buffer.readstring(bytes, 0, 4) == "Vice")
                assert(buffer.readstring(vise.memory.read(tonumber(at), 9), 0, 9) == "Vice City")
                assert(vise.memory.read_string(at) == "Vice City")
                assert(vise.memory.read_string(tonumber(at)) == "Vice City")
                assert(select("#", vise.memory.read(n, 4)) == 1 and vise.memory.read(n, 4) == nil)
                assert(vise.memory.read("0x1000", 4) == nil and vise.memory.read(4096, 4) == nil)
                assert(select("#", vise.memory.read_string(n)) == 1)
                assert(vise.memory.read_string(n) == nil and vise.memory.read_string("0x1000") == nil)
                local edge = vise.native.call("TEST::GIVE_STR", "i32->u64", 5)
                assert(buffer.readstring(vise.memory.read(edge, 3), 0, 3) == "xxx")
                assert(vise.memory.read(edge, 4) == nil and vise.memory.read_string(edge) == nil)
                assert(buffer.len(vise.memory.read(vise.native.call("TEST::GIVE_STR", "i32->u64", 3), 4096)) == 4096)
                -- Text with no terminator in its first 4096 bytes is cut there, like a str return.
                local long = vise.native.call("TEST::GIVE_STR", "i32->u64", 3)
                assert(vise.memory.read_string(long) == string.rep("x", 4096))
                assert(not pcall(vise.memory.read, at, 0))
                assert(not pcall(vise.memory.read, at, 4097))
                assert(not pcall(vise.memory.read, at, 1.5))
                assert(not pcall(vise.memory.read, at, "four"))
                assert(not pcall(vise.memory.read, at, "4"))
                assert(not pcall(vise.memory.read, at))
                assert(not pcall(vise.memory.read, {}, 4))
                assert(not pcall(vise.memory.read, "nonsense", 4))
                assert(not pcall(vise.memory.read, -1, 4))
                assert(not pcall(vise.memory.read_string, {}))
                assert(not pcall(vise.memory.read_string))
                assert(not pcall(function() vise.memory.read = nil end))
                vise.log("native_str_ok")
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_str_ok");
        CHECK(natives.texts.size() == 2u && natives.texts[0].empty() &&
              natives.texts[1] == "Hello" && natives.second == 7u);
        host.plugin.stop();
    }
#endif

    // Part 4: UI window color-stack floor isolates window bg and outer style pushes from pop_color.
    {
        struct ColorTraceBridge {
            std::vector<std::string> events;
            int depth = 0;
            int min_depth_seen = 0;

            vise_luau_ui_bridge_v1 table() noexcept
            {
                vise_luau_ui_bridge_v1 b{};
                b.size = sizeof(b);
                b.ctx = this;
                b.begin_window = [](void* ctx, const char* title, float, float, float, float,
                                    uint32_t) -> int {
                    static_cast<ColorTraceBridge*>(ctx)->events.emplace_back(
                        std::string("begin:") + (title ? title : ""));
                    return 1;
                };
                b.end_window = [](void* ctx) {
                    static_cast<ColorTraceBridge*>(ctx)->events.emplace_back("end");
                };
                b.push_color = [](void* ctx, uint32_t target, float, float, float, float) {
                    auto& self = *static_cast<ColorTraceBridge*>(ctx);
                    ++self.depth;
                    self.events.emplace_back("push:" + std::to_string(target));
                };
                b.pop_color = [](void* ctx, int count) {
                    auto& self = *static_cast<ColorTraceBridge*>(ctx);
                    self.depth -= count;
                    self.min_depth_seen = std::min(self.min_depth_seen, self.depth);
                    self.events.emplace_back("pop:" + std::to_string(count));
                };
                return b;
            }
        };

        Host host;
        CHECK(host.start());
        ColorTraceBridge ui;
        const auto bridge = ui.table();
        CHECK(host.set_ui_bridge(&bridge) == VISE_OK);
        CHECK(host.queue(R"(
            vise.ui.on_menu(function()
                vise.ui.push_color("text", 1, 0, 0, 1)
                vise.ui.window("Outer", function()
                    vise.ui.push_color("button", 0, 1, 0, 1)
                    vise.ui.window("Inner", function()
                        vise.ui.pop_color(10)
                    end, { bg = { 0.1, 0.1, 0.1, 0.9 } })
                    vise.ui.pop_color(10)
                end, { bg = { 0.2, 0.2, 0.2, 0.9 } })
                vise.ui.pop_color(1)
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.dispatch_ui(1) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.ui_failures == 0);
        CHECK(ui.depth == 0 && ui.min_depth_seen == 0);
        const std::vector<std::string> expected{
            "push:1",      // outer text
            "push:0",      // Outer bg
            "begin:Outer",
            "push:2",      // Outer button
            "push:0",      // Inner bg
            "begin:Inner",
            "end",         // Inner pop_color(10) clamped to 0
            "pop:1",       // Inner bg popped after end_window
            "pop:1",       // Outer pop_color(10) clamped to 1 (button only)
            "end",
            "pop:1",       // Outer bg popped after end_window
            "pop:1",       // outer text
        };
        CHECK(ui.events == expected);
        host.plugin.stop();
    }

    // Part 5: DirectoryWatch isolates oversized .luau files without halting valid sibling scripts.
    {
        TempDir dir("watch-fault-isolation");
        CHECK(!dir.path.empty());
        CHECK(dir.write("good.luau", R"(
            vise.on_tick(function()
                vise.log("good_v1")
            end)
        )"));
        CHECK(dir.write("huge.luau", std::string(VISE_LUAU_MAX_SOURCE_BYTES + 1, 'x')));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);

        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "good_v1");

        // The skipped file is named once, with the limit and what to do about it.
        CHECK(host.logs.warns.size() == 1u);
        CHECK(host.logs.warns[0] ==
              "Luau script not loaded: huge.luau is over the 262144-byte source limit "
              "(raise max_source_bytes in vise.ini or move code into require() modules)");

        // Hot-reloading good.luau still works while huge.luau remains oversized.
        CHECK(dir.write("good.luau", R"(
            vise.on_tick(function()
                vise.log("good_v2")
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "good_v2");
        CHECK(host.logs.warns.size() == 1u); // still oversized: not reported again

        // Fixing huge.luau to a valid size loads it alongside good.luau.
        CHECK(dir.write("huge.luau", R"(
            vise.on_tick(function()
                vise.log("huge_fixed")
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "huge_fixed");
        CHECK(host.logs.warns.size() == 1u);

        // A running script that grows past the limit keeps its last working version, like a
        // script with a syntax error does, and the warning says so.
        CHECK(dir.write("huge.luau", std::string(VISE_LUAU_MAX_SOURCE_BYTES + 1, 'x')));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "huge_fixed");
        CHECK(host.logs.warns.size() == 2u);
        CHECK(host.logs.warns[1] ==
              "Luau script not reloaded: huge.luau is over the 262144-byte source limit; "
              "its last working version keeps running "
              "(raise max_source_bytes in vise.ini or move code into require() modules)");
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "huge_fixed");
        CHECK(host.logs.warns.size() == 2u);

        // Back under the limit with new code: it reloads as usual.
        CHECK(dir.write("huge.luau", R"(
            vise.on_tick(function()
                vise.log("huge_v3")
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "huge_v3");

        // Deleting an oversized file retires the version that was kept for it.
        CHECK(dir.write("huge.luau", std::string(VISE_LUAU_MAX_SOURCE_BYTES + 1, 'x')));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "huge_v3");
        CHECK(host.logs.warns.size() == 3u);
        CHECK(std::filesystem::remove(dir.path / "huge.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "good_v2");
        CHECK(host.logs.warns.size() == 3u);
        host.plugin.stop();
    }

    // Part 6: a kept oversized script never pushes the folder past max_scripts. When a new
    // script needs its slot, the kept version is retired, and the warning says that instead.
    {
        TempDir dir("watch-oversized-cap");
        CHECK(!dir.path.empty());
        CHECK(dir.write("vise.ini", "[vise]\nmax_scripts = 2\nmax_source_bytes = 4096\n"));
        CHECK(dir.write("a.luau", R"(
            vise.on_tick(function()
                vise.log("a")
            end)
        )"));
        CHECK(dir.write("b.luau", R"(
            vise.on_tick(function()
                vise.log("b")
            end)
        )"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "b");
        CHECK(host.logs.warns.empty());

        CHECK(dir.write("b.luau", std::string(4097u, 'x')));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "b");
        CHECK(host.logs.warns.size() == 1u);
        CHECK(host.logs.warns[0].starts_with("Luau script not reloaded: b.luau is over the 4096-byte"));

        CHECK(dir.write("c.luau", R"(
            vise.on_tick(function()
                vise.log("c")
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "c");
        CHECK(host.logs.infos[host.logs.infos.size() - 2] == "a");
        CHECK(host.logs.warns.size() == 2u);
        CHECK(host.logs.warns[1] ==
              "Luau script unloaded: b.luau is over the 4096-byte source limit and the folder "
              "is at its max_scripts limit "
              "(raise max_source_bytes in vise.ini or move code into require() modules)");
        host.plugin.stop();
    }

    // Part 7: the default limit has room for a script and a require() module well over
    // 64 KiB. The limit counts bytes on disk, and a module a little under 64 KiB with LF
    // line ends is over 64 KiB once a checkout writes CR LF ones.
    {
        TempDir dir("watch-default-limit");
        CHECK(!dir.path.empty());
        std::error_code ec;
        CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);
        const std::string padding = "--" + std::string(100000u, 'x') + "\n";
        CHECK(dir.write("lib/big_module.luau", padding + "return { words = 'module' }\n"));
        CHECK(dir.write("big.luau", padding + R"(
            local module = require("big_module")
            vise.on_tick(function()
                vise.log("big " .. module.words)
            end)
        )"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.warns.empty());
        CHECK(host.logs.last_info() == "big module");
        host.plugin.stop();
    }

    // A script with ~3.8 MB alive that makes ~200 KB of garbage a tick: Luau's
    // own GC goal (200 %) lets its heap pass the 8 MiB budget before it
    // collects; the host's lower goal and full collection near the budget keep
    // every allocation within it.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.queue(R"(
            local base = string.rep("x", 1000)
            local keep = table.create(3800)
            for i = 1, 3800 do
                keep[i] = base .. i
            end
            local n, most = 0, 0
            vise.on_tick(function()
                n += 1
                local junk
                for j = 1, 200 do
                    junk = base .. n .. ":" .. j
                end
                most = math.max(most, gcinfo())
                if n == 600 then
                    assert(#keep == 3800 and #junk > 1000)
                    vise.log("heap_room_ok")
                end
            end)
        )") == VISE_OK);
        for (int i = 0; i < 600; ++i)
            CHECK(host.core.dispatch(1.0 / 60.0) == VISE_OK);
        CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
        CHECK(host.logs.last_info() == "heap_room_ok");
        host.plugin.stop();
    }

    return true;
}

bool timers_and_hashes()
{
    // Part 1: Built-in GTA VI 1.0.2.1 hashers (joaat, joaat_lit, mm3_64) + lossless u64 native pass-through.
    {
        uint64_t received_model_hash = 0;
        auto mock_request_model = [](void* u, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
            *static_cast<uint64_t*>(u) = ctx.arg_u64(0u);
            return VISE_OK;
        };

        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x963D27A58DF860ACULL, mock_request_model,
                                  &received_model_hash, "STREAMING::REQUEST_MODEL") == VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            -- Read-only protection on hashers and timer table.
            assert(not pcall(function() vise.joaat = nil end))
            assert(not pcall(function() vise.joaat_lit = nil end))
            assert(not pcall(function() vise.mm3_64 = nil end))
            assert(not pcall(function() vise.timer = nil end))
            assert(not pcall(function() vise.timer.after = nil end))
            assert(not pcall(function() vise.timer.every = nil end))
            assert(not pcall(function() vise.timer.cancel = nil end))
            assert(not pcall(function() vise.timer.clear = nil end))

            -- Exact GTA VI 1.0.2.1 JOAAT32 vectors (case-insensitive).
            assert(vise.joaat("player_jason") == 0x072B3FF4)
            assert(vise.joaat("PLAYER_JASON") == 0x072B3FF4)
            assert(vise.joaat("player_lucia") == 0xD058819F)
            assert(vise.joaat("OFF") == 0x077E9145)
            assert(vise.joaat("off") == 0x077E9145)
            assert(vise.joaat("Prop_Am_CS_Construction_Lift_01a_Anim") == 0x72976AD4)

            -- Case-sensitive literal JOAAT32 vectors (parEnumData keys).
            assert(vise.joaat_lit("OFF") == 0x7578647F)
            assert(vise.joaat_lit("off") == 0x077E9145)
            assert(vise.joaat_lit("OFF") ~= vise.joaat("OFF"))
            assert(vise.joaat_lit("Prop_Am_CS_Construction_Lift_01a_Anim") == 0x2DBB7F79)

            -- Exact GTA VI 1.0.2.1 MurmurHash3-x64-128 low 64-bit vectors (seed = 0).
            assert(vise.mm3_64("adder") == "0xB2106F480E0DA5D6")
            assert(vise.mm3_64("ADDER") == "0xB2106F480E0DA5D6")
            assert(vise.mm3_64("bati") == "0x8508310C28DED61C")
            assert(vise.mm3_64("Prop_Am_CS_Construction_Lift_01a_Anim") == "0x2C99CD370F6D3C78")
            assert(vise.mm3_64("prop_am_cs_construction_lift_01a_anim") == "0x2C99CD370F6D3C78")
            assert(vise.mm3_64("a\\b") == vise.mm3_64("a/b"))
            assert(vise.mm3_64("") == "0x0000000000000000")

            -- Argument type validation.
            assert(not pcall(vise.joaat, nil))
            assert(not pcall(vise.joaat_lit, {}))
            assert(not pcall(vise.mm3_64, true))

            -- Verify timer callbacks can invoke natives with exact 64-bit mm3_64 hex string!
            vise.timer.after(10, function()
                local h = vise.mm3_64("Prop_Am_CS_Construction_Lift_01a_Anim")
                vise.native.call("STREAMING::REQUEST_MODEL", "u64->", h)
                vise.log("hash_native_ok:" .. h)
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.015) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.timer_failures == 0);
        CHECK(received_model_hash == 0x2C99CD370F6D3C78ULL);
        CHECK(host.logs.last_info() == "hash_native_ok:0x2C99CD370F6D3C78");
        host.plugin.stop();
        host.core.set_native_registry(nullptr);
    }

    // Part 2: Timer semantics: after (one-shot), every (recurring + min 1ms clamp), cancel, clear,
    //         invalid args, and error containment without breaking sibling timers.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.queue(R"(
            -- Argument validation.
            assert(not pcall(vise.timer.after, -1, function() end))
            assert(not pcall(vise.timer.after, 0 / 0, function() end))
            assert(not pcall(vise.timer.after, 10, "not_fn"))
            assert(not pcall(vise.timer.every, -5, function() end))
            assert(not pcall(vise.timer.every, math.huge, function() end))
            assert(not pcall(vise.timer.every, 10, nil))
            assert(vise.timer.cancel(0) == false)
            assert(vise.timer.cancel(-1) == false)
            assert(vise.timer.cancel(99999) == false)
            assert(vise.timer.cancel(1.5) == false)

            local once_hits = 0
            local once_id = vise.timer.after(50, function()
                once_hits += 1
                vise.log("once:" .. tostring(once_hits))
            end)
            assert(type(once_id) == "number" and once_id >= 1 and math.floor(once_id) == once_id)

            local every_hits = 0
            local every_id = 0
            every_id = vise.timer.every(30, function()
                every_hits += 1
                vise.log("every:" .. tostring(every_hits))
                if every_hits == 3 then
                    assert(vise.timer.cancel(every_id) == true)
                    assert(vise.timer.cancel(every_id) == false)
                end
            end)
            assert(every_id > once_id)

            -- Min 1ms clamp check: every(0, ...) must clamp to 1ms.
            local clamped_hits = 0
            local clamped_id = 0
            clamped_id = vise.timer.every(0, function()
                clamped_hits += 1
                if clamped_hits == 2 then
                    assert(vise.timer.cancel(clamped_id) == true)
                end
            end)

            -- Faulting timer callback must NOT break sibling timers!
            local sibling_ran = false
            vise.timer.after(20, function()
                error("intentional timer boom")
            end)
            vise.timer.after(20, function()
                sibling_ran = true
                vise.log("sibling_survived")
            end)

            -- Faulting recurring timer is auto-cleaned after faulting once.
            vise.timer.every(20, function()
                error("recurring boom")
            end)

            local tick_n = 0
            vise.on_tick(function()
                tick_n += 1
                if tick_n == 1 then
                    -- dt=0.0005s (0.5ms): clamped 1ms timer must NOT have fired yet!
                    assert(clamped_hits == 0)
                    assert(once_hits == 0)
                    assert(every_hits == 0)
                    assert(vise.stats().active_timers == 6)
                elseif tick_n == 2 then
                    -- total 1.0ms: clamped 1ms timer fired once!
                    assert(clamped_hits == 1)
                elseif tick_n == 3 then
                    -- total 21ms: faulting timers ran & errored, sibling survived, clamped hit 2 & cancelled.
                    assert(sibling_ran == true)
                    assert(clamped_hits == 2)
                    assert(once_hits == 0)
                    assert(every_hits == 0)
                    assert(vise.stats().active_timers == 2) -- only once_id & every_id remain
                elseif tick_n == 7 then
                    -- After total >= 120ms: once fired once, every fired 3 times and self-cancelled.
                    assert(once_hits == 1)
                    assert(every_hits == 3)
                    assert(vise.stats().active_timers == 0)

                    -- Verify clear() cancels all remaining script-owned timers and returns exact count.
                    local c1 = vise.timer.after(1000, function() vise.log("NEVER_C1") end)
                    local c2 = vise.timer.every(500, function() vise.log("NEVER_C2") end)
                    assert(c1 > 0 and c2 > c1)
                    assert(vise.stats().active_timers == 2)
                    assert(vise.timer.clear() == 2)
                    assert(vise.timer.clear() == 0)
                    assert(vise.stats().active_timers == 0)
                    vise.log("timers_core_ok")
                end
            end)
        )") == VISE_OK);

        CHECK(host.core.dispatch(0.0005) == VISE_OK); // tick 1: 0.5ms
        CHECK(host.core.dispatch(0.0005) == VISE_OK); // tick 2: 1.0ms
        CHECK(host.core.dispatch(0.020) == VISE_OK);  // tick 3: 21ms (20ms timers fire)
        CHECK(host.core.dispatch(0.030) == VISE_OK);  // tick 4: 51ms (once@50 + every#1@30)
        CHECK(host.core.dispatch(0.030) == VISE_OK);  // tick 5: 81ms (every#2@60)
        CHECK(host.core.dispatch(0.030) == VISE_OK);  // tick 6: 111ms (every#3@90 -> self-cancel)
        CHECK(host.core.dispatch(0.050) == VISE_OK);  // tick 7: verify counts & clear()
        CHECK(host.core.dispatch(1.500) == VISE_OK);  // tick 8: cleared timers never fire

        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.timer_failures == 2u); // one-shot boom + recurring boom (auto-cleaned!)
        CHECK(host.logs.last_info() == "timers_core_ok");
        for (const auto& line : host.logs.infos) {
            CHECK(line != "NEVER_C1" && line != "NEVER_C2");
        }
        host.plugin.stop();
    }

    // Part 3: Multi-script isolation + reload / rejected-reload / unload auto-cleanup (`active_timers == 0`).
    {
        TempDir dir("timers-watch");
        CHECK(!dir.path.empty());

        CHECK(dir.write("worker.luau", R"(
            vise.timer.every(100, function()
                vise.log("worker_v1")
            end)
            vise.timer.after(5000, function()
                vise.log("worker_v1_late")
            end)
        )"));

        CHECK(dir.write("peer.luau", R"(
            vise.timer.every(100, function()
                vise.log("peer_alive")
            end)
        )"));

        CHECK(dir.write("z_observer.luau", R"(
            vise.on_tick(function()
                vise.log("active_timers:" .. tostring(math.floor(vise.stats().active_timers)))
            end)
        )"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);

        // Two polls at 0.25s load all 3 scripts (worker has 2 timers, peer has 1 => 3 total).
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0 &&
              host.logs.timer_failures == 0);
        CHECK(host.logs.last_info() == "active_timers:3");

        // Hot-reload worker.luau with only 1 timer -> old 2 timers MUST be cleaned up, total = 2!
        CHECK(dir.write("worker.luau", R"(
            -- Clear inside worker must only clear worker's own timers, never peer's!
            local tmp = vise.timer.after(1000, function() end)
            assert(tmp >= 1)
            assert(vise.timer.clear() == 1)

            vise.timer.every(100, function()
                vise.log("worker_v2")
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.timer_failures == 0);
        CHECK(host.logs.last_info() == "active_timers:2");

        // Next tick: worker_v2 and peer_alive fire; worker_v1 MUST NOT fire again!
        const std::size_t before_v2_tick = host.logs.infos.size();
        CHECK(host.core.dispatch(0.15) == VISE_OK);
        bool saw_v2 = false;
        bool saw_peer = false;
        for (std::size_t i = before_v2_tick; i < host.logs.infos.size(); ++i) {
            CHECK(host.logs.infos[i] != "worker_v1");
            if (host.logs.infos[i] == "worker_v2")
                saw_v2 = true;
            if (host.logs.infos[i] == "peer_alive")
                saw_peer = true;
        }
        CHECK(saw_v2 && saw_peer);

        // Rejected reload of worker.luau: schedules a timer then faults -> MUST NOT leak timer!
        CHECK(dir.write("worker.luau", R"(
            vise.timer.every(10, function()
                vise.log("LEAKED_TIMER")
            end)
            error("broken candidate reload")
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 1u);
        CHECK(host.logs.last_info() == "active_timers:2");
        for (const auto& line : host.logs.infos) {
            CHECK(line != "LEAKED_TIMER");
        }

        // Delete both worker.luau and peer.luau -> all timers auto-cleaned (`active_timers == 0`)!
        CHECK(std::filesystem::remove(dir.path / "worker.luau"));
        CHECK(std::filesystem::remove(dir.path / "peer.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "active_timers:0");

        const std::size_t after_unload = host.logs.infos.size();
        CHECK(host.core.dispatch(0.50) == VISE_OK);
        CHECK(host.logs.infos.size() == after_unload + 1u);
        CHECK(host.logs.last_info() == "active_timers:0");
        host.plugin.stop();
    }

    return true;
}

bool gameui_choices()
{
    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("gameui-choices");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib"));
    for (const char* name : {"game_ui", "game_ui_native", "prompt_helpers", "list_menu_helpers"}) {
        const auto path = std::string(name) + ".luau";
        CHECK(std::filesystem::copy_file(lib / path, dir.path / "lib" / path));
    }
    struct State {
        uint32_t posted = 0;
        unsigned polls = 0;
        std::vector<uint32_t> cancelled;
    } state;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.notice_show = [](void* ctx, int32_t kind, const char*, const char*, uint64_t, float,
                            const char* const* answers, uint32_t count, uint32_t* id) -> vise_status_t {
        if ((kind != VISE_GAMEUI_NOTICE_CHOICE && kind != 7) || count != 4u ||
            std::string_view(answers[3]) != "Last")
            return VISE_ERR_INVALID_ARG;
        *id = ++static_cast<State*>(ctx)->posted;
        return VISE_OK;
    };
    bridge.hud_show = bridge.notice_show;
    bridge.hud_poll = [](void* ctx, uint32_t id, int32_t* answer) -> vise_status_t {
        auto& calls = static_cast<State*>(ctx)->polls;
        ++calls;
        if (id == 1u && calls == 1u)
            return VISE_ERR_UNAVAILABLE;
        *answer = id <= 2u ? 4 : 0;
        return VISE_OK;
    };
    bridge.notice_cancel = [](void* ctx, uint32_t id) -> vise_status_t {
        auto& calls = static_cast<State*>(ctx)->cancelled;
        calls.push_back(id);
        return calls.size() == 1u ? VISE_ERR_UNAVAILABLE : VISE_OK;
    };
    CHECK(dir.write("choices.luau", R"(
        local UI = require("game_ui")
        local rows = {"First", "Second", "Third", {text = "Last"}}
        local delivered, step = 0, 0
        local function answer(index, id)
            delivered += 1
            assert(index == 4 and id == delivered)
            vise.log("answer " .. id)
        end
        vise.on_tick(function()
            step += 1
            if step == 1 then
                assert(not UI.notice("choice", "Invalid", "", {answers = rows, on_answer = 42}))
                assert(not UI.hud.show("choice", "Invalid", "", {on_answer = answer}))
                assert(UI.notice("choice", "Pick", "", {answers = rows, on_answer = answer}) == 1)
            elseif step == 4 then
                assert(delivered == 1)
                assert(UI.hud.show("choice", "HUD", "", {answers = rows, on_answer = answer}) == 2)
            elseif step == 5 then
                assert(delivered == 2)
                assert(UI.notice("choice", "Timeout", "", {
                    answers = rows, seconds = 0.1, on_answer = answer,
                }) == 3)
            elseif step == 7 then
                assert(UI.notice("choice", "Manual", "", {answers = rows}) == 4)
                assert(UI.hud.clear(4))
                assert(UI.notice("choice", "Unload", "", {answers = rows, on_answer = answer}) == 5)
            end
            UI.update()
        end)
    )"));
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    for (int tick = 0; tick < 8; ++tick)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 0);
    CHECK(host.logs.last_info() == "answer 2");
    CHECK(state.cancelled == std::vector<uint32_t>({1u, 1u, 2u, 3u, 4u}));
    CHECK(state.polls == 5u);
    CHECK(std::filesystem::remove(dir.path / "choices.luau"));
    CHECK(host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK);
    CHECK(state.cancelled == std::vector<uint32_t>({1u, 1u, 2u, 3u, 4u, 5u}));
    CHECK(host.logs.unload_failures == 0);
    host.plugin.stop();
    return true;
}

bool has_info(const Logs& logs, std::string_view line)
{
    return std::find(logs.infos.begin(), logs.infos.end(), line) != logs.infos.end();
}

bool gameui_demo()
{
    const auto examples = std::filesystem::path(luau_examples_dir);
    TempDir dir("gameui-demo");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib"));
    for (const char* name : {"game_ui", "game_ui_native", "game_ui_sprites", "prompt_helpers",
                             "list_menu_helpers"}) {
        const auto path = std::string(name) + ".luau";
        CHECK(std::filesystem::copy_file(examples.parent_path() / "lib" / path, dir.path / "lib" / path));
    }
    CHECK(std::filesystem::copy_file(examples / "game_ui_demo.luau", dir.path / "demo.luau"));
    // Drive the real demo's menu callbacks without a live overlay or mailbox.
    CHECK(dir.write("lib/menu_bridge.luau", R"(
        local actions = {}
        local menu = {}
        function menu:add_menu() return self end
        function menu:add_action(id, _, _, fn) actions[id] = fn end
        function menu:sync() end
        local tick = 0
        function menu:poll()
            tick += 1
            if tick == 3 then actions.group() end
            if tick == 5 then actions.radio_add() end
        end
        return {new = function() return menu end}
    )"));
    struct State {
        unsigned radio = 0;
        unsigned pause = 0;
        unsigned apps = 0;
        unsigned groups = 0;
        unsigned polls = 0;
    } state;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.radio_station_add = [](void* ctx, const char*, uint64_t, uint32_t*) -> vise_status_t {
        ++static_cast<State*>(ctx)->radio;
        return VISE_ERR_UNAVAILABLE;
    };
    bridge.pause_row_add = [](void* ctx, const char*, uint32_t*) -> vise_status_t {
        ++static_cast<State*>(ctx)->pause;
        return VISE_ERR_UNAVAILABLE;
    };
    bridge.phone_app_add = [](void* ctx, const char*, const char*, uint64_t, uint32_t*) -> vise_status_t {
        ++static_cast<State*>(ctx)->apps;
        return VISE_ERR_UNAVAILABLE;
    };
    bridge.group_show = [](void* ctx, const char*, const char* const* labels, uint32_t count,
                           uint32_t* id) -> vise_status_t {
        if (count != 2u || std::string_view(labels[1]) != "Leave")
            return VISE_ERR_INVALID_ARG;
        *id = ++static_cast<State*>(ctx)->groups;
        return VISE_OK;
    };
    bridge.group_poll = [](void* ctx, uint32_t, int32_t* slot) -> vise_status_t {
        ++static_cast<State*>(ctx)->polls;
        *slot = 2;
        return VISE_OK;
    };
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    for (int tick = 0; tick < 3; ++tick)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
    CHECK(state.radio == 0u && state.pause == 0u && state.apps == 0u);
    for (int tick = 0; tick < 5; ++tick)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.tick_failures == 0 && state.groups == 1u && state.polls == 1u);
    CHECK(has_info(host.logs, "game_ui_demo: group leave        PASS"));
    CHECK(state.radio == 1u);
    host.plugin.stop();
    return true;
}

bool gameui_ownership()
{
    TempDir dir("gameui-ownership");
    CHECK(!dir.path.empty());
    struct State {
        uint32_t groups = 0;
        uint64_t pages = 0;
        unsigned polls = 0;
        uint32_t prompts = 0;
        std::vector<uint32_t> hidden;
        std::vector<uint32_t> closed_groups;
        std::vector<uint64_t> closed_pages;
    } state;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.prompt_show = [](void* ctx, const char*, uint32_t* id) -> vise_status_t {
        *id = ++static_cast<State*>(ctx)->prompts;
        return VISE_OK;
    };
    bridge.pause_row_add = bridge.prompt_show;
    bridge.prompt_pressed = [](void*, uint32_t, int32_t* pressed) -> vise_status_t {
        *pressed = 1;
        return VISE_OK;
    };
    bridge.prompt_hide = [](void* ctx, uint32_t id) -> vise_status_t {
        static_cast<State*>(ctx)->hidden.push_back(id);
        return VISE_OK;
    };
    bridge.pause_row_remove = bridge.prompt_hide;
    bridge.group_show = [](void* ctx, const char*, const char* const*, uint32_t,
                           uint32_t* id) -> vise_status_t {
        *id = ++static_cast<State*>(ctx)->groups;
        return VISE_OK;
    };
    bridge.group_poll = [](void* ctx, uint32_t, int32_t* slot) -> vise_status_t {
        *slot = ++static_cast<State*>(ctx)->polls == 1u ? 0 : 1;
        return VISE_OK;
    };
    bridge.group_close = [](void* ctx, uint32_t id) -> vise_status_t {
        static_cast<State*>(ctx)->closed_groups.push_back(id);
        return VISE_OK;
    };
    bridge.page_show = [](void* ctx, const char*, const char*, const char* const*, uint32_t,
                          uint32_t, uint32_t, uint64_t* handle) -> vise_status_t {
        *handle = ++static_cast<State*>(ctx)->pages;
        return VISE_OK;
    };
    bridge.page_close = [](void* ctx, uint64_t handle) -> vise_status_t {
        static_cast<State*>(ctx)->closed_pages.push_back(handle);
        return VISE_OK;
    };
    bridge.page_poll = [](void*, uint64_t, int32_t* slot) -> vise_status_t {
        *slot = 1;
        return VISE_OK;
    };
    bridge.page_update = [](void*, uint64_t, const char*, const char*) -> vise_status_t {
        return VISE_OK;
    };
    bridge.page_update_buttons = [](void*, uint64_t, const char*, const char*, const char* const* labels,
                                    uint32_t count) -> vise_status_t {
        return count == 2u && std::string_view(labels[1]) == "Cancel" ? VISE_OK : VISE_ERR_INVALID_ARG;
    };
    CHECK(dir.write("owner.luau", R"(
        local g = vise.gameui
        local prompt = assert(g.prompt("Owner"))
        assert(g.prompt_pressed(prompt))
        assert(g.pause.row_add("Owner") == 2)
        local first = assert(g.group("First", {"OK"}))
        assert(g.group_poll(first) == 0 and g.group_poll(first) == 1)
        assert(not g.group_close(first))
        local second = assert(g.group("Second", {"OK"}))
        assert(not g.group_close(second + 0.5))
        local page = assert(g.page("Owner", "", {"OK"}))
        assert(g.page_poll(page) == 1 and g.page_update(page, "", "New"))
        assert(g.page_update(page, nil, "Again", {"Next", "Cancel"}))
        assert(not g.page_update(page, nil, "Again", {}))
        vise.log("owner ready")
    )"));
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    const auto refresh = [&] {
        return host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK;
    };
    CHECK(refresh() && has_info(host.logs, "owner ready"));
    CHECK(dir.write("other.luau", R"(
        local g = vise.gameui
        assert(not g.prompt_pressed(1) and not g.prompt_hide(1))
        assert(not g.pause.row_remove(2))
        assert(g.prompt("Other") == 3 and g.pause.row_add("Other") == 4)
        assert(not g.group_poll(2) and not g.group_close(2))
        assert(not g.page_poll("0x1") and not g.page_update("0x1", "", "Wrong"))
        assert(not g.page_close("0x1"))
        assert(g.group("Other", {"OK"}))
        assert(g.page("Other", "", {"OK"}))
        error("abort after opening both")
    )"));
    CHECK(refresh() && host.logs.reload_failures == 1 && state.polls == 2u);
    CHECK((state.hidden == std::vector<uint32_t>{3u, 4u}));
    CHECK(state.closed_groups == std::vector<uint32_t>{3u});
    CHECK(state.closed_pages == std::vector<uint64_t>{2u});
    CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
    CHECK((state.hidden == std::vector<uint32_t>{3u, 4u, 1u, 2u}));
    CHECK((state.closed_groups == std::vector<uint32_t>{3u, 2u}));
    CHECK((state.closed_pages == std::vector<uint64_t>{2u, 1u}));
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(dir.write("owner.luau", R"(
        local g = vise.gameui
        local id = assert(g.prompt("New"))
        assert(not g.prompt_hide(id + 0.5))
        assert(g.prompt_hide(id) and not g.prompt_hide(id))
        assert(g.group("Replacement", {"OK"}))
        assert(g.page("Replacement", "", {"OK"}))
    )"));
    CHECK(refresh() && host.logs.reload_failures == 1);
    CHECK(dir.write("owner.luau", "vise.log('done')"));
    CHECK(refresh() && has_info(host.logs, "done"));
    host.plugin.stop();
    CHECK((state.hidden == std::vector<uint32_t>{3u, 4u, 1u, 2u, 5u}));
    CHECK((state.closed_groups == std::vector<uint32_t>{3u, 2u, 4u}));
    CHECK((state.closed_pages == std::vector<uint64_t>{2u, 1u, 3u}));
    return true;
}

bool gameui_pages()
{
    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("gameui-pages");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib"));
    for (const char* name : {"game_ui", "game_ui_native", "prompt_helpers", "list_menu_helpers"}) {
        const auto path = std::string(name) + ".luau";
        CHECK(std::filesystem::copy_file(lib / path, dir.path / "lib" / path));
    }
    struct State {
        unsigned shown = 0;
        unsigned closed = 0;
    } state;
    constexpr uint64_t page = 0xFEED000000000001ULL;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.page_show = [](void* ctx, const char*, const char*, const char* const* labels,
                          uint32_t count, uint32_t priority, uint32_t background,
                          uint64_t* handle) -> vise_status_t {
        ++static_cast<State*>(ctx)->shown;
        if (count != 5u || std::string_view(labels[4]) != "Fifth" || priority != 255u ||
            background != 6u)
            return VISE_ERR_INVALID_ARG;
        *handle = page;
        return VISE_OK;
    };
    bridge.page_poll = [](void*, uint64_t handle, int32_t* slot) -> vise_status_t {
        if (handle != page)
            return VISE_ERR_NOT_FOUND;
        *slot = 5;
        return VISE_OK;
    };
    bridge.page_close = [](void* ctx, uint64_t handle) -> vise_status_t {
        if (handle != page)
            return VISE_ERR_NOT_FOUND;
        ++static_cast<State*>(ctx)->closed;
        return VISE_OK;
    };
    CHECK(dir.write("pages.luau", R"(
        local UI = require("game_ui")
        local buttons = {"A", "B", "X", "Y", "Fifth"}
        local presses = 0
        local first = true
        vise.on_tick(function()
            if first then
                first = false
                local id, reason = UI.page({
                    title = "Choose", body = "One", buttons = buttons, priority = 255,
                    background = 6, on_button = function(slot) presses += slot end,
                })
                assert(id, tostring(reason))
                assert(not vise.gameui.page("Bad", "", {"a","b","c","d","e","f"}))
                assert(not vise.gameui.page("Bad", "", buttons, -1, 6))
                assert(not vise.gameui.page("Bad", "", buttons, 255, 7))
                assert(not vise.gameui.page("Bad", "", buttons, 1.5, 6))
            end
            UI.update()
            assert(presses == 5)
            vise.log("fifth button ok")
        end)
    )"));
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    for (int tick = 0; tick < 4; ++tick)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 0);
    CHECK(host.logs.last_info() == "fifth button ok");
    CHECK(state.shown == 1u && state.closed == 1u);
    CHECK(dir.write("pages.luau", R"(
        local g = table.clone(vise.gameui)
        local pages, groups, polls, clicks = 0, 0, 0, 0
        g.page = function() return "123" end
        g.page_poll = function() polls += 1 return 1 end
        g.page_close = function()
            pages += 1
            if pages % 2 == 1 then return false, "unavailable" end
            return true
        end
        g.group = function() return 7 end
        g.group_poll = function() error("closing group polled") end
        g.group_close = function()
            groups += 1
            if groups % 2 == 1 then return false, "unavailable" end
            return true
        end
        local p = assert(require("game_ui_native").provider_from(g))
        local opts = {on_button = function() clicks += 1 end}
        local id = assert(p.page_show(opts))
        local group = assert(p.group({options = {"OK"}}))
        assert(not p.page_close(id))
        assert(not group:remove())
        assert(p.page_close(id))
        assert(group:remove())
        assert(not group:exists())
        p.update()
        assert(polls == 0 and clicks == 0)

        assert(p.page_show(opts))
        p.update()
        assert(polls == 1 and clicks == 1 and pages == 3)
        p.update()
        assert(polls == 1 and clicks == 1 and pages == 4)

        assert(p.page_show(opts))
        assert(p.group({options = {"OK"}}))
        p.close_all()
        p.close_all()
        p.close_all()
        assert(groups == 4 and pages == 6 and clicks == 1)

        -- A selection callback can register its successor. Poll it next tick.
        local picks = 0
        local function open()
            assert(p.group({options = {{text = "Next", on_select = function()
                picks += 1
                if picks == 1 then open() end
            end}}}))
        end
        g.group_poll = function() return 1 end
        open()
        p.update()
        assert(picks == 1)
        p.update()
        assert(picks == 2)
        vise.log("retry cleanup ok")
    )"));
    CHECK(host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 0 && host.logs.last_info() == "retry cleanup ok");
    CHECK(dir.write("pages.luau", R"(
        local adapter = require("game_ui_native")
        local g = table.clone(vise.gameui)
        local touched = 0
        local function stale() touched += 1 end
        g.group = function() return 7 end
        g.group_poll, g.group_close = stale, stale
        g.page = function() return "123" end
        g.page_poll, g.page_close = stale, stale
        local p = assert(adapter.provider_from(g))
        local handle = assert(p.group({options = {"OK"}}))
        local id = assert(p.page_show({}))
        local before = g.generation()
        vise.on_tick(function()
            if before == g.generation() then
                assert(handle:exists())
                return
            end
            assert(not handle:exists() and not handle:remove())
            local next_provider = assert(adapter.provider_from(g))
            next_provider.update()
            next_provider.close_all()
            assert(touched == 0)
            assert(next_provider.page_show({}) ~= id)
            vise.log("fresh bridge")
        end)
    )"));
    CHECK(host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 0);
    CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.tick_failures == 0 && host.logs.last_info() == "fresh bridge");
    host.plugin.stop();
    return true;
}

bool gameui_partial_bridge()
{
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &bridge;
    bridge.status = [](void*, const char** text) -> vise_status_t {
        *text = "active";
        return VISE_OK;
    };
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.queue(R"(
        local g = vise.gameui
        assert(g.available() and g.status() == "active")
        local missing = {
            g.notice,
            g.hud,
            g.hud_poll,
            g.cancel,
            g.prompt,
            g.prompt_pressed,
            g.prompt_hide,
            g.group,
            g.group_poll,
            g.group_close,
            g.page,
            g.page_close,
            g.page_update,
            g.page_poll,
            g.phone.reminder_add,
            g.phone.message_send,
            g.phone.feed_post,
            g.phone.wallpaper_set,
            g.phone.picture_set,
            g.pause.row_add,
            g.pause.row_remove,
            g.settings.section_add,
            g.settings.section_remove,
            g.settings.row_remove,
            g.radio.station_add,
            g.radio.station_remove,
            g.radio.tile_set,
            g.picture_load,
            g.picture_release,
            g.picture_bind,
        }
        assert(#missing == 30)
        for index, fn in ipairs(missing) do
            local ok, why = fn()
            assert(ok == false and why == "not_supported", tostring(index))
        end
        vise.log("partial bridge ok")
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.logs.reload_failures == 0 && host.logs.last_info() == "partial bridge ok");
    host.plugin.stop();
    return true;
}

bool gameui_radio_owners()
{
    struct State {
        unsigned removes = 0;
        unsigned tiles = 0;
    } state;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.radio_station_add = [](void*, const char*, uint64_t, uint32_t* id) -> vise_status_t {
        *id = 42u; // The core reuses IDs for matching display names.
        return VISE_OK;
    };
    bridge.radio_tile_set = [](void* ctx, uint32_t, uint64_t) -> vise_status_t {
        ++static_cast<State*>(ctx)->tiles;
        return VISE_OK;
    };
    bridge.radio_station_remove = [](void* ctx, uint32_t) -> vise_status_t {
        return ++static_cast<State*>(ctx)->removes == 1u ? VISE_ERR_UNAVAILABLE : VISE_OK;
    };
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.queue(R"(
        local r = vise.gameui.radio
        assert(r.station_add("Radio") == 42 and r.station_add("Radio") == 42)
        vise.on_unload(function() assert(r.station_remove(42)) end)
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK && host.logs.reload_failures == 0);
    CHECK(host.queue(R"(
        assert(vise.gameui.radio.station_add("Radio") == 42)
        error("abort candidate")
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK && host.logs.reload_failures == 1);
    CHECK(state.removes == 0u);
    CHECK(host.queue(R"(
        local r = vise.gameui.radio
        assert(not r.station_remove(42) and not r.tile_set(42, 7))
        assert(r.station_add("Radio") == 42)
        vise.on_tick(function()
            assert(r.tile_set(42, 7))
            assert(not r.station_remove(42))
            assert(r.station_remove(42))
            assert(not r.tile_set(42, 7))
            assert(r.station_add("Radio") == 42)
            vise.log("radio replaced")
        end)
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK && has_info(host.logs, "radio replaced"));
    CHECK(host.logs.tick_failures == 0 && host.logs.unload_failures == 0);
    CHECK(state.removes == 2u && state.tiles == 1u);
    CHECK(host.set_gameui_bridge(nullptr) == VISE_OK && state.removes == 3u);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    host.plugin.stop();
    CHECK(state.removes == 3u);
    return true;
}

bool gameui_cleanup()
{
    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("gameui-cleanup");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib"));
    for (const char* name : {"game_ui", "game_ui_native", "prompt_helpers", "list_menu_helpers"}) {
        const auto path = std::string(name) + ".luau";
        CHECK(std::filesystem::copy_file(lib / path, dir.path / "lib" / path));
    }
    struct State {
        uint32_t next = 0;
        std::vector<uint32_t> attempts;
    } state;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &state;
    bridge.pause_row_add = [](void* ctx, const char*, uint32_t* id) -> vise_status_t {
        *id = ++static_cast<State*>(ctx)->next;
        return VISE_OK;
    };
    bridge.radio_station_add = [](void* ctx, const char*, uint64_t, uint32_t* id) -> vise_status_t {
        *id = ++static_cast<State*>(ctx)->next;
        return VISE_OK;
    };
    bridge.pause_row_remove = [](void* ctx, uint32_t id) -> vise_status_t {
        auto& calls = static_cast<State*>(ctx)->attempts;
        calls.push_back(id);
        if (id == 2u || id == 4u)
            return VISE_ERR_INVALID_ARG;
        return id == 3u && std::count(calls.begin(), calls.end(), 3u) == 1
                   ? VISE_ERR_UNAVAILABLE : VISE_OK;
    };
    bridge.radio_station_remove = [](void* ctx, uint32_t id) -> vise_status_t {
        static_cast<State*>(ctx)->attempts.push_back(id);
        return id == 2u || id == 4u ? VISE_OK : VISE_ERR_INVALID_ARG;
    };
    bridge.settings_section_add = bridge.pause_row_add;
    bridge.settings_row_add_ex = [](void* ctx, uint32_t, const char*, int32_t, int32_t,
                                    uint32_t* id) -> vise_status_t {
        *id = ++static_cast<State*>(ctx)->next;
        return VISE_OK;
    };
    bridge.settings_row_remove = [](void* ctx, uint32_t id) -> vise_status_t {
        static_cast<State*>(ctx)->attempts.push_back(id);
        return VISE_ERR_UNAVAILABLE;
    };
    bridge.settings_section_remove = bridge.pause_row_remove;
    CHECK(dir.write("owner.luau", R"(
        local adapter = require("game_ui_native")
        local resolve = adapter.provider_from
        local probes, online = 0, true
        adapter.provider_from = function(g)
            probes += 1
            if online then return resolve(g) end
            return nil
        end
        local UI = require("game_ui")
        local done = false
        vise.on_tick(function()
            probes = 0
            UI.update()
            assert(probes == 1, "provider probes per update: " .. tostring(probes))
            assert(UI.capabilities.pause_rows == (if online then "native" else false))
            if done then
                online = true
                return
            end
            done = true
            assert(UI.pause.remove(assert(UI.pause.row({text = "first"}))))
            assert(UI.radio.remove_station(assert(UI.radio.add_station({name = "first"}))))
            assert(UI.pause.row({text = "second"}) == 3)
            assert(UI.radio.add_station({name = "second"}) == 4)
            assert(UI.settings.section({title = "Display"}) == 5)
            assert(UI.settings.row({section = 5, label = "Timer"}) == 6)
            UI.close_all()
            online = false
        end)
    )"));
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    auto settle = [&] {
        return host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK;
    };
    CHECK(settle());
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 0);
    // Section removal retires its failed row. Only the pause row needs retry.
    CHECK(state.attempts == std::vector<uint32_t>({1u, 2u, 3u, 4u, 6u, 5u}));
    CHECK(dir.write("owner.luau", "vise.log('replacement')"));
    CHECK(settle());
    CHECK(host.logs.tick_failures == 0 && host.logs.unload_failures == 0);
    CHECK(host.logs.last_info() == "replacement");
    CHECK(state.attempts == std::vector<uint32_t>({1u, 2u, 3u, 4u, 6u, 5u, 3u}));
    host.plugin.stop();
    return true;
}

bool settings_callbacks()
{
    struct Settings {
        uint32_t next = 0;
        std::vector<uint32_t> polls;
    } settings;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &settings;
    bridge.settings_row_add_ex = [](void* ctx, uint32_t, const char*, int32_t, int32_t,
                                    uint32_t* out) -> vise_status_t {
        *out = ++static_cast<Settings*>(ctx)->next;
        return VISE_OK;
    };
    bridge.settings_row_remove = [](void*, uint32_t) -> vise_status_t { return VISE_OK; };
    bridge.settings_section_remove = bridge.settings_row_remove;
    bridge.settings_row_poll = [](void* ctx, uint32_t id, int32_t* value,
                                  int32_t* changed) -> vise_status_t {
        static_cast<Settings*>(ctx)->polls.push_back(id);
        *value = id == 1u ? 0 : 1;
        *changed = 1;
        return VISE_OK;
    };
    Host host;
    CHECK(host.start() && host.set_gameui_bridge);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.queue(R"(
        local s = vise.gameui.settings
        assert(not s.row_add(10, "bad", 0.5, 0))
        assert(not s.row_add(10, "bad", 0, 0.5))
        assert(not s.row_add(10, "bad", 0, {}))
        local first, second
        first = assert(s.row_add(10, "first", "bool", false, function(value)
            assert(value == false)
            assert(s.row_remove(first))
            assert(s.row_remove(second))
            assert(s.row_add(10, "replacement", 0, 1, function(on)
                assert(on == true)
                vise.log("replacement")
                assert(s.section_remove(10))
            end))
            error("removed callback")
        end))
        second = assert(s.row_add(10, "second", 0, 1, function() error("stale") end))
        assert(s.row_add(10, "third", 0, 0, function(value)
            assert(value == true)
            vise.log("third")
        end))
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(settings.polls == std::vector<uint32_t>({1u, 3u}));
    CHECK(host.logs.last_info() == "third");
    CHECK(host.logs.errors.size() == 2u && host.logs.errors[1].find("removed callback") != std::string::npos);
    settings.polls.clear();
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(settings.polls == std::vector<uint32_t>({3u, 4u}));
    CHECK(host.logs.last_info() == "replacement");
    settings.polls.clear();
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(settings.polls.empty() && host.logs.errors.size() == 2u);

    // Rebinding the same table preserves callbacks. A new host may reuse
    // every numeric ID, so none of the old rows may be polled there.
    CHECK(host.queue(R"(
        assert(vise.gameui.settings.row_add(11, "old host", 0, true, function()
            vise.log("old row")
        end))
    )") == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(settings.polls == std::vector<uint32_t>({5u, 5u}));
    Settings other;
    auto replacement = bridge;
    replacement.ctx = &other;
    CHECK(host.set_gameui_bridge(&replacement) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(other.polls.empty());
    host.plugin.stop();
    return true;
}

bool module_reload()
{
    TempDir dir("module-reload");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib/sub"));
    CHECK(dir.write("independent.luau", "vise.log('independent init')"));
    CHECK(dir.write("consumer.luau", R"(
        local value = require("wrapper")
        vise.log("consumer init")
        vise.on_tick(function() vise.log(value) end)
    )"));
    CHECK(dir.write("lib/wrapper.luau", "return require('sub/value')"));
    Host host;
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);
    auto poll = [&] { return host.core.dispatch(0.25) == VISE_OK; };
    CHECK(poll() && poll());
    CHECK(host.logs.reload_failures == 1);

    // Repair a missing transitive dependency without touching the root.
    CHECK(dir.write("lib/sub/value.luau", "return 'one'"));
    CHECK(poll() && poll());
    CHECK(host.logs.last_info() == "one");
    CHECK(dir.write("lib/sub/value.luau", "return 'two'"));
    CHECK(poll() && host.logs.last_info() == "one");
    CHECK(poll() && host.logs.last_info() == "two");

    // A broken edit is logged once. Reverting preserves the running VM.
    CHECK(dir.write("lib/sub/value.luau", "return ("));
    CHECK(poll() && poll() && poll() && poll());
    CHECK(host.logs.reload_failures == 2 && host.logs.last_info() == "two");
    CHECK(dir.write("lib/sub/value.luau", "return 'two'"));
    CHECK(poll() && poll());
    CHECK(std::filesystem::remove(dir.path / "lib/sub/value.luau"));
    CHECK(poll() && poll());
    CHECK(host.logs.reload_failures == 3 && host.logs.last_info() == "two");
    CHECK(dir.write("lib/wrapper.luau", "return 'new'"));
    CHECK(poll() && poll());
    CHECK(host.logs.last_info() == "new");
    CHECK(dir.write("lib/sub/value.luau", "return 'unused'"));
    CHECK(poll() && poll());
    const auto& logs = host.logs.infos;
    CHECK(std::count(logs.begin(), logs.end(), "consumer init") == 3);
    CHECK(std::count(logs.begin(), logs.end(), "independent init") == 1);
    CHECK(host.logs.tick_failures == 0);
    host.plugin.stop();
    return true;
}

bool require_and_config_limits()
{
    // 1. Unit tests: vise.ini limit parsing and safe clamping.
    {
        const auto defaults = vise::luau::parse_luau_limits_from_ini("");
        CHECK(defaults.max_scripts == 32u);
        CHECK(defaults.max_source_bytes == vise::luau::default_max_source_bytes);
        CHECK(defaults.max_storage_bytes == vise::luau::default_max_storage_bytes);

        const auto valid = vise::luau::parse_luau_limits_from_ini(
            "[vise]\n"
            "tick_hz = 60\n"
            "max_scripts = 24\n"
            "max_source_bytes = 131072\n"
            "max_storage_bytes = 262144\n");
        CHECK(valid.max_scripts == 24u);
        CHECK(valid.max_source_bytes == 131072u);
        CHECK(valid.max_storage_bytes == 262144u);

        // Below minimum -> clamped up to safe floor.
        const auto too_small = vise::luau::parse_luau_limits_from_ini(
            "[luau]\n"
            "max_scripts = 0\n"
            "max_source_bytes = 12\n"
            "max_storage_bytes = 0\n");
        CHECK(too_small.max_scripts == vise::luau::min_max_scripts);
        CHECK(too_small.max_source_bytes == vise::luau::min_max_source_bytes);
        CHECK(too_small.max_storage_bytes == vise::luau::min_max_storage_bytes);

        // Above maximum / integer overflow -> clamped to safe upper bound (cannot OOM).
        const auto too_large = vise::luau::parse_luau_limits_from_ini(
            "[vise]\n"
            "max_scripts = 999999\n"
            "max_source_bytes = 999999999999999999999999999\n"
            "max_storage_bytes = 500000000\n");
        CHECK(too_large.max_scripts == vise::luau::upper_max_scripts);
        CHECK(too_large.max_source_bytes == vise::luau::upper_max_source_bytes);
        CHECK(too_large.max_storage_bytes == vise::luau::upper_max_storage_bytes);

        // Malformed / negative values ignored safely (retain defaults).
        const auto garbage = vise::luau::parse_luau_limits_from_ini(
            "[vise]\n"
            "max_scripts = -5\n"
            "max_source_bytes = abc\n"
            "max_storage_bytes = 12.5\n");
        CHECK(garbage == defaults);
    }

    // 2. Unit tests: resolve_module_path strict sandboxing.
    {
        TempDir dir("unit-mod-resolve");
        CHECK(!dir.path.empty());
        std::error_code ec;
        CHECK(std::filesystem::create_directories(dir.path / "lib" / "sub", ec) && !ec);
        CHECK(dir.write("lib/math_helpers.luau", "return { pi = 3 }\n"));
        CHECK(dir.write("lib/sub/util.luau", "return { ok = true }\n"));
        CHECK(dir.write("outside.luau", "return {}\n"));

        const auto ok_flat = vise::luau::resolve_module_path(dir.path, "math_helpers");
        CHECK(ok_flat.has_value());
        CHECK(ok_flat->filename() == "math_helpers.luau");

        const auto ok_nested = vise::luau::resolve_module_path(dir.path, "sub/util");
        CHECK(ok_nested.has_value());
        CHECK(ok_nested->filename() == "util.luau");

        CHECK(!vise::luau::resolve_module_path(dir.path, "").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "missing").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "..").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "../outside").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "sub/../../outside").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "/etc/passwd").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "sub/").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "sub//util").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "sub\\util").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "C:math_helpers").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, ".hidden").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "sub/.hidden").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "trailing.").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "CON").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "nul").has_value());
        CHECK(!vise::luau::resolve_module_path(dir.path, "COM1").has_value());
        const std::string with_nul("math\0helpers", 12);
        CHECK(!vise::luau::resolve_module_path(dir.path, with_nul).has_value());

        // Trailing-slash & dot-segment scripts_dir must still resolve parent vise.ini.
        TempDir cfg_root("unit-cfg-trailing-slash");
        CHECK(!cfg_root.path.empty());
        const auto cfg_scripts = cfg_root.path / "scripts";
        CHECK(std::filesystem::create_directories(cfg_scripts, ec) && !ec);
        CHECK(cfg_root.write("vise.ini",
                             "[vise]\n"
                             "max_scripts = 17\n"
                             "max_source_bytes = 8192\n"
                             "max_storage_bytes = 12288\n"));
        const auto from_trailing = vise::luau::load_luau_limits_for_scripts_dir(cfg_scripts / "");
        CHECK(from_trailing.max_scripts == 17u);
        CHECK(from_trailing.max_source_bytes == 8192u);
        CHECK(from_trailing.max_storage_bytes == 12288u);

        const auto from_dot = vise::luau::load_luau_limits_for_scripts_dir(cfg_scripts / ".");
        CHECK(from_dot.max_scripts == 17u);
        CHECK(from_dot.max_source_bytes == 8192u);
        CHECK(from_dot.max_storage_bytes == 12288u);

        // Symlinked scripts_dir must be rejected even with a trailing separator.
        const auto sym_scripts = dir.path.parent_path() / (dir.path.filename().string() + "-sym");
        std::filesystem::create_directory_symlink(dir.path, sym_scripts, ec);
        if (!ec) {
            CHECK(!vise::luau::resolve_module_path(sym_scripts, "math_helpers").has_value());
            CHECK(!vise::luau::resolve_module_path(sym_scripts / "", "math_helpers").has_value());
            std::error_code rm_ec;
            std::filesystem::remove(sym_scripts, rm_ec);
        }
    }

    // 3. Integration tests: require() loading, caching, traversal rejection, circular guard, size cap.
    {
        TempDir root("require-integration");
        CHECK(!root.path.empty());
        const auto scripts_dir = root.path / "scripts";
        std::error_code ec;
        CHECK(std::filesystem::create_directories(scripts_dir / "lib" / "nested", ec) && !ec);

        // Configure small 4 KiB source and storage limits via parent vise.ini.
        CHECK(root.write("vise.ini",
                         "[vise]\n"
                         "max_scripts = 10\n"
                         "max_source_bytes = 4096\n"
                         "max_storage_bytes = 4096\n"));

        // Counter module to verify per-VM caching (init runs once).
        {
            std::ofstream out(scripts_dir / "lib" / "counter.luau", std::ios::binary | std::ios::trunc);
            out << "local M = { loads = 1, value = 41 }\n"
                   "function M.bump() M.value += 1 return M.value end\n"
                   "return M\n";
            CHECK(!!out);
        }
        // Nested module.
        {
            std::ofstream out(scripts_dir / "lib" / "nested" / "calc.luau",
                              std::ios::binary | std::ios::trunc);
            out << "local c = require(\"counter\")\n"
                   "return { doubled = function(x: number): number return x * 2 + c.loads end }\n";
            CHECK(!!out);
        }
        // Circular modules a -> b -> a.
        {
            std::ofstream out(scripts_dir / "lib" / "cyc_a.luau", std::ios::binary | std::ios::trunc);
            out << "local b = require(\"cyc_b\")\nreturn { b = b }\n";
            CHECK(!!out);
        }
        {
            std::ofstream out(scripts_dir / "lib" / "cyc_b.luau", std::ios::binary | std::ios::trunc);
            out << "local a = require(\"cyc_a\")\nreturn { a = a }\n";
            CHECK(!!out);
        }
        // Oversized module (> 4096 bytes configured in vise.ini).
        {
            std::ofstream out(scripts_dir / "lib" / "huge.luau", std::ios::binary | std::ios::trunc);
            out << "-- " << std::string(5000, 'x') << "\nreturn {}\n";
            CHECK(!!out);
        }
        // Outside file that path traversal must never reach.
        CHECK(root.write("secret.luau", "return { leaked = true }\n"));

        // Main script exercising require(), caching, traversal, circular, oversized, and storage cap.
        {
            std::ofstream out(scripts_dir / "main.luau", std::ios::binary | std::ios::trunc);
            out << R"(
                local c1 = require("counter")
                local c2 = require("counter")
                assert(c1 == c2, "cache identity failed")
                assert(c1.bump() == 42, "first bump failed")
                assert(c2.value == 42, "shared cached state failed")

                local calc = require("nested/calc")
                assert(calc.doubled(10) == 21, "nested require failed")

                local bad_names = {
                    "../secret",
                    "../../secret",
                    "/etc/passwd",
                    "nested\\calc",
                    "C:counter",
                    ".hidden",
                    "nested/.hidden",
                    "CON",
                    "counter\0extra",
                }
                for _, bad in ipairs(bad_names) do
                    local ok = pcall(require, bad)
                    assert(not ok, "expected traversal rejection for " .. bad)
                end

                local cyc_ok, cyc_err = pcall(require, "cyc_a")
                assert(not cyc_ok, "expected circular require error")
                assert(string.find(tostring(cyc_err), "circular require", 1, true) ~= nil,
                    "unexpected circular error: " .. tostring(cyc_err))

                local huge_ok, huge_err = pcall(require, "huge")
                assert(not huge_ok, "expected oversized module rejection")
                assert(string.find(tostring(huge_err), "size limit", 1, true) ~= nil,
                    "unexpected size error: " .. tostring(huge_err))

                -- Verify configured max_storage_bytes = 4096 is enforced.
                assert(vise.storage.set("small", "ok") == true, "small write failed")
                assert(vise.storage.set("too_big", string.rep("A", 5000)) == false,
                    "expected 4096-byte storage cap rejection")

                vise.log("REQUIRE_AND_LIMITS_OK")
            )";
            CHECK(!!out);
        }

        // Add 9 more trivial scripts so total = 10 scripts (allowed by max_scripts = 10).
        for (int i = 1; i <= 9; ++i) {
            std::ofstream out(scripts_dir / ("extra_" + std::to_string(i) + ".luau"),
                              std::ios::binary | std::ios::trunc);
            out << "local _ = " << i << "\n";
            CHECK(!!out);
        }

        Host host;
        CHECK(host.start());
        CHECK(host.watch(scripts_dir) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0u);
        CHECK(std::find(host.logs.infos.begin(), host.logs.infos.end(), "REQUIRE_AND_LIMITS_OK") !=
              host.logs.infos.end());
        host.plugin.stop();
    }

    return true;
}

bool linux_evdev_input_tests()
{
    // 1. Exhaustive VISE key -> Linux evdev mapping and round-trip parity across
    //    all 89 named keys, 11 single-char symbols, A-Z, 0-9, and F1-F24.
    constexpr std::array<std::string_view, 89> kAllNamedKeys{{
        "LMB", "MOUSE1", "RMB", "MOUSE2", "MMB", "MOUSE3", "XBUTTON1", "MOUSE4", "XBUTTON2", "MOUSE5",
        "BACKSPACE", "BACK", "TAB", "ENTER", "RETURN", "SHIFT", "CTRL", "CONTROL", "ALT", "MENU",
        "PAUSE", "CAPSLOCK", "CAPS", "ESC", "ESCAPE", "SPACE", "SPACEBAR", "PAGEUP", "PGUP",
        "PAGEDOWN", "PGDN", "END", "HOME", "LEFT", "UP", "RIGHT", "DOWN", "INSERT", "INS",
        "DELETE", "DEL",
        "NUMPAD0", "NUMPAD1", "NUMPAD2", "NUMPAD3", "NUMPAD4",
        "NUMPAD5", "NUMPAD6", "NUMPAD7", "NUMPAD8", "NUMPAD9",
        "NUM0", "NUM1", "NUM2", "NUM3", "NUM4", "NUM5", "NUM6", "NUM7", "NUM8", "NUM9",
        "MULTIPLY", "ADD", "SUBTRACT", "DECIMAL", "DIVIDE",
        "LSHIFT", "RSHIFT", "LCTRL", "LCONTROL", "RCTRL", "RCONTROL", "LALT", "LMENU", "RALT", "RMENU",
        "SEMICOLON", "EQUALS", "PLUS", "COMMA", "MINUS", "PERIOD",
        "SLASH", "GRAVE", "TILDE", "LBRACKET", "BACKSLASH", "RBRACKET", "APOSTROPHE",
    }};
    constexpr std::array<std::string_view, 11> kAllSingleCharSymbols{{
        "-", "=", "[", "]", ";", "'", ",", ".", "/", "\\", "`",
    }};

    auto verify_key_mapping = [](std::string_view key_name) -> bool {
        const int vk = vise::luau::resolve_virtual_key(key_name);
        CHECK(vk >= 0 && vk <= 255);
        const int ev = vise::luau::vk_to_evdev_code(vk);
        CHECK(ev > 0 && ev <= static_cast<int>(vise::luau::evdev::kKeyMax));
        const int rt = vise::luau::evdev_code_to_vk(ev);
        if (vk == 0x10) {
            CHECK(rt == 0xA0);
            CHECK(vise::luau::vk_to_evdev_secondary_code(vk) == static_cast<int>(vise::luau::evdev::kKeyRightShift));
        } else if (vk == 0x11) {
            CHECK(rt == 0xA2);
            CHECK(vise::luau::vk_to_evdev_secondary_code(vk) == static_cast<int>(vise::luau::evdev::kKeyRightCtrl));
        } else if (vk == 0x12) {
            CHECK(rt == 0xA4);
            CHECK(vise::luau::vk_to_evdev_secondary_code(vk) == static_cast<int>(vise::luau::evdev::kKeyRightAlt));
        } else {
            CHECK(rt == vk);
        }
        return true;
    };

    for (std::string_view name : kAllNamedKeys)
        CHECK(verify_key_mapping(name));
    for (std::string_view sym : kAllSingleCharSymbols)
        CHECK(verify_key_mapping(sym));
    for (char ch = 'A'; ch <= 'Z'; ++ch) {
        const std::string s(1u, ch);
        CHECK(verify_key_mapping(s));
    }
    for (char ch = '0'; ch <= '9'; ++ch) {
        const std::string s(1u, ch);
        CHECK(verify_key_mapping(s));
    }
    for (int f = 1; f <= 24; ++f) {
        const std::string s = "F" + std::to_string(f);
        CHECK(verify_key_mapping(s));
    }

    // Secondary Enter (numpad Enter) round-trips back to VK_RETURN.
    CHECK(vise::luau::vk_to_evdev_secondary_code(0x0D) == static_cast<int>(vise::luau::evdev::kKeyKpEnter));
    CHECK(vise::luau::evdev_code_to_vk(vise::luau::evdev::kKeyKpEnter) == 0x0D);

    // Out-of-range and unmapped codes safely return -1.
    CHECK(vise::luau::vk_to_evdev_code(-1) == -1);
    CHECK(vise::luau::vk_to_evdev_code(0) == -1);
    CHECK(vise::luau::vk_to_evdev_code(256) == -1);
    CHECK(vise::luau::evdev_code_to_vk(-1) == -1);
    CHECK(vise::luau::evdev_code_to_vk(0) == -1);
    CHECK(vise::luau::evdev_code_to_vk(static_cast<int>(vise::luau::evdev::kKeyMax) + 1) == -1);

    // 2. Simulated evdev key-down / repeat / key-up / reset state transitions.
    vise::luau::EvdevKeyState state;
    const int vk_f7 = vise::luau::resolve_virtual_key("F7");
    const int vk_w = vise::luau::resolve_virtual_key("W");
    const int vk_lmb = vise::luau::resolve_virtual_key("LMB");
    CHECK(!state.is_vk_down(vk_f7));
    CHECK(!state.is_vk_down(vk_w));
    CHECK(!state.is_vk_down(vk_lmb));

    // Press, repeat, release on F7.
    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyF7, vise::luau::evdev::kKeyPress);
    CHECK(state.is_evdev_key_down(vise::luau::evdev::kKeyF7));
    CHECK(state.is_vk_down(vk_f7));
    CHECK(!state.is_vk_down(vk_w));

    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyF7, vise::luau::evdev::kKeyRepeat);
    CHECK(state.is_vk_down(vk_f7));

    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyF7, vise::luau::evdev::kKeyRelease);
    CHECK(!state.is_evdev_key_down(vise::luau::evdev::kKeyF7));
    CHECK(!state.is_vk_down(vk_f7));

    // Non-EV_KEY events and out-of-range keycodes are safely ignored.
    state.apply_event(vise::luau::evdev::kEvSyn, vise::luau::evdev::kKeyW, vise::luau::evdev::kKeyPress);
    state.apply_event(0x02u, vise::luau::evdev::kKeyW, vise::luau::evdev::kKeyPress);
    state.apply_event(vise::luau::evdev::kEvKey, static_cast<std::uint16_t>(vise::luau::evdev::kKeyMax + 1u), vise::luau::evdev::kKeyPress);
    CHECK(!state.is_vk_down(vk_w));
    CHECK(!state.is_evdev_key_down(static_cast<std::uint16_t>(vise::luau::evdev::kKeyMax + 1u)));

    // Generic modifiers respond to either physical side; mouse buttons work.
    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyRightShift, vise::luau::evdev::kKeyPress);
    CHECK(state.is_vk_down(vise::luau::resolve_virtual_key("RSHIFT")));
    CHECK(state.is_vk_down(vise::luau::resolve_virtual_key("SHIFT")));
    CHECK(!state.is_vk_down(vise::luau::resolve_virtual_key("LSHIFT")));

    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyKpEnter, vise::luau::evdev::kKeyPress);
    CHECK(state.is_vk_down(vise::luau::resolve_virtual_key("ENTER")));

    state.apply_event(vise::luau::evdev::kEvKey, vise::luau::evdev::kBtnLeft, vise::luau::evdev::kKeyPress);
    CHECK(state.is_vk_down(vk_lmb));

    // Reset releases all pressed keys cleanly.
    state.reset();
    CHECK(!state.is_vk_down(vise::luau::resolve_virtual_key("RSHIFT")));
    CHECK(!state.is_vk_down(vise::luau::resolve_virtual_key("SHIFT")));
    CHECK(!state.is_vk_down(vise::luau::resolve_virtual_key("ENTER")));
    CHECK(!state.is_vk_down(vk_lmb));

    // Bitmap sync (EVIOCGKEY-compatible) merges and replaces cleanly.
    std::array<std::uint8_t, vise::luau::evdev::kKeyBitmapBytes> bits_a{};
    bits_a[vise::luau::evdev::kKeyW / 8u] |= static_cast<std::uint8_t>(1u << (vise::luau::evdev::kKeyW % 8u));
    state.set_key_bitmap(bits_a.data(), bits_a.size());
    CHECK(state.is_vk_down(vk_w));
    CHECK(!state.is_vk_down(vk_f7));

    std::array<std::uint8_t, vise::luau::evdev::kKeyBitmapBytes> bits_b{};
    bits_b[vise::luau::evdev::kKeyF7 / 8u] |= static_cast<std::uint8_t>(1u << (vise::luau::evdev::kKeyF7 % 8u));
    state.apply_key_bitmap(bits_b.data(), bits_b.size());
    CHECK(state.is_vk_down(vk_w));
    CHECK(state.is_vk_down(vk_f7));

    state.reset();
    CHECK(!state.is_vk_down(vk_w));
    CHECK(!state.is_vk_down(vk_f7));

    // 3. Safe no-op behavior when no device is open.
    vise::luau::LinuxEvdevBackend backend;
    CHECK(backend.open_device_count() == 0u);
    backend.poll();
    CHECK(!backend.is_vk_down(vk_f7));
    CHECK(!backend.is_vk_down(-1));
    CHECK(!backend.is_vk_down(256));
    backend.shutdown();
    backend.shutdown();
    CHECK(backend.open_device_count() == 0u);

#if defined(__linux__)
    // 4. Multi-device key isolation, disconnect preservation, partial input_event
    //    reassembly, and duplicate/directory filtering via VISE_LINUX_INPUT_DEV.
    {
        struct EnvGuard {
            std::string key;
            bool had_value = false;
            std::string prev_value;
            explicit EnvGuard(const char* name) : key(name)
            {
                if (const char* cur = std::getenv(name)) {
                    had_value = true;
                    prev_value = cur;
                }
            }
            ~EnvGuard()
            {
                if (had_value)
                    ::setenv(key.c_str(), prev_value.c_str(), 1);
                else
                    ::unsetenv(key.c_str());
            }
        };

        TempDir ev_dir("linux-evdev-fifo");
        CHECK(!ev_dir.path.empty());
        const auto fifo1_path = ev_dir.path / "event_a";
        const auto fifo2_path = ev_dir.path / "event_b";
        const auto fifo1_sym = ev_dir.path / "event_a_sym";
        CHECK(::mkfifo(fifo1_path.c_str(), 0600) == 0);
        CHECK(::mkfifo(fifo2_path.c_str(), 0600) == 0);
        std::error_code sym_ec;
        std::filesystem::create_symlink(fifo1_path, fifo1_sym, sym_ec);
        CHECK(!sym_ec);

        // Open both ends read-write non-blocking so the reader gets EAGAIN when
        // idle and EOF only once we explicitly close the peer fd.
        int wfd1 = ::open(fifo1_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        int wfd2 = ::open(fifo2_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        CHECK(wfd1 >= 0 && wfd2 >= 0);

        struct FdCloser {
            int& fd;
            ~FdCloser()
            {
                if (fd >= 0) {
                    ::close(fd);
                    fd = -1;
                }
            }
        } close_w1{wfd1}, close_w2{wfd2};

        EnvGuard guard_opt("VISE_LINUX_INPUT");
        EnvGuard guard_dev("VISE_LINUX_INPUT_DEV");
        ::unsetenv("VISE_LINUX_INPUT");

        // Include a directory, a duplicate path, and a symlink to fifo1 alongside fifo2.
        const std::string dev_list = ev_dir.path.string() + ":" + fifo1_path.string() + ":" +
                                     fifo1_path.string() + ":" + fifo1_sym.string() + "," +
                                     fifo2_path.string();
        CHECK(::setenv("VISE_LINUX_INPUT_DEV", dev_list.c_str(), 1) == 0);

        auto write_ev = [](int fd, std::uint16_t type, std::uint16_t code,
                           std::int32_t value) -> bool {
            struct input_event ev{};
            ev.type = type;
            ev.code = code;
            ev.value = value;
            return ::write(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev));
        };

        vise::luau::LinuxEvdevBackend live_backend;
        live_backend.poll();
        // Directory rejected; duplicate path & symlink deduplicated -> exactly 2 devices.
        CHECK(live_backend.open_device_count() == 2u);

        // Both devices press W. Releasing W on device 2 must keep W pressed via device 1.
        CHECK(write_ev(wfd1, vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyW,
                       vise::luau::evdev::kKeyPress));
        CHECK(write_ev(wfd2, vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyW,
                       vise::luau::evdev::kKeyPress));
        CHECK(live_backend.is_vk_down(vk_w));

        CHECK(write_ev(wfd2, vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyW,
                       vise::luau::evdev::kKeyRelease));
        CHECK(live_backend.is_vk_down(vk_w));

        // Press F7 on device 1 and disconnect device 2: device 1's keys must stay down.
        CHECK(write_ev(wfd1, vise::luau::evdev::kEvKey, vise::luau::evdev::kKeyF7,
                       vise::luau::evdev::kKeyPress));
        CHECK(live_backend.is_vk_down(vk_f7));

        ::close(wfd2);
        wfd2 = -1;
        live_backend.poll();
        CHECK(live_backend.open_device_count() == 1u);
        CHECK(live_backend.is_vk_down(vk_w));
        CHECK(live_backend.is_vk_down(vk_f7));

        // Partial input_event split across two reads must reassemble cleanly.
        const int vk_space = vise::luau::resolve_virtual_key("SPACE");
        struct input_event split_ev{};
        split_ev.type = vise::luau::evdev::kEvKey;
        split_ev.code = vise::luau::evdev::kKeySpace;
        split_ev.value = vise::luau::evdev::kKeyPress;
        const auto* raw = reinterpret_cast<const std::uint8_t*>(&split_ev);
        const std::size_t half = sizeof(split_ev) / 2u;
        CHECK(::write(wfd1, raw, half) == static_cast<ssize_t>(half));
        live_backend.poll();
        CHECK(!live_backend.is_vk_down(vk_space));
        CHECK(::write(wfd1, raw + half, sizeof(split_ev) - half) ==
              static_cast<ssize_t>(sizeof(split_ev) - half));
        CHECK(live_backend.is_vk_down(vk_space));

        live_backend.shutdown();
        CHECK(live_backend.open_device_count() == 0u);
    }
#endif

    return true;
}

bool menu_owner_tests()
{
    // This scenario runs in its own process. Redirect the mailbox before loading the DLL.
    TempDir dir("menu-owners");
    CHECK(dir.path.is_absolute());
#ifdef _WIN32
    CHECK(_wputenv_s(L"LOCALAPPDATA", dir.path.c_str()) == 0);
#else
    CHECK(::setenv("TMPDIR", dir.path.c_str(), 1) == 0);
#endif
    const auto mailbox = dir.path / "VISE";
    CHECK(vise::luau::resolve_menu_bridge_dir() == mailbox);
    const auto file = mailbox / "custom_menu.json";
    CHECK(dir.write("a.luau", R"(
        assert(vise.menu.sync('{"menus":[{"id":"a","title":"Alpha"}]}'))
    )"));
    CHECK(dir.write("b.luau", R"(
        assert(vise.menu.sync('{"menus":[{"id":"b","title":"Bravo"}]}'))
    )"));
    Host host;
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);
    std::string json;
    auto settle = [&] {
        return host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK &&
               read_file_text(file, json);
    };
    CHECK(settle());
    CHECK(host.logs.reload_failures == 0);
    CHECK(json.find("Alpha") != std::string::npos && json.find("Bravo") != std::string::npos);
    const auto both = json;
    CHECK(dir.write("a.luau", R"(
        assert(vise.menu.sync('{"menus":[{"id":"c","title":"Charlie"}]}'))
        error("abort replacement")
    )"));
    CHECK(settle() && json == both && host.logs.reload_failures == 1);
    CHECK(dir.write("a.luau", R"(
        assert(vise.menu.sync('{"menus":[{"id":"b","title":"Collision"}]}'))
    )"));
    CHECK(settle() && json == both && host.logs.reload_failures == 2);
    CHECK(dir.write("a.luau", R"(
        vise.on_tick(function()
            assert(vise.menu.sync('{"menus":[{"id":"c","title":"Charlie"}]}'))
            if vise.menu.poll_cmd() then vise.log("owner received click") end
        end)
    )"));
    CHECK(settle());
    CHECK(json.find("Alpha") == std::string::npos && json.find("Charlie") != std::string::npos &&
          json.find("Bravo") != std::string::npos);
    CHECK(dir.write("listener.luau", R"(
        assert(not vise.menu.sync('{"menus":[{"id":"c!","title":"Collision"}]}'))
        vise.on_tick(function() assert(vise.menu.poll_cmd() == nil) end)
    )"));
    CHECK(dir.write("VISE/custom_menu_cmd.json",
                    R"({"seq":1,"menu_id":"c","item_id":"run","type":"action"})"));
    CHECK(settle() && host.logs.tick_failures == 0);
    CHECK(std::count(host.logs.infos.begin(), host.logs.infos.end(), "owner received click") > 0);
    CHECK(std::filesystem::remove(dir.path / "b.luau"));
    CHECK(settle());
    CHECK(json.find("Charlie") != std::string::npos && json.find("Bravo") == std::string::npos);
    CHECK(dir.write("a.luau", "return true"));
    CHECK(settle() && json == R"({"menus":[]})");
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 2);
    host.plugin.stop();
    return true;
}

bool menu_bridge_and_libs_tests()
{
    // 1. Unit tests for sandboxed C++ menu bridge helpers (in isolated TempDir).
    {
        TempDir bridge_dir("menu-bridge-io");
        CHECK(!bridge_dir.path.empty());

        CHECK(!vise::luau::write_menu_bridge_json("", bridge_dir.path));
        CHECK(!vise::luau::write_menu_bridge_json("{bad json", bridge_dir.path));
        CHECK(!vise::luau::write_menu_bridge_json("[1,2,3]", bridge_dir.path));
        const std::string with_nul("{\"menus\":[]}\0", 13);
        CHECK(!vise::luau::write_menu_bridge_json(with_nul, bridge_dir.path));
        const std::string oversized =
            "{\"pad\":\"" + std::string(vise::luau::max_menu_bridge_bytes + 64u, 'x') + "\"}";
        CHECK(!vise::luau::write_menu_bridge_json(oversized, bridge_dir.path));

        const std::string valid_menu =
            R"({"menus":[{"id":"cruise","title":"Cruise","description":"Test","items":[{"id":"en","label":"Engage","description":"On","type":"toggle","value":false}]}]})";
        CHECK(vise::luau::write_menu_bridge_json(valid_menu, bridge_dir.path));

        std::string written;
        CHECK(read_file_text(bridge_dir.path / "custom_menu.json", written));
        CHECK(written == valid_menu);

        // Absent command file returns nullopt.
        CHECK(!vise::luau::read_menu_bridge_cmd_json(bridge_dir.path).has_value());

        // Valid command file reads cleanly.
        const std::string cmd_json =
            R"({"seq":4,"menu_id":"cruise","item_id":"en","type":"toggle","value":true})";
        CHECK(bridge_dir.write("custom_menu_cmd.json", cmd_json));
        const auto polled = vise::luau::read_menu_bridge_cmd_json(bridge_dir.path);
        CHECK(polled.has_value());
        CHECK(*polled == cmd_json);

        // Oversized command file (> 32 KiB) is rejected.
        CHECK(bridge_dir.write("custom_menu_cmd.json",
                               std::string(vise::luau::max_menu_bridge_bytes + 16u, ' ')));
        CHECK(!vise::luau::read_menu_bridge_cmd_json(bridge_dir.path).has_value());
    }

    // 2. Real vise-luau VM test: require("math_helpers") & require("menu_bridge") from scripts/lib/.
    {
        const auto lib_src_dir = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
        std::string math_src;
        std::string bridge_src;
        CHECK(read_file_text(lib_src_dir / "math_helpers.luau", math_src));
        CHECK(read_file_text(lib_src_dir / "menu_bridge.luau", bridge_src));

        // A newly loaded bridge must ignore the last command left on disk.
        // Simulate the mailbox without touching the user's menu files.
        {
            TempDir mailbox("menu-mailbox");
            CHECK(!mailbox.path.empty());
            CHECK(std::filesystem::create_directories(mailbox.path / "lib"));
            CHECK(mailbox.write("lib/menu_bridge.luau", std::string(R"(
                local reads = 0
                local vise = { menu = { poll_cmd = function()
                    reads += 1
                    local seq = if reads <= 2 then 12 else 13
                    return '{"seq":' .. seq .. ',"menu_id":"tools","item_id":"run","type":"action"}'
                end } }
            )") + bridge_src));
            CHECK(mailbox.write("menu.luau", R"(
                local bridge = require("menu_bridge").new()
                local hits = 0
                bridge:add_menu("tools", "Tools"):add_action("run", "Run", "", function()
                    hits += 1
                end)
                assert(bridge:poll() == nil and hits == 0)
                assert(bridge:poll().seq == 13 and hits == 1)
                assert(bridge:poll() == nil and hits == 1)
                local reset = '{"session":"next","seq":1,"menu_id":"tools","item_id":"run","type":"action"}'
                assert(bridge:dispatch_command_json(reset) and hits == 2)
                assert(bridge:dispatch_command_json(reset) == nil and hits == 2)
                assert(bridge:dispatch_command_json('{"seq":2,"menu_id":"tools","item_id":"run","type":"toggle"}') == nil)
                vise.log("mailbox ok")
            )"));
            Host host;
            CHECK(host.start() && host.watch(mailbox.path) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.logs.reload_failures == 0u && host.logs.last_info() == "mailbox ok");
            host.plugin.stop();
        }

        TempDir root("lib-modules-vm");
        CHECK(!root.path.empty());
        const auto scripts_dir = root.path / "scripts";
        std::error_code ec;
        CHECK(std::filesystem::create_directories(scripts_dir / "lib", ec) && !ec);

        {
            std::ofstream out(scripts_dir / "lib" / "math_helpers.luau",
                              std::ios::binary | std::ios::trunc);
            out.write(math_src.data(), static_cast<std::streamsize>(math_src.size()));
            CHECK(!!out);
        }
        {
            std::ofstream out(scripts_dir / "lib" / "menu_bridge.luau",
                              std::ios::binary | std::ios::trunc);
            out.write(bridge_src.data(), static_cast<std::streamsize>(bridge_src.size()));
            CHECK(!!out);
        }

        {
            std::ofstream out(scripts_dir / "verify_libs.luau",
                              std::ios::binary | std::ios::trunc);
            out << R"(
                local Math = require("math_helpers")
                local MenuBridge = require("menu_bridge")

                -- Verify math_helpers functions
                assert(Math.clamp(150, 0, 100) == 100)
                assert(Math.clamp(-5, 0, 100) == 0)
                assert(Math.lerp(10, 20, 0.5) == 15)
                assert(Math.inv_lerp(10, 20, 15) == 0.5)
                assert(Math.remap(50, 0, 100, 0, 200, true) == 100)
                assert(Math.round(2.6) == 3 and Math.round(-2.6) == -3)
                assert(math.abs(Math.vec3_dist(0, 0, 0, 3, 4, 0) - 5.0) < 1e-6)
                local nx, ny, nz = Math.vec3_normalize(0, 5, 0)
                assert(math.abs(nx) < 1e-6 and math.abs(ny - 1.0) < 1e-6 and math.abs(nz) < 1e-6)

                -- Verify vise.menu surface is read-only and enforces validation/size cap
                assert(type(vise.menu) == "table")
                assert(type(vise.menu.sync) == "function")
                assert(type(vise.menu.poll_cmd) == "function")
                local ok_ro = pcall(function() vise.menu.sync = nil end)
                assert(not ok_ro, "vise.menu must be read-only")
                assert(vise.menu.sync("") == false)
                assert(vise.menu.sync("not-json") == false)
                assert(vise.menu.sync("[1,2,3]") == false)
                assert(vise.menu.sync(string.rep("A", 33000)) == false)

                -- Verify menu_bridge sanitization, JSON encoding, builder & command dispatch
                assert(MenuBridge.sanitize_id("cruise control!@#_1.0") == "cruisecontrol_1.0")
                assert(MenuBridge.escape_json('a"b\\c\nd') == 'a\\"b\\\\c\\nd')
                local encoded = MenuBridge.encode_json({ b = 2, a = { 1, true, "ok" } })
                assert(encoded == '{"a":[1,true,"ok"],"b":2}', "unexpected encode_json: " .. encoded)

                local bridge = MenuBridge.new()
                local page = bridge:add_menu("cruise_control", "Cruise Control", "Speed lock")
                local toggle_hits = 0
                local last_toggle = false
                local action_hits = 0

                page:add_toggle("cruise_engaged", "Engage Cruise", "Lock speed", false, function(on)
                    toggle_hits += 1
                    last_toggle = on
                end)
                page:add_action("speed_up", "+10 KM/H", "Increase speed", function()
                    action_hits += 1
                end)

                local json_out = bridge:to_json()
                assert(not pcall(function() page:add_action("cruise_engaged!", "Duplicate") end))
                assert(not pcall(function() page:add_toggle("speed_up?", "Duplicate") end))
                assert(not pcall(function() MenuBridge.new():add_menu("cruise_control!", "Duplicate") end))
                assert(bridge:to_json() == json_out)
                local euro = string.char(226, 130, 172)
                assert(MenuBridge.sanitize_text("ab" .. euro, 4) == "ab")
                assert(MenuBridge.sanitize_text("ab" .. euro, 5) == "ab" .. euro)
                assert(MenuBridge.sanitize_text("abc", 0) == "")
                assert(string.find(json_out, '"menus":[{', 1, true) ~= nil)
                assert(string.find(json_out, '"id":"cruise_control"', 1, true) ~= nil)
                assert(string.find(json_out, '"type":"toggle","value":false', 1, true) ~= nil)
                assert(string.find(json_out, '"type":"action"', 1, true) ~= nil)

                local cmd1 = bridge:dispatch_command_json(
                    '{"seq":1,"menu_id":"cruise_control","item_id":"cruise_engaged","type":"toggle","value":true}'
                )
                assert(cmd1 ~= nil and cmd1.seq == 1 and toggle_hits == 1 and last_toggle == true)
                assert(page:get_toggle("cruise_engaged") == true)

                -- Duplicate seq must be ignored
                local dup = bridge:dispatch_command_json(
                    '{"seq":1,"menu_id":"cruise_control","item_id":"cruise_engaged","type":"toggle","value":false}'
                )
                assert(dup == nil and toggle_hits == 1)

                local cmd2 = bridge:dispatch_command_json(
                    '{"seq":2,"menu_id":"cruise_control","item_id":"speed_up","type":"action","value":false}'
                )
                assert(cmd2 ~= nil and cmd2.seq == 2 and action_hits == 1)

                local key_fn = MenuBridge.bind_key("BACKSLASH", { shift = true })
                assert(type(key_fn) == "function" and key_fn() == false)

                vise.log("MENU_BRIDGE_AND_LIBS_OK")
            )";
            CHECK(!!out);
        }

        Host host;
        CHECK(host.start());
        CHECK(host.watch(scripts_dir) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0u);
        CHECK(host.logs.tick_failures == 0u);
        CHECK(std::find(host.logs.infos.begin(), host.logs.infos.end(),
                        "MENU_BRIDGE_AND_LIBS_OK") != host.logs.infos.end());
        host.plugin.stop();
    }

    return true;
}

// scripts/lib/list_menu_helpers.luau against a fake game list menu: the natives
// it calls are mocks that log what the game would be asked to do.
struct MockListMenu {
    std::map<uint32_t, std::string> names;   // label hash -> name, for the call log
    std::vector<uint32_t> game_labels;       // labels the fake game has
    std::map<uint32_t, std::string> words;   // words set with VISE::_SET_TEXT_LABEL
    std::map<uint64_t, uint32_t> texts;      // localized text -> its label
    uint64_t next_text = 0x1000u;
    std::vector<std::string> calls;          // list and label calls, in order
    uint32_t pressed = 0;                    // the input action held down this tick
    bool down_frame_seen = true;             // false: it went down on a frame between script
                                             // ticks, so IS_CONTROL_JUST_PRESSED misses it
    int32_t command = 0;                     // what the driver script does this tick
    bool labels_offered = true;              // false: the text label natives raise

    std::string name_of(uint32_t label) const
    {
        const auto it = names.find(label);
        if (it != names.end())
            return it->second;
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%08X", static_cast<unsigned>(label));
        return hex;
    }

    bool has(uint32_t label) const
    {
        return std::find(game_labels.begin(), game_labels.end(), label) != game_labels.end();
    }
};

MockListMenu& list_mock(void* user) noexcept
{
    return *static_cast<MockListMenu*>(user);
}

vise_status_t mock_list_set_label(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    if (!st.labels_offered)
        return VISE_ERR_NOT_SUPPORTED;
    const auto label = static_cast<uint32_t>(ctx.arg_u64(0u));
    const auto* text = static_cast<const char*>(ctx.arg_ptr(1u));
    if (text == nullptr)
        return VISE_ERR_INVALID_ARG;
    if (!st.has(label)) {
        st.calls.push_back("set " + st.name_of(label) + " missing");
        ctx.set_return_u64(0u);
        return VISE_OK;
    }
    st.words[label] = text;
    st.calls.push_back("set " + st.name_of(label) + " = " + text);
    ctx.set_return_u64(1u);
    return VISE_OK;
}

vise_status_t mock_list_clear_label(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    if (!st.labels_offered)
        return VISE_ERR_NOT_SUPPORTED;
    const auto label = static_cast<uint32_t>(ctx.arg_u64(0u));
    const bool had = st.words.erase(label) != 0u;
    st.calls.push_back("clear " + st.name_of(label));
    ctx.set_return_u64(had ? 1u : 0u);
    return VISE_OK;
}

vise_status_t mock_list_clear_items(void* user, vise::core::NativeCallContext&) noexcept
{
    list_mock(user).calls.push_back("items cleared");
    return VISE_OK;
}

vise_status_t mock_list_create_text(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    if (ctx.arg_i32(0u) != 0 || ctx.arg_u64(2u) != 0u)
        st.calls.push_back("create text with unexpected arguments");
    const uint64_t text = st.next_text++;
    st.texts[text] = static_cast<uint32_t>(ctx.arg_u64(1u));
    ctx.set_return_u64(text);
    return VISE_OK;
}

vise_status_t mock_list_insert(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    const auto text = st.texts.find(ctx.arg_u64(0u));
    if (text == st.texts.end()) {
        st.calls.push_back("row from an unknown text");
        return VISE_OK;
    }
    const uint64_t enabled = ctx.arg_u64(2u);
    if (ctx.arg_u64(1u) != 1u || enabled > 1u || ctx.arg_u64(3u) != 1u || ctx.arg_i32(4u) != -1)
        st.calls.push_back("row with unexpected arguments");
    // The row shows the label's words as they are now; "(grey)" when inserted
    // greyed (the third argument false).
    const auto words = st.words.find(text->second);
    st.calls.push_back("row " + (words != st.words.end() ? words->second : st.name_of(text->second)) +
                       (enabled == 0u ? " (grey)" : ""));
    return VISE_OK;
}

vise_status_t mock_list_item_state(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    const uint64_t enabled = ctx.arg_u64(0u);
    if (enabled > 1u)
        st.calls.push_back("state with unexpected arguments");
    st.calls.push_back("state " + std::to_string(ctx.arg_i32(1u)) + (enabled != 0u ? " on" : " off"));
    return VISE_OK;
}

vise_status_t mock_list_highlight(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    list_mock(user).calls.push_back("highlight " + std::to_string(ctx.arg_i32(0u)));
    return VISE_OK;
}

vise_status_t mock_list_open(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    const uint64_t xy = ctx.arg_u64(0u);
    const float x = std::bit_cast<float>(static_cast<uint32_t>(xy & 0xFFFFFFFFu));
    const float y = std::bit_cast<float>(static_cast<uint32_t>(xy >> 32u));
    const float z = std::bit_cast<float>(static_cast<uint32_t>(ctx.arg_u64(1u) & 0xFFFFFFFFu));
    if (ctx.arg_f32(2u) != 0.0f || ctx.arg_i32(3u) != 0)
        st.calls.push_back("open with unexpected arguments");
    char line[96];
    std::snprintf(line, sizeof(line), "open %g %g %g", static_cast<double>(x), static_cast<double>(y),
                  static_cast<double>(z));
    st.calls.emplace_back(line);
    return VISE_OK;
}

vise_status_t mock_list_close(void* user, vise::core::NativeCallContext&) noexcept
{
    list_mock(user).calls.push_back("close");
    return VISE_OK;
}

vise_status_t mock_list_pressed(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    const auto& st = list_mock(user);
    const bool down = ctx.arg_i32(0u) == 0 && st.pressed != 0u &&
                      static_cast<uint32_t>(ctx.arg_u64(1u)) == st.pressed;
    ctx.set_return_u64(down ? 1u : 0u);
    return VISE_OK;
}

vise_status_t mock_list_just_pressed(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    const auto& st = list_mock(user);
    const bool pressed = ctx.arg_i32(0u) == 0 && st.pressed != 0u && st.down_frame_seen &&
                         static_cast<uint32_t>(ctx.arg_u64(1u)) == st.pressed;
    ctx.set_return_u64(pressed ? 1u : 0u);
    return VISE_OK;
}

vise_status_t mock_list_command(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& st = list_mock(user);
    ctx.set_return_i32(st.command);
    st.command = 0;
    return VISE_OK;
}

// Each tick: run the command the test gave (TEST::_LIST_COMMAND), then
// ListMenu.update(), logging what both report.
constexpr std::string_view list_driver_src = R"luau(
local ListMenu = require("list_menu_helpers")
local OPEN_LABEL = vise.joaat("INTERACT_OPEN")
local ROWS = { "Alpha", "Beta", OPEN_LABEL }

local function try(rows, options)
    local ok, why = ListMenu.open(rows, options)
    if ok then
        vise.log("OPEN ok")
    else
        vise.log("OPEN fail: " .. tostring(why))
    end
end

local function set(row, on)
    local ok, why = ListMenu.set_enabled(row, on)
    if ok then
        vise.log("SET ok")
    else
        vise.log("SET fail: " .. tostring(why))
    end
end

local commands = {
    [1] = function() try(ROWS) end,
    [2] = function() try(ROWS, { highlight = ListMenu.highlighted(), stay_open = true }) end,
    [3] = function() try({ OPEN_LABEL }, { x = 1, y = 2, z = 3 }) end,
    [4] = function()
        local rows = {}
        for i = 1, 13 do
            rows[i] = OPEN_LABEL
        end
        try(rows)
    end,
    [5] = function() try({ "" }) end,
    [6] = function() try({ "two\nlines" }) end,
    [7] = function() try({ "Alpha" }, { highlight = 2 }) end,
    [8] = function()
        local pool = ListMenu.LABEL_POOL
        ListMenu.LABEL_POOL = { "INTERACT_DEFUSE" }
        try({ "Alpha", "Beta" })
        ListMenu.LABEL_POOL = pool
    end,
    [9] = function()
        ListMenu.close()
        vise.log("CLOSED")
    end,
    [10] = function() try({ vise.joaat("INTERACT_DEFUSE"), "Alpha" }) end,
    [11] = function()
        try({ "Alpha", { text = "Beta", enabled = false }, { text = OPEN_LABEL, enabled = false } })
    end,
    [12] = function() set(2, true) end,
    [13] = function() set(1, false) end,
    [14] = function() set(4, true) end,
    [15] = function()
        vise.log(string.format("ENABLED %s %s %s %s", tostring(ListMenu.is_enabled(1)),
            tostring(ListMenu.is_enabled(2)), tostring(ListMenu.is_enabled(3)), tostring(ListMenu.is_enabled(4))))
    end,
    [16] = function() try({ { text = "Alpha", enabled = "no" } }) end,
    [17] = function() try({ { enabled = false } }) end,
}

vise.on_tick(function()
    local run = commands[vise.native.call("TEST::_LIST_COMMAND", "->i32")]
    if run then
        run()
    end
    local event, row = ListMenu.update()
    if event then
        vise.log("EVENT " .. event .. " " .. tostring(row))
    end
end)
vise.log("DRIVER loaded")
)luau";

// One tick with `pressed` held down (0: nothing). `down_frame_seen` false: the
// button went down on a frame between script ticks, or was already down.
bool list_tick(Host& host, MockListMenu& st, uint32_t pressed = 0u, int32_t command = 0,
               bool down_frame_seen = true)
{
    st.pressed = pressed;
    st.command = command;
    st.down_frame_seen = down_frame_seen;
    const bool ok = host.core.dispatch(1.0 / 60.0) == VISE_OK;
    st.pressed = 0u;
    st.down_frame_seen = true;
    return ok && host.logs.tick_failures == 0u && host.logs.reload_failures == 0u;
}

// True when the calls since the last check are exactly `want`; clears them.
bool list_calls_are(MockListMenu& st, const char* step, std::initializer_list<std::string_view> want)
{
    const bool same = std::equal(st.calls.begin(), st.calls.end(), want.begin(), want.end());
    if (!same) {
        std::fprintf(stderr, "%s: list menu calls differ\n  got:\n", step);
        for (const auto& call : st.calls)
            std::fprintf(stderr, "    %s\n", call.c_str());
        std::fprintf(stderr, "  want:\n");
        for (const auto& call : want)
            std::fprintf(stderr, "    %.*s\n", static_cast<int>(call.size()), call.data());
    }
    st.calls.clear();
    return same;
}

// True when `ticks` ticks pass with no list or label calls.
bool list_quiet_ticks(Host& host, MockListMenu& st, int ticks)
{
    for (int i = 0; i < ticks; ++i) {
        if (!list_tick(host, st) || !st.calls.empty()) {
            std::fprintf(stderr, "quiet tick %d of %d: %zu call(s)\n", i + 1, ticks, st.calls.size());
            return false;
        }
    }
    return true;
}

bool list_logged(const Host& host, std::string_view line)
{
    return std::find(host.logs.infos.begin(), host.logs.infos.end(), line) != host.logs.infos.end();
}

bool list_menu_helpers_tests()
{
    const auto examples_dir = std::filesystem::path(luau_examples_dir);
    std::string module_src;
    std::string example_src;
    CHECK(read_file_text(examples_dir.parent_path() / "lib" / "list_menu_helpers.luau", module_src));
    CHECK(read_file_text(examples_dir / "list_menu.luau", example_src));

    // ListMenu.LABEL_POOL, in order. The fake game lacks INTERACT_THREATEN, so
    // the module must skip it.
    constexpr std::array<std::string_view, 12> pool{
        "INTERACT_DEFUSE", "INTERACT_THREATEN", "INTERACT_INTIMIDATE", "INTERACT_LOOT",
        "INTERACT_ROB", "INTERACT_INSPECT", "INTERACT_SEARCH", "INTERACT_SELL",
        "INTERACT_GIVE", "INTERACT_HELP", "INTERACT_BUY", "INTERACT_DRINK",
    };
    MockListMenu st;
    for (const auto name : pool) {
        const uint32_t label = vise::core::joaat(name);
        st.names[label] = std::string(name);
        if (name != "INTERACT_THREATEN")
            st.game_labels.push_back(label);
    }
    const uint32_t open_label = vise::core::joaat("INTERACT_OPEN");
    st.names[open_label] = "INTERACT_OPEN";
    st.game_labels.push_back(open_label);
    const uint32_t up = vise::core::joaat("INPUT_GAME_MENU_UP");
    const uint32_t down = vise::core::joaat("INPUT_GAME_MENU_DOWN");
    const uint32_t accept = vise::core::joaat("INPUT_GAME_MENU_ACCEPT");
    const uint32_t cancel = vise::core::joaat("INPUT_GAME_MENU_CANCEL");

    vise::core::NativeRegistry reg;
    // VISE::_SET_TEXT_LABEL / _CLEAR_TEXT_LABEL ("VISETXL1" / "VISETXL0").
    CHECK(reg.register_native(0x5649534554584C31ULL, mock_list_set_label, &st, "VISE::_SET_TEXT_LABEL") == VISE_OK);
    CHECK(reg.register_native(0x5649534554584C30ULL, mock_list_clear_label, &st, "VISE::_CLEAR_TEXT_LABEL") == VISE_OK);
    CHECK(reg.register_native(0x868B9264EC2C9BAAULL, mock_list_clear_items, &st, "TASK::_TASK_CLEAR_LIST_MENU_ITEMS") == VISE_OK);
    CHECK(reg.register_native(0x2383CE86E9D52467ULL, mock_list_create_text, &st, "HUD::_CREATE_LOCALIZED_TEXT") == VISE_OK);
    CHECK(reg.register_native(0x3D12B03B73A11760ULL, mock_list_insert, &st, "HUD::_INSERT_LIST_MENU_ITEM") == VISE_OK);
    CHECK(reg.register_native(0x2C6E0E183E98C78FULL, mock_list_highlight, &st, "HUD::_SET_ENTITY_LIST_MENU_HIGHLIGHT") == VISE_OK);
    CHECK(reg.register_native(0x99E3B31A96BBCDB7ULL, mock_list_open, &st, "HUD::_OPEN_LIST_MENU_AT_COORDS") == VISE_OK);
    CHECK(reg.register_native(0x147BAA06E0592E15ULL, mock_list_close, &st, "HUD::_CLOSE_LIST_MENU") == VISE_OK);
    CHECK(reg.register_native(0x9D63480FCE794239ULL, mock_list_item_state, &st, "HUD::_UPDATE_LIST_MENU_ITEM_STATE") == VISE_OK);
    CHECK(reg.register_native(0xE224B6D0A7FBE8EFULL, mock_list_just_pressed, &st, "PAD::IS_CONTROL_JUST_PRESSED") == VISE_OK);
    CHECK(reg.register_native(0x6A8DA5B50C5DE432ULL, mock_list_pressed, &st, "PAD::IS_CONTROL_PRESSED") == VISE_OK);
    CHECK(reg.register_native(0x5445535400000001ULL, mock_list_command, &st, "TEST::_LIST_COMMAND") == VISE_OK);

    TempDir dir("list-menu");
    CHECK(!dir.path.empty());
    std::error_code ec;
    CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);
    CHECK(dir.write("lib/list_menu_helpers.luau", module_src));
    CHECK(dir.write("list_driver.luau", list_driver_src));

    {
        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);

        // Words a reload left on a pool label go back on the first update. (The
        // watcher loads a script after two scans 0.25 s apart that agree.)
        st.words[vise::core::joaat("INTERACT_DEFUSE")] = "left over";
        for (int i = 0; i < 4 && st.calls.empty(); ++i)
            CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(list_logged(host, "DRIVER loaded"));
        CHECK(st.words.empty());
        CHECK(st.calls.size() == pool.size());
        for (std::size_t i = 0; i < pool.size(); ++i)
            CHECK(st.calls[i] == "clear " + std::string(pool[i]));
        st.calls.clear();
        CHECK(list_quiet_ticks(host, st, 2));

        // Open: one lent label per row of words (INTERACT_THREATEN is missing,
        // so Beta gets the next one), the game label row as it is, the
        // highlight, then the plain list at 0, 0, 0.
        CHECK(list_tick(host, st, 0u, 1));
        CHECK(list_logged(host, "OPEN ok"));
        CHECK(list_calls_are(st, "open", {
            "set INTERACT_DEFUSE = Alpha", "set INTERACT_THREATEN missing", "set INTERACT_INTIMIDATE = Beta",
            "items cleared", "row Alpha", "row Beta", "row INTERACT_OPEN", "highlight 0", "open 0 0 0"}));
        // The highlight is set again 5 ticks in (counting the open's tick).
        CHECK(list_quiet_ticks(host, st, 3));
        CHECK(list_tick(host, st));
        CHECK(list_calls_are(st, "after open", {"highlight 0"}));

        // Presses are followed, wrapping at both ends, and never answered with
        // a highlight on the same tick: down, down, down (wraps to row 1), up
        // (wraps to row 3), letting go between two presses of one button. The
        // highlight is set 15 ticks after the last press.
        CHECK(list_tick(host, st, down));
        CHECK(list_tick(host, st));
        CHECK(list_tick(host, st, down));
        CHECK(list_tick(host, st));
        CHECK(list_tick(host, st, down));
        CHECK(list_tick(host, st, up));
        CHECK(st.calls.empty());
        CHECK(list_quiet_ticks(host, st, 13));
        CHECK(list_tick(host, st));
        CHECK(list_calls_are(st, "after presses", {"highlight 2"}));

        // A picks row 3 and closes the list; the lent labels go back.
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT picked 3"));
        CHECK(list_calls_are(st, "pick", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));
        CHECK(st.words.empty());
        CHECK(list_quiet_ticks(host, st, 2));
        host.logs.infos.clear();

        // stay_open, opened on the row picked last: A reports the pick and
        // keeps the list, the highlight is set 10 ticks later, B closes it.
        CHECK(list_tick(host, st, 0u, 2));
        CHECK(list_calls_are(st, "open stay_open", {
            "set INTERACT_DEFUSE = Alpha", "set INTERACT_THREATEN missing", "set INTERACT_INTIMIDATE = Beta",
            "items cleared", "row Alpha", "row Beta", "row INTERACT_OPEN", "highlight 2", "open 0 0 0"}));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT picked 3"));
        CHECK(list_quiet_ticks(host, st, 8));
        CHECK(list_tick(host, st));
        CHECK(list_calls_are(st, "after a pick that stays open", {"highlight 2"}));
        CHECK(list_tick(host, st, cancel));
        CHECK(list_logged(host, "EVENT back 3"));
        CHECK(list_calls_are(st, "back", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));

        // Game labels need no lent label; x, y, z pin the list.
        CHECK(list_tick(host, st, 0u, 3));
        CHECK(list_calls_are(st, "pinned", {"items cleared", "row INTERACT_OPEN", "highlight 0", "open 1 2 3"}));
        // Opening again closes the open list first.
        CHECK(list_tick(host, st, 0u, 1));
        CHECK(list_calls_are(st, "open again", {
            "close", "set INTERACT_DEFUSE = Alpha", "set INTERACT_THREATEN missing",
            "set INTERACT_INTIMIDATE = Beta", "items cleared", "row Alpha", "row Beta", "row INTERACT_OPEN",
            "highlight 0", "open 0 0 0"}));
        CHECK(list_tick(host, st, 0u, 9));
        CHECK(list_logged(host, "CLOSED"));
        CHECK(list_calls_are(st, "close", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));
        // A pool label shown as a game label row is not lent to another row.
        CHECK(list_tick(host, st, 0u, 10));
        CHECK(list_calls_are(st, "pool label as a row", {
            "set INTERACT_THREATEN missing", "set INTERACT_INTIMIDATE = Alpha", "items cleared",
            "row INTERACT_DEFUSE", "row Alpha", "highlight 0", "open 0 0 0"}));
        CHECK(list_tick(host, st, 0u, 9));
        CHECK(list_calls_are(st, "close 2", {"close", "clear INTERACT_INTIMIDATE"}));
        CHECK(list_quiet_ticks(host, st, 2));

        // Greyed rows go in greyed. The highlight still stops on one, and A on
        // it is "blocked": no pick, no close, the highlight set 10 ticks later.
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 11));
        CHECK(list_logged(host, "OPEN ok"));
        CHECK(list_calls_are(st, "open with greyed rows", {
            "set INTERACT_DEFUSE = Alpha", "set INTERACT_THREATEN missing", "set INTERACT_INTIMIDATE = Beta",
            "items cleared", "row Alpha", "row Beta (grey)", "row INTERACT_OPEN (grey)", "highlight 0",
            "open 0 0 0"}));
        CHECK(list_quiet_ticks(host, st, 3));
        CHECK(list_tick(host, st));
        CHECK(list_calls_are(st, "after open with greyed rows", {"highlight 0"}));
        CHECK(list_tick(host, st, 0u, 15));
        CHECK(list_logged(host, "ENABLED true false false false"));
        CHECK(list_tick(host, st, down));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT blocked 2"));
        CHECK(!list_logged(host, "EVENT picked 2"));
        CHECK(st.calls.empty());
        CHECK(list_quiet_ticks(host, st, 8));
        CHECK(list_tick(host, st));
        CHECK(list_calls_are(st, "after a blocked A", {"highlight 1"}));
        // set_enabled un-greys row 2 of the open list; A on it is a pick then.
        CHECK(list_tick(host, st, 0u, 12));
        CHECK(list_logged(host, "SET ok"));
        CHECK(list_calls_are(st, "un-grey row 2", {"state 1 on"}));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT picked 2"));
        CHECK(list_calls_are(st, "pick after un-grey", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));
        // Closed: set_enabled is refused; is_enabled keeps the last list's.
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 12));
        CHECK(list_logged(host, "SET fail: the list is not open"));
        CHECK(list_tick(host, st, 0u, 15));
        CHECK(list_logged(host, "ENABLED true true false false"));
        CHECK(st.calls.empty());
        // Opening again starts from the rows given; set_enabled greys row 1
        // and refuses a row the list does not have.
        CHECK(list_tick(host, st, 0u, 11));
        CHECK(list_calls_are(st, "open with greyed rows again", {
            "set INTERACT_DEFUSE = Alpha", "set INTERACT_THREATEN missing", "set INTERACT_INTIMIDATE = Beta",
            "items cleared", "row Alpha", "row Beta (grey)", "row INTERACT_OPEN (grey)", "highlight 0",
            "open 0 0 0"}));
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 13));
        CHECK(list_logged(host, "SET ok"));
        CHECK(list_calls_are(st, "grey row 1", {"state 0 off"}));
        CHECK(list_tick(host, st, 0u, 14));
        CHECK(list_logged(host, "SET fail: row 4 is not one of the rows"));
        CHECK(st.calls.empty());
        CHECK(list_tick(host, st, 0u, 15));
        CHECK(list_logged(host, "ENABLED false false false false"));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT blocked 1"));
        CHECK(st.calls.empty());
        CHECK(list_tick(host, st, cancel));
        CHECK(list_logged(host, "EVENT back 1"));
        CHECK(list_calls_are(st, "back from greyed rows", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));
        CHECK(list_quiet_ticks(host, st, 2));

        // Refused before any call: too many rows, empty words, a control
        // character, a highlight that is not a row, an enabled that is not a
        // boolean, a row table without text.
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 4));
        CHECK(list_tick(host, st, 0u, 5));
        CHECK(list_tick(host, st, 0u, 6));
        CHECK(list_tick(host, st, 0u, 7));
        CHECK(list_tick(host, st, 0u, 16));
        CHECK(list_tick(host, st, 0u, 17));
        CHECK(st.calls.empty());
        CHECK(list_logged(host, "OPEN fail: 13 rows; at most 12"));
        CHECK(list_logged(host, "OPEN fail: row 1: words are empty"));
        CHECK(list_logged(host, "OPEN fail: row 1: words have a control character"));
        CHECK(list_logged(host, "OPEN fail: highlight is not one of the rows"));
        CHECK(list_logged(host, "OPEN fail: row 1: enabled is not true or false"));
        CHECK(list_logged(host, "OPEN fail: row 1 is neither words nor a label"));
        // Out of labels: nothing is left lent and the list is emptied.
        CHECK(list_tick(host, st, 0u, 8));
        CHECK(list_logged(host, "OPEN fail: no label left in ListMenu.LABEL_POOL for row 2"));
        CHECK(list_calls_are(st, "out of labels", {
            "set INTERACT_DEFUSE = Alpha", "items cleared", "clear INTERACT_DEFUSE"}));
        CHECK(st.words.empty());

        // Without text labels: words can't be shown, game labels still can.
        st.labels_offered = false;
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 1));
        CHECK(list_calls_are(st, "no text labels", {"items cleared"}));
        CHECK(host.logs.infos.size() == 1u);
        CHECK(host.logs.infos[0].starts_with("OPEN fail: this VISE can't set text labels: "));
        CHECK(list_tick(host, st, 0u, 3));
        CHECK(list_logged(host, "OPEN ok"));
        CHECK(list_calls_are(st, "game labels only", {"items cleared", "row INTERACT_OPEN", "highlight 0", "open 1 2 3"}));
        CHECK(list_tick(host, st, cancel));
        CHECK(list_logged(host, "EVENT back 1"));
        CHECK(list_calls_are(st, "back without labels", {"close"}));

        // A press is a button down on this tick and up on the last. A tap whose
        // down frame fell between two script ticks is one, though
        // IS_CONTROL_JUST_PRESSED never reports it.
        CHECK(list_tick(host, st, 0u, 3));
        CHECK(list_calls_are(st, "open for a late tap", {"items cleared", "row INTERACT_OPEN", "highlight 0", "open 1 2 3"}));
        host.logs.infos.clear();
        CHECK(list_tick(host, st, accept, 0, false));
        CHECK(list_logged(host, "EVENT picked 1"));
        CHECK(list_calls_are(st, "late tap", {"close"}));

        // The A that opened the list is still down when it opens: no pick on
        // that tick or while it stays held. A new press after letting go is one.
        host.logs.infos.clear();
        CHECK(list_tick(host, st, accept, 3));
        CHECK(list_logged(host, "OPEN ok"));
        CHECK(list_calls_are(st, "open with A down", {"items cleared", "row INTERACT_OPEN", "highlight 0", "open 1 2 3"}));
        CHECK(list_tick(host, st, accept, 0, false));
        CHECK(list_tick(host, st, accept, 0, false));
        CHECK(host.logs.infos.size() == 1u);
        CHECK(list_tick(host, st));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT picked 1"));
        CHECK(list_calls_are(st, "A after letting go", {"close"}));

        // A button held down over several ticks is one press.
        st.labels_offered = true;
        host.logs.infos.clear();
        CHECK(list_tick(host, st, 0u, 1));
        CHECK(list_logged(host, "OPEN ok"));
        st.calls.clear();
        CHECK(list_tick(host, st, down));
        CHECK(list_tick(host, st, down, 0, false));
        CHECK(list_tick(host, st, down, 0, false));
        CHECK(list_tick(host, st));
        CHECK(list_tick(host, st, accept));
        CHECK(list_logged(host, "EVENT picked 2"));
        st.calls.clear();
        CHECK(host.logs.tick_failures == 0u && host.logs.reload_failures == 0u);
        // Reload with an open menu. The replacement does not import the helper
        // and cannot clean up the old VM's labels or release gameplay input.
        CHECK(list_tick(host, st, 0u, 1));
        CHECK(st.words.size() == 2u);
        st.calls.clear();
        CHECK(dir.write("list_driver.luau", "vise.log('replaced')"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(st.words.size() == 2u);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(list_logged(host, "replaced"));
        CHECK(list_calls_are(st, "reload", {"close", "clear INTERACT_DEFUSE", "clear INTERACT_INTIMIDATE"}));
        CHECK(st.words.empty() && host.logs.unload_failures == 0u);
        host.plugin.stop();
    }

    // The example loads and ticks, with natives and without.
    TempDir example_dir("list-menu-example");
    CHECK(!example_dir.path.empty());
    CHECK(std::filesystem::create_directories(example_dir.path / "lib", ec) && !ec);
    CHECK(example_dir.write("lib/list_menu_helpers.luau", module_src));
    CHECK(example_dir.write("list_menu.luau", example_src));
    {
        st.labels_offered = true;
        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.watch(example_dir.path) == VISE_OK);
        for (int i = 0; i < 4; ++i)
            CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(list_logged(host, "list_menu: loaded; Numpad+ = a list that closes on a pick, Numpad- = one that stays open, "
                                "Numpad* = grey a row"));
        CHECK(host.logs.tick_failures == 0u && host.logs.reload_failures == 0u);
        host.plugin.stop();
    }
    {
        Host host;
        CHECK(host.start());
        CHECK(host.watch(example_dir.path) == VISE_OK);
        for (int i = 0; i < 3; ++i)
            CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(list_logged(host, "list_menu: natives are not available here (offline host); nothing to do"));
        CHECK(host.logs.tick_failures == 0u && host.logs.reload_failures == 0u);
        host.plugin.stop();
    }

    return true;
}

bool directory_watch_unit_tests()
{
    // 1. Clamping of max_scripts and max_source_bytes.
    {
        TempDir dir("unit-dw-clamp");
        CHECK(!dir.path.empty());
        vise::luau::DirectoryWatch low(dir.path, 0u, 1u);
        CHECK(low.max_scripts() == vise::luau::min_max_scripts);
        CHECK(low.max_source_bytes() == vise::luau::min_max_source_bytes);

        vise::luau::DirectoryWatch high(dir.path, 9999u, 999999999u);
        CHECK(high.max_scripts() == vise::luau::upper_max_scripts);
        CHECK(high.max_source_bytes() == vise::luau::upper_max_source_bytes);
    }

    // 2. Two-poll debounce, oversized script skipping, and trailing-slash directory handling.
    {
        TempDir dir("unit-dw-poll");
        CHECK(!dir.path.empty());
        CHECK(dir.write("ok.luau", "return 1\n"));
        CHECK(dir.write("ignored.txt", "not luau\n"));
        CHECK(dir.write("too_big.luau", std::string(vise::luau::min_max_source_bytes + 16u, 'x')));

        vise::luau::DirectoryWatch watch(dir.path / "", 4u, vise::luau::min_max_source_bytes);
        CHECK(watch.poll(0.25) == nullptr);
        CHECK(!watch.unavailable());
        const auto* snapshot = watch.poll(0.25);
        CHECK(snapshot != nullptr);
        CHECK(snapshot->size() == 1u);
        CHECK(snapshot->contains(u8"ok.luau"));
        CHECK(watch.oversized().size() == 1u);
        CHECK(watch.oversized().contains(u8"too_big.luau"));
        CHECK(watch.poll(0.25) == nullptr);

        // Content changes must be detected even when metadata is identical.
        const auto modified = std::filesystem::last_write_time(dir.path / "ok.luau");
        CHECK(dir.write("ok.luau", "return 2\n"));
        std::filesystem::last_write_time(dir.path / "ok.luau", modified);
        CHECK(watch.poll(0.25, true) == nullptr);
        snapshot = watch.poll(0.25, true);
        CHECK(snapshot && snapshot->at(u8"ok.luau") == "return 2\n");
        CHECK(watch.poll(0.25, true) == snapshot);
        CHECK(watch.poll(0.25) == nullptr);

        // Still oversized at another size: the same snapshot, nothing new to report.
        CHECK(dir.write("too_big.luau", std::string(vise::luau::min_max_source_bytes + 64u, 'y')));
        CHECK(watch.poll(0.25) == nullptr);
        CHECK(watch.poll(0.25) == nullptr);

        // Back under the limit: a new snapshot with the file as a source and nothing oversized.
        CHECK(dir.write("too_big.luau", "return 2\n"));
        CHECK(watch.poll(0.25) == nullptr);
        snapshot = watch.poll(0.25);
        CHECK(snapshot != nullptr);
        CHECK(snapshot->size() == 2u);
        CHECK(watch.oversized().empty());
    }

    // 3. Symlinked watch directory must be rejected even with a trailing separator.
    {
        TempDir dir("unit-dw-symlink");
        CHECK(!dir.path.empty());
        CHECK(dir.write("hello.luau", "return true\n"));

        const auto sym_dir = dir.path.parent_path() / (dir.path.filename().string() + "-sym");
        std::error_code ec;
        std::filesystem::create_directory_symlink(dir.path, sym_dir, ec);
        if (!ec) {
            vise::luau::DirectoryWatch watch(sym_dir / "");
            CHECK(watch.poll(0.25) == nullptr);
            CHECK(watch.unavailable());
            std::error_code rm_ec;
            std::filesystem::remove(sym_dir, rm_ec);
        }
    }

    // 4. Storage trailing-slash bridge_dir_override, symlink rejection, and load() error handling.
    {
        TempDir dir("unit-storage-hardening");
        CHECK(!dir.path.empty());

        const auto bridge_dir = dir.path / "bridge";
        const auto bridge_with_slash = bridge_dir / "";
        CHECK(vise::luau::write_menu_bridge_json("{\"ok\":true}", bridge_with_slash));

        {
            std::ofstream cmd(bridge_dir / "custom_menu_cmd.json", std::ios::binary | std::ios::trunc);
            cmd << "{\"action\":\"ping\"}";
        }
        const auto cmd_text = vise::luau::read_menu_bridge_cmd_json(bridge_with_slash);
        CHECK(cmd_text.has_value());
        CHECK(*cmd_text == "{\"action\":\"ping\"}");

        // Symlinked directories with trailing slashes must be rejected by storage & menu bridge.
        const auto sym_dir = dir.path.parent_path() / (dir.path.filename().string() + "-sym");
        std::error_code ec;
        std::filesystem::create_directory_symlink(dir.path, sym_dir, ec);
        if (!ec) {
            CHECK(!vise::luau::resolve_storage_path(sym_dir, "demo").has_value());
            CHECK(!vise::luau::resolve_storage_path(sym_dir / "", "demo").has_value());
            CHECK(!vise::luau::write_menu_bridge_json("{\"x\":1}", sym_dir / ""));
            CHECK(!vise::luau::read_menu_bridge_cmd_json(sym_dir / "").has_value());
            std::error_code rm_ec;
            std::filesystem::remove(sym_dir, rm_ec);
        }

#if !defined(_WIN32)
        // Non-ENOENT stat failure (EACCES) must fail load() instead of succeeding as empty.
        if (::geteuid() != 0) {
            const auto locked_dir = dir.path / "locked";
            CHECK(std::filesystem::create_directory(locked_dir, ec) && !ec);
            const auto locked_file = locked_dir / "state.json";
            {
                std::ofstream out(locked_file, std::ios::binary | std::ios::trunc);
                out << "{\"k\":1}";
            }
            std::filesystem::permissions(locked_dir, std::filesystem::perms::none,
                                         std::filesystem::perm_options::replace, ec);
            if (!ec) {
                vise::luau::ScriptStorage locked_store(locked_file);
                const bool loaded = locked_store.load();
                std::error_code restore_ec;
                std::filesystem::permissions(locked_dir, std::filesystem::perms::owner_all,
                                             std::filesystem::perm_options::replace, restore_ec);
                CHECK(!loaded);
            }
        }

        // ScriptStorage::clear() must reject dangling symlinks instead of silently succeeding.
        {
            const auto dangling = dir.path / "dangling_state.json";
            std::error_code sym_ec;
            std::filesystem::create_symlink(dir.path / "does_not_exist.json", dangling, sym_ec);
            if (!sym_ec) {
                vise::luau::ScriptStorage dangling_store(dangling);
                CHECK(!dangling_store.clear());
                std::filesystem::remove(dangling, sym_ec);
            }
        }

        // Pre-planted symlinks at temp paths must never be followed or overwrite their targets.
        {
            const auto victim = dir.path / "victim.txt";
            {
                std::ofstream out(victim, std::ios::binary | std::ios::trunc);
                out << "KEEP_INTACT";
            }
            const auto planted_tmp = bridge_dir / "custom_menu.json.tmp.0";
            std::error_code sym_ec;
            std::filesystem::create_symlink(victim, planted_tmp, sym_ec);
            if (!sym_ec) {
                CHECK(vise::luau::write_menu_bridge_json("{\"menus\":[]}", bridge_dir));
                std::string victim_after;
                CHECK(read_file_text(victim, victim_after));
                CHECK(victim_after == "KEEP_INTACT");
                std::filesystem::remove(planted_tmp, sym_ec);
            }
        }

        // Unreadable .data directory must cause resolve_storage_path() to fail (not ignore EACCES).
        if (::geteuid() != 0) {
            const auto locked_root = dir.path / "locked_scripts";
            const auto locked_data = locked_root / ".data";
            CHECK(std::filesystem::create_directories(locked_data, ec) && !ec);
            std::filesystem::permissions(locked_data, std::filesystem::perms::none,
                                         std::filesystem::perm_options::replace, ec);
            if (!ec) {
                const auto resolved = vise::luau::resolve_storage_path(locked_root, "demo");
                std::error_code restore_ec;
                std::filesystem::permissions(locked_data, std::filesystem::perms::owner_all,
                                             std::filesystem::perm_options::replace, restore_ec);
                CHECK(!resolved.has_value());
            }
        }
#endif

        // serialize_json() must clear `out` on failure instead of leaving truncated invalid JSON.
        {
            std::string out = "preexisting";
            vise::luau::DataObject obj;
            obj.emplace("key", vise::luau::DataValue(std::string("value_too_long")));
            CHECK(!vise::luau::serialize_json(vise::luau::DataValue(obj), out, 6u));
            CHECK(out.empty());
        }

        // load_luau_limits_for_scripts_dir() must reject symlinked and oversized vise.ini files.
        {
            const auto cfg_root = dir.path / "cfg_hardening";
            const auto cfg_scripts = cfg_root / "scripts";
            CHECK(std::filesystem::create_directories(cfg_scripts, ec) && !ec);

            const auto real_ini = dir.path / "real_vise.ini";
            {
                std::ofstream out(real_ini, std::ios::binary | std::ios::trunc);
                out << "[luau]\nmax_scripts = 32\n";
            }
            const auto sym_ini = cfg_root / "vise.ini";
            std::error_code sym_ec;
            std::filesystem::create_symlink(real_ini, sym_ini, sym_ec);
            if (!sym_ec) {
                const auto limits = vise::luau::load_luau_limits_for_scripts_dir(cfg_scripts);
                CHECK(limits == vise::luau::LuauLimits{});
                std::filesystem::remove(sym_ini, sym_ec);
            }

            // Oversized vise.ini (> 256 KiB) must be ignored safely.
            {
                std::ofstream out(sym_ini, std::ios::binary | std::ios::trunc);
                out << "[luau]\nmax_scripts = 32\n# " << std::string(260u * 1024u, 'a') << "\n";
            }
            const auto oversized_limits =
                vise::luau::load_luau_limits_for_scripts_dir(cfg_scripts);
            CHECK(oversized_limits == vise::luau::LuauLimits{});
        }
    }

    return true;
}

// vise.on_unload: cleanup handlers that run when a script is replaced by a reload, removed from
// the watched folder, or released at plugin shutdown.
bool prompt_unload_test()
{
    TempDir dir("prompt-unload");
    CHECK(!dir.path.empty());
    CHECK(std::filesystem::create_directories(dir.path / "lib"));
    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    std::string source;
    CHECK(read_file_text(lib / "prompt_helpers.luau", source));
    CHECK(dir.write("lib/prompt_helpers.luau", source));
    CHECK(dir.write("prompt.luau", R"(
        local Prompt = require("prompt_helpers")
        local created = false
        vise.on_tick(function()
            if created then return end
            created = true
            assert(Prompt.at(1, 2, 3) == 41)
            assert(Prompt.at(1, 2, 3) == 42)
            assert(Prompt.remove(41))
        end)
    )"));

    vise::core::NativeRegistry reg;
    uint64_t next_id = 41u;
    std::vector<uint64_t> removed;
    auto create = [](void* user, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
        ctx.set_return_u64((*static_cast<uint64_t*>(user))++);
        return VISE_OK;
    };
    auto ok = [](void*, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
        ctx.set_return_u64(1u);
        return VISE_OK;
    };
    auto remove = [](void* user, vise::core::NativeCallContext& ctx) noexcept -> vise_status_t {
        static_cast<std::vector<uint64_t>*>(user)->push_back(ctx.arg_u64(0u));
        return VISE_OK;
    };
    CHECK(reg.register_native(1u, create, &next_id, "PLAYER::_REGISTER_STANDALONE_INTERACTION") == VISE_OK);
    CHECK(reg.register_native(2u, ok, nullptr, "VISE::_SET_INTERACTION_PROMPT_TEXT") == VISE_OK);
    CHECK(reg.register_native(3u, ok, nullptr, "PLAYER::_GRANT_INTERACTION") == VISE_OK);
    CHECK(reg.register_native(4u, ok, nullptr, "PLAYER::IS_PLAYER_CONTROL_ON") == VISE_OK);
    CHECK(reg.register_native(5u, remove, &removed, "PLAYER::_UNREGISTER_STANDALONE_INTERACTION") == VISE_OK);
    Host host;
    host.core.set_native_registry(&reg);
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);
    auto settle = [&] {
        return host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK;
    };
    CHECK(settle());
    CHECK(host.logs.tick_failures == 0 && removed.size() == 1u && removed.front() == 41u);
    CHECK(dir.write("prompt.luau", "error('bad edit')"));
    CHECK(settle());
    CHECK(host.logs.reload_failures == 1 && removed.size() == 1u);
    CHECK(std::filesystem::remove(dir.path / "prompt.luau"));
    CHECK(settle());
    CHECK(host.logs.unload_failures == 0 && removed.size() == 2u && removed.back() == 42u);
    host.plugin.stop();
    return true;
}

bool unload_handlers_tests()
{
    CHECK(prompt_unload_test());
    // Part 1: watched folder. Reload, rejected reload, removal and shutdown.
    {
        unsigned cleanup_calls = 0;
        auto mock_cleanup = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            ++(*static_cast<unsigned*>(u));
            return VISE_OK;
        };
        vise::core::NativeRegistry reg;
        CHECK(reg.register_native(0x3333333333333333ULL, mock_cleanup, &cleanup_calls,
                                  "TEST::CLEANUP") == VISE_OK);

        TempDir dir("unload-watch");
        CHECK(!dir.path.empty());
        CHECK(dir.write("a.luau", R"(
            assert(not pcall(function() vise.on_unload = nil end))
            assert(not pcall(vise.on_unload))
            assert(not pcall(vise.on_unload, "not a function"))

            vise.on_unload(function(reason)
                vise.log("a_v1 first:" .. reason)
            end)
            vise.on_unload(function(reason)
                vise.native.call("TEST::CLEANUP", "->")
                local heard = vise.events.emit("bye", "a_v1")
                vise.log("a_v1 second:" .. reason .. ":" .. tostring(heard))
            end)
        )"));
        CHECK(dir.write("b.luau", R"(
            vise.events.on("bye", function(who)
                vise.log("b heard bye from " .. who)
            end)
            vise.on_unload(function(reason)
                local ok, err = pcall(vise.native.call, "TEST::CLEANUP", "->")
                local unavailable = string.find(tostring(err), "unavailable", 1, true) ~= nil
                vise.log("b unload:" .. reason .. ":" .. tostring(ok) .. ":" .. tostring(unavailable))
            end)
        )"));

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.infos.empty());
        CHECK(cleanup_calls == 0u);

        // A good reload runs the old version's handlers, newest first, on the script tick (so
        // natives work), after the new version initialized and before its init logs appear.
        CHECK(dir.write("a.luau", R"(
            vise.log("a_v2 init")
            vise.on_unload(function(reason)
                vise.log("a_v2 unload:" .. reason)
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.unload_failures == 0 &&
              host.logs.event_failures == 0);
        CHECK(cleanup_calls == 1u);
        CHECK(host.logs.infos.size() == 4u);
        CHECK(host.logs.infos[0] == "b heard bye from a_v1");
        CHECK(host.logs.infos[1] == "a_v1 second:reload:1");
        CHECK(host.logs.infos[2] == "a_v1 first:reload");
        CHECK(host.logs.infos[3] == "a_v2 init");

        // A rejected reload runs nobody's handlers: not the candidate's, not the running version's.
        CHECK(dir.write("a.luau", R"(
            vise.on_unload(function()
                vise.log("LEAKED_CANDIDATE_UNLOAD")
            end)
            local boom
            boom()
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 1u);
        CHECK(host.logs.infos.size() == 4u);

        // Deleting the file unloads the running version with "removed".
        CHECK(std::filesystem::remove(dir.path / "a.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.infos.size() == 5u);
        CHECK(host.logs.last_info() == "a_v2 unload:removed");
        CHECK(!has_info(host.logs, "LEAKED_CANDIDATE_UNLOAD"));

        // Shutdown is not a script tick: the handler still runs, natives report unavailable.
        host.plugin.stop();
        CHECK(host.logs.infos.size() == 6u);
        CHECK(host.logs.last_info() == "b unload:shutdown:false:true");
        CHECK(cleanup_calls == 1u);
        CHECK(host.logs.unload_failures == 0);
        host.core.set_native_registry(nullptr);
    }

    // Part 2: queued source. Late registration, the cap of eight, and failing handlers.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_unload(function(reason)
                vise.log("q1 oldest:" .. reason)
            end)
            vise.on_unload(function()
                error("cleanup failed")
            end)
            vise.on_unload(function()
                vise.wait(10)
            end)
            local registered_late = false
            vise.on_tick(function()
                if registered_late then
                    return
                end
                registered_late = true
                vise.on_unload(function(reason)
                    vise.log("q1 from tick:" .. reason)
                end)
                for _ = 1, 4 do
                    vise.on_unload(function() end)
                end
                assert(not pcall(vise.on_unload, function() end))
                vise.log("q1 tick ok")
            end)
        )") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "q1 tick ok");

        // A failing handler (an error, or a wait) is reported and the remaining ones still run.
        CHECK(host.queue(R"(
            vise.log("q2 init")
            vise.on_unload(function(reason)
                local more = pcall(vise.on_unload, function() end)
                vise.log("q2 unload:" .. reason .. ":" .. tostring(more))
            end)
        )") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0);
        CHECK(host.logs.unload_failures == 2u);
        CHECK(host.logs.infos.size() == 4u);
        CHECK(host.logs.infos[1] == "q1 from tick:reload");
        CHECK(host.logs.infos[2] == "q1 oldest:reload");
        CHECK(host.logs.infos[3] == "q2 init");

        // Handlers run once: a later tick or a second stop does not run them again.
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.infos.size() == 4u);
        host.plugin.stop();
        CHECK(host.logs.infos.size() == 5u);
        CHECK(host.logs.last_info() == "q2 unload:shutdown:false");
        CHECK(host.logs.unload_failures == 2u);
    }

    // Part 3: storage in a watched folder. During a reload the new version already owns the
    // file, so the old version's handler cannot write; on removal it can.
    {
        TempDir dir("unload-storage");
        CHECK(!dir.path.empty());
        CHECK(dir.write("c.luau", R"(
            assert(vise.storage.set("score", 1) == true)
            vise.on_unload(function(reason)
                local set = vise.storage.set("score", 99)
                local removed = vise.storage.remove("score")
                local cleared = vise.storage.clear()
                vise.log("c_v1 unload:" .. reason .. ":" .. tostring(set) .. tostring(removed)
                    .. tostring(cleared) .. ":" .. tostring(vise.storage.get("score")))
            end)
        )"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0);

        CHECK(dir.write("c.luau", R"(
            assert(vise.storage.set("score", 2) == true)
            vise.on_unload(function(reason)
                vise.log("c_v2 unload:" .. reason .. ":" .. tostring(vise.storage.set("score", 3)))
            end)
            vise.on_tick(function()
                vise.log("c_v2 score:" .. tostring(vise.storage.get("score")))
            end)
        )"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.unload_failures == 0);
        CHECK(has_info(host.logs, "c_v1 unload:reload:falsefalsefalse:1"));
        CHECK(host.logs.last_info() == "c_v2 score:2");

        CHECK(std::filesystem::remove(dir.path / "c.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.last_info() == "c_v2 unload:removed:true");
        std::string stored;
        CHECK(read_file_text(dir.path / ".data" / "c.json", stored));
        CHECK(stored.find("\"score\":3") != std::string::npos);
        host.plugin.stop();
        CHECK(host.logs.unload_failures == 0);
    }

    // Part 4: a script whose handlers have run hears nothing more. Two scripts leave in the
    // same poll (and later at shutdown); the second one's handler emits an event the first
    // listens to. During its own cleanup a script still hears events.
    {
        const char* listener = R"(
            vise.events.on("late", function(who)
                vise.log("LATE_LISTENER:" .. who)
            end)
            vise.events.on("own", function()
                vise.log("a heard own")
            end)
            vise.on_unload(function(reason)
                vise.log("a unload:" .. reason .. ":" .. tostring(vise.events.emit("own")))
            end)
        )";
        const char* emitter = R"(
            vise.on_unload(function(reason)
                vise.log("z unload:" .. reason .. ":" .. tostring(vise.events.emit("late", "z")))
            end)
        )";
        TempDir dir("unload-peers");
        CHECK(!dir.path.empty());
        CHECK(dir.write("a.luau", listener));
        CHECK(dir.write("z.luau", emitter));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.infos.empty());

        CHECK(std::filesystem::remove(dir.path / "a.luau"));
        CHECK(std::filesystem::remove(dir.path / "z.luau"));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(!has_info(host.logs, "LATE_LISTENER:z"));
        CHECK(host.logs.infos.size() == 3u);
        CHECK(host.logs.infos[0] == "a heard own");
        CHECK(host.logs.infos[1] == "a unload:removed:1");
        CHECK(host.logs.infos[2] == "z unload:removed:0");

        CHECK(dir.write("a.luau", listener));
        CHECK(dir.write("z.luau", emitter));
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.infos.size() == 3u);
        host.plugin.stop();
        CHECK(!has_info(host.logs, "LATE_LISTENER:z"));
        CHECK(host.logs.infos.size() == 6u);
        CHECK(host.logs.infos[4] == "a unload:shutdown:1");
        CHECK(host.logs.infos[5] == "z unload:shutdown:0");
        CHECK(host.logs.unload_failures == 0 && host.logs.event_failures == 0);
    }

    return true;
}

// vise.audio.play with Ogg Opus (.opus): the container reader on every system, the decoder where
// Windows has one.

// A quarter second of a 440 Hz tone at 0.4 of full scale: mono, 20 ms packets, made with libopus.
constexpr std::uint8_t opus_tone_fixture[] = {
    0x4F, 0x67, 0x67, 0x53, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xAC, 0x5B,
    0x1A, 0x5E, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x2D, 0x0F, 0x7D, 0x01, 0x13, 0x4F, 0x70, 0x75, 0x73,
    0x48, 0x65, 0x61, 0x64, 0x01, 0x01, 0x38, 0x01, 0x40, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4F,
    0x67, 0x67, 0x53, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xAC, 0x5B, 0x1A,
    0x5E, 0x01, 0x00, 0x00, 0x00, 0xA7, 0x85, 0x4C, 0x44, 0x04, 0xFF, 0xFF, 0xFF, 0x1C, 0x4F, 0x70,
    0x75, 0x73, 0x54, 0x61, 0x67, 0x73, 0x0D, 0x00, 0x00, 0x00, 0x6C, 0x69, 0x62, 0x6F, 0x70, 0x75,
    0x73, 0x20, 0x31, 0x2E, 0x35, 0x2E, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4F, 0x67, 0x67, 0x53, 0x00, 0x04, 0x18, 0x30, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xAC, 0x5B, 0x1A, 0x5E, 0x02, 0x00, 0x00, 0x00, 0x37, 0xB4, 0x51,
    0x93, 0x0D, 0x19, 0x16, 0x12, 0x12, 0x13, 0x10, 0x13, 0x18, 0x16, 0x13, 0x15, 0x11, 0x14, 0x08,
    0x84, 0x7A, 0x6E, 0x60, 0x1C, 0x63, 0x4B, 0x56, 0x4A, 0xAD, 0xD3, 0xF4, 0x53, 0x1B, 0x82, 0x6C,
    0x95, 0x18, 0xF4, 0xF5, 0x59, 0x52, 0x72, 0x50, 0x08, 0xAC, 0x35, 0x71, 0xC9, 0x96, 0x7F, 0x90,
    0x24, 0xC0, 0x82, 0x1A, 0x8F, 0x0B, 0x4A, 0x30, 0x15, 0xB1, 0x8C, 0xF6, 0x9E, 0x52, 0x08, 0xA5,
    0xFD, 0x37, 0x06, 0xD9, 0xDB, 0xD4, 0xDD, 0xAD, 0xF1, 0xFC, 0x90, 0x9C, 0x1A, 0x8D, 0x48, 0x10,
    0x08, 0xA5, 0x11, 0xF0, 0x77, 0x32, 0xAA, 0x5C, 0x4B, 0x6D, 0xC5, 0x15, 0x73, 0xAC, 0x38, 0x4C,
    0x7C, 0x57, 0x08, 0xA5, 0x11, 0xF0, 0x77, 0x32, 0xAA, 0x5E, 0xA9, 0xB8, 0xB5, 0x18, 0xC8, 0xE8,
    0x72, 0x31, 0xFC, 0x45, 0x85, 0x08, 0xA5, 0x11, 0xF0, 0x77, 0x2F, 0x47, 0x88, 0x18, 0x92, 0x75,
    0x47, 0x19, 0x88, 0xA4, 0xD4, 0x08, 0xA5, 0x11, 0xF0, 0x77, 0x32, 0xAA, 0x56, 0x9B, 0xAA, 0x28,
    0xE9, 0xFE, 0x07, 0x1C, 0xE4, 0x49, 0xE6, 0x1A, 0x08, 0xA5, 0x11, 0xEE, 0xFC, 0x01, 0x27, 0x8A,
    0xAE, 0xD1, 0x83, 0x3D, 0xAB, 0x04, 0xFF, 0x68, 0xA4, 0x7E, 0x6B, 0xD5, 0xA4, 0xD7, 0x6E, 0xA0,
    0x08, 0xA5, 0x11, 0xF0, 0x77, 0x32, 0xAA, 0x5C, 0x33, 0x87, 0xA2, 0x92, 0x92, 0x57, 0x91, 0xFA,
    0x32, 0xE4, 0xAF, 0xCE, 0x76, 0xC4, 0x08, 0xA5, 0x11, 0xF0, 0x77, 0x32, 0xAA, 0x5E, 0x58, 0x22,
    0x07, 0xE7, 0x70, 0xDC, 0xED, 0x79, 0x1E, 0xEB, 0x78, 0x08, 0xA5, 0x25, 0xE0, 0x3D, 0xEA, 0xE6,
    0x99, 0x56, 0x25, 0xAC, 0x0E, 0x3D, 0x7D, 0xB6, 0x4A, 0xB9, 0x6A, 0xAC, 0x32, 0x3F, 0x08, 0xA5,
    0x11, 0xF0, 0x77, 0x32, 0xAA, 0x5C, 0x4F, 0xC0, 0x5D, 0x71, 0xB5, 0x03, 0xFA, 0x19, 0x80, 0x08,
    0xA6, 0xAB, 0x52, 0x02, 0x3C, 0x0F, 0x10, 0xC8, 0xC9, 0xD6, 0xEB, 0x89, 0x57, 0x4B, 0x0F, 0x27,
    0xE9, 0x4F, 0x60,
};

std::vector<std::uint8_t> ogg_page(std::uint8_t flags, std::uint64_t granule, std::uint32_t serial,
                                   std::uint32_t sequence, const std::vector<std::uint8_t>& lacing,
                                   const std::vector<std::uint8_t>& body)
{
    std::vector<std::uint8_t> page = {0x4F, 0x67, 0x67, 0x53, 0x00, flags}; // "OggS", version 0
    for (unsigned i = 0; i < 8u; ++i)
        page.push_back(static_cast<std::uint8_t>(granule >> (8u * i)));
    for (unsigned i = 0; i < 4u; ++i)
        page.push_back(static_cast<std::uint8_t>(serial >> (8u * i)));
    for (unsigned i = 0; i < 4u; ++i)
        page.push_back(static_cast<std::uint8_t>(sequence >> (8u * i)));
    page.insert(page.end(), 4u, std::uint8_t{0}); // the checksum, filled in below
    page.push_back(static_cast<std::uint8_t>(lacing.size()));
    page.insert(page.end(), lacing.begin(), lacing.end());
    page.insert(page.end(), body.begin(), body.end());
    const std::uint32_t crc = vise::luau::ogg_page_crc(page);
    for (std::size_t i = 0; i < 4u; ++i)
        page[22u + i] = static_cast<std::uint8_t>(crc >> (8u * i));
    return page;
}

std::vector<std::uint8_t> opus_head(std::uint8_t channels, std::uint16_t pre_skip, std::int16_t gain_q8 = 0,
                                    std::uint8_t family = 0, std::uint8_t version = 1)
{
    const auto gain = static_cast<std::uint16_t>(gain_q8);
    return {0x4F, 0x70, 0x75, 0x73, 0x48, 0x65, 0x61, 0x64, // "OpusHead"
            version, channels, static_cast<std::uint8_t>(pre_skip & 0xFFu), static_cast<std::uint8_t>(pre_skip >> 8),
            0x40, 0x1F, 0x00, 0x00, // made from 8000 Hz sound
            static_cast<std::uint8_t>(gain & 0xFFu), static_cast<std::uint8_t>(gain >> 8), family};
}

constexpr std::uint32_t test_opus_serial = 0x1234ABCDu;

// A whole stream: the head page, an empty tags page, then the sound packets, at most 255 a page.
// final_granule 0 means "where the packets end".
std::vector<std::uint8_t> ogg_opus_file(const std::vector<std::uint8_t>& head,
                                        const std::vector<std::vector<std::uint8_t>>& packets,
                                        std::uint64_t final_granule = 0)
{
    const std::vector<std::uint8_t> tags = {0x4F, 0x70, 0x75, 0x73, 0x54, 0x61, 0x67, 0x73, // "OpusTags"
                                            0, 0, 0, 0, 0, 0, 0, 0};
    std::vector<std::uint8_t> file;
    std::uint32_t sequence = 0;
    const auto add = [&](std::uint8_t flags, std::uint64_t granule, const std::vector<std::uint8_t>& lacing,
                         const std::vector<std::uint8_t>& body) {
        const auto page = ogg_page(flags, granule, test_opus_serial, sequence++, lacing, body);
        file.insert(file.end(), page.begin(), page.end());
    };
    add(0x02, 0, {static_cast<std::uint8_t>(head.size())}, head);
    add(0x00, 0, {static_cast<std::uint8_t>(tags.size())}, tags);
    std::uint64_t granule = 0;
    for (std::size_t at = 0; at < packets.size(); at += 255u) {
        const std::size_t end = std::min(packets.size(), at + 255u);
        std::vector<std::uint8_t> lacing;
        std::vector<std::uint8_t> body;
        for (std::size_t i = at; i < end; ++i) {
            lacing.push_back(static_cast<std::uint8_t>(packets[i].size())); // every test packet is under 255 bytes
            body.insert(body.end(), packets[i].begin(), packets[i].end());
            granule += vise::luau::opus_packet_samples(packets[i]);
        }
        const bool last = end == packets.size();
        add(last ? 0x04 : 0x00, last && final_granule != 0u ? final_granule : granule, lacing, body);
    }
    return file;
}

std::vector<std::int16_t> wav_samples(const std::vector<std::uint8_t>& wav)
{
    std::vector<std::int16_t> samples(wav.size() > 44u ? (wav.size() - 44u) / 2u : 0u);
    if (!samples.empty())
        std::memcpy(samples.data(), wav.data() + 44u, samples.size() * 2u);
    return samples;
}

double rms_of(const std::vector<std::int16_t>& samples)
{
    double sum = 0.0;
    for (const std::int16_t s : samples)
        sum += static_cast<double>(s) * static_cast<double>(s);
    return samples.empty() ? 0.0 : std::sqrt(sum / static_cast<double>(samples.size()));
}

bool audio_opus_tests()
{
    using vise::luau::decode_ogg_opus_to_wav;
    using vise::luau::parse_ogg_opus;

    // Part 1: how much sound a packet holds, from its first bytes.
    {
        const auto samples = [](std::initializer_list<std::uint8_t> bytes) {
            return vise::luau::opus_packet_samples(std::span<const std::uint8_t>(bytes.begin(), bytes.size()));
        };
        CHECK(samples({0x00}) == 480u);        // SILK narrowband, 10 ms
        CHECK(samples({0x08}) == 960u);        // 20 ms
        CHECK(samples({0x18}) == 2880u);       // 60 ms
        CHECK(samples({0x60}) == 480u);        // hybrid, 10 ms
        CHECK(samples({0x68}) == 960u);        // hybrid, 20 ms
        CHECK(samples({0x80}) == 120u);        // CELT, 2.5 ms
        CHECK(samples({0xF8}) == 960u);        // CELT fullband, 20 ms
        CHECK(samples({0x09}) == 1920u);       // two frames
        CHECK(samples({0x0B, 0x03}) == 2880u); // a counted three frames
        CHECK(samples({0x0B}) == 0u);          // the count is missing
        CHECK(samples({0x0B, 0x00}) == 0u);    // no frames
        CHECK(samples({0x1B, 0x03}) == 0u);    // 180 ms: more than a packet may hold
        CHECK(samples({}) == 0u);

        // The frames a packet says it holds must fit in it (RFC 6716, section 3.2).
        CHECK(samples({0x09, 0xAA}) == 0u);             // two equal frames cannot share one byte
        CHECK(samples({0x09, 0xAA, 0xBB}) == 1920u);
        CHECK(samples({0x0A}) == 0u);                   // two frames: the first one's length is missing
        CHECK(samples({0x0A, 0x00}) == 1920u);          // two empty frames
        CHECK(samples({0x0A, 0x01, 0xAA}) == 1920u);
        CHECK(samples({0x0A, 0x02, 0xAA}) == 0u);       // the first frame runs past the end
        CHECK(samples({0x0A, 0xFC}) == 0u);             // a two-byte length cut short
        CHECK(samples({0x0B, 0x03, 0xAA}) == 0u);       // one byte is not three equal frames
        CHECK(samples({0x0B, 0x03, 0xAA, 0xBB, 0xCC}) == 2880u);
        CHECK(samples({0x0B, 0x43}) == 0u);             // padding flagged, its length missing
        CHECK(samples({0x0B, 0x43, 0x02, 0x00, 0x00}) == 2880u);
        CHECK(samples({0x0B, 0x43, 0x03, 0x00, 0x00}) == 0u); // more padding than packet
        CHECK(samples({0x0B, 0x82}) == 0u);             // written lengths: the first is missing
        CHECK(samples({0x0B, 0x82, 0x01, 0xAA}) == 1920u);
        CHECK(samples({0x0B, 0x82, 0x02, 0xAA}) == 0u); // the first frame runs past the end
        std::vector<std::uint8_t> one_frame(1276u, std::uint8_t{0x08});
        CHECK(vise::luau::opus_packet_samples(one_frame) == 960u); // 1275 bytes: the largest frame
        one_frame.push_back(0x08);
        CHECK(vise::luau::opus_packet_samples(one_frame) == 0u);
    }

    // A packet of one empty 20 ms frame: valid, and decodes to silence.
    const std::vector<std::uint8_t> silent_packet = {0x08};
    const std::vector<std::vector<std::uint8_t>> ten(10u, silent_packet);
    const std::vector<std::uint8_t> head = opus_head(1u, 312u);
    const std::vector<std::uint8_t> good = ogg_opus_file(head, ten, 9500u);
    // A stream put together page by page: the head page, the tags page, then the pages given.
    const std::uint64_t no_granule = ~std::uint64_t{0};
    const auto stream_of = [&](const std::vector<std::vector<std::uint8_t>>& sound_pages) {
        const std::vector<std::uint8_t> tags = {0x4F, 0x70, 0x75, 0x73, 0x54, 0x61, 0x67, 0x73, 0, 0, 0, 0, 0, 0, 0, 0};
        std::vector<std::uint8_t> file = ogg_page(0x02, 0, test_opus_serial, 0, {19u}, head);
        const std::vector<std::uint8_t> tags_page = ogg_page(0x00, 0, test_opus_serial, 1, {16u}, tags);
        file.insert(file.end(), tags_page.begin(), tags_page.end());
        for (const auto& page : sound_pages)
            file.insert(file.end(), page.begin(), page.end());
        return file;
    };
    const std::vector<std::uint8_t> sound_one = ogg_page(0x00, 960u, test_opus_serial, 2, {1u}, silent_packet);
    const std::vector<std::uint8_t> sound_two = ogg_page(0x00, 1920u, test_opus_serial, 3, {1u}, silent_packet);
    const std::vector<std::uint8_t> sound_three = ogg_page(0x04, 2880u, test_opus_serial, 4, {1u}, silent_packet);
    // One packet over three pages; a page no packet ends on stands nowhere (-1).
    std::vector<std::uint8_t> bigger = {0x08};
    for (unsigned i = 0; i < 554u; ++i)
        bigger.push_back(static_cast<std::uint8_t>(i));
    const std::vector<std::uint8_t> part_one = ogg_page(
        0x00, no_granule, test_opus_serial, 2, {255u}, std::vector<std::uint8_t>(bigger.begin(), bigger.begin() + 255));
    const std::vector<std::uint8_t> part_two = ogg_page(
        0x01, no_granule, test_opus_serial, 3, {255u},
        std::vector<std::uint8_t>(bigger.begin() + 255, bigger.begin() + 510));
    const std::vector<std::uint8_t> part_three = ogg_page(
        0x05, 960u, test_opus_serial, 4, {45u}, std::vector<std::uint8_t>(bigger.begin() + 510, bigger.end()));

    // Part 2: reading the container.
    {
        const auto stream = parse_ogg_opus(good);
        CHECK(stream.has_value());
        CHECK(stream->channels == 1 && stream->pre_skip == 312 && stream->output_gain_q8 == 0);
        CHECK(stream->head == head);
        CHECK(stream->sizes == std::vector<std::uint32_t>(10u, 1u));
        CHECK(stream->bytes == std::vector<std::uint8_t>(10u, std::uint8_t{0x08}));
        // The last page says where the sound ends, never more than the packets hold.
        CHECK(stream->samples == 9500u - 312u);
        const auto all = parse_ogg_opus(ogg_opus_file(head, ten));
        CHECK(all && all->samples == 9600u - 312u);
        const auto beyond = parse_ogg_opus(ogg_opus_file(head, ten, 99999u));
        CHECK(beyond && beyond->samples == 9600u - 312u);

        const auto stereo = parse_ogg_opus(ogg_opus_file(opus_head(2u, 0u, -1536), ten));
        CHECK(stereo && stereo->channels == 2 && stereo->output_gain_q8 == -1536 && stereo->samples == 9600u);

        const auto tone = parse_ogg_opus(opus_tone_fixture);
        CHECK(tone && tone->channels == 1 && tone->pre_skip == 312 && tone->sizes.size() == 13u);
        CHECK(tone->samples == 12000u);

        // A stream cut out of a longer one starts above zero: its first sound page says by how
        // much, and the last page's position counts from there (RFC 7845, section 4.5).
        {
            const std::vector<std::uint8_t> tags = {0x4F, 0x70, 0x75, 0x73, 0x54, 0x61, 0x67, 0x73, 0, 0, 0, 0, 0, 0, 0, 0};
            std::vector<std::uint8_t> file;
            for (const auto& page : {ogg_page(0x02, 0, test_opus_serial, 0, {19u}, head),
                                     ogg_page(0x00, 0, test_opus_serial, 1, {16u}, tags),
                                     ogg_page(0x00, 1960u, test_opus_serial, 2, {1u}, silent_packet),
                                     ogg_page(0x04, 2800u, test_opus_serial, 3, {1u}, silent_packet)})
                file.insert(file.end(), page.begin(), page.end());
            const auto cut_out = parse_ogg_opus(file);
            CHECK(cut_out && cut_out->samples == 2800u - 1000u - 312u);
        }

        // A packet that runs over two pages comes back in one piece.
        std::vector<std::uint8_t> big = {0x08};
        for (unsigned i = 0; i < 299u; ++i)
            big.push_back(static_cast<std::uint8_t>(i));
        const auto two_pages = [&](std::uint8_t second_flags) {
            std::vector<std::uint8_t> file;
            const std::vector<std::uint8_t> tags = {0x4F, 0x70, 0x75, 0x73, 0x54, 0x61, 0x67, 0x73, 0, 0, 0, 0, 0, 0, 0, 0};
            const std::vector<std::vector<std::uint8_t>> pages = {
                ogg_page(0x02, 0, test_opus_serial, 0, {19u}, head),
                ogg_page(0x00, 0, test_opus_serial, 1, {16u}, tags),
                ogg_page(0x00, ~std::uint64_t{0}, test_opus_serial, 2, {255u},
                         std::vector<std::uint8_t>(big.begin(), big.begin() + 255)),
                ogg_page(second_flags, 960u, test_opus_serial, 3, {45u},
                         std::vector<std::uint8_t>(big.begin() + 255, big.end())),
            };
            for (const auto& page : pages)
                file.insert(file.end(), page.begin(), page.end());
            return file;
        };
        const auto joined = parse_ogg_opus(two_pages(0x05));
        CHECK(joined && joined->sizes == std::vector<std::uint32_t>{300u} && joined->bytes == big);
        CHECK(joined->samples == 960u - 312u);
        CHECK(!parse_ogg_opus(two_pages(0x04))); // the second page does not say it goes on
        const auto three_parts = parse_ogg_opus(stream_of({part_one, part_two, part_three}));
        CHECK(three_parts && three_parts->sizes == std::vector<std::uint32_t>{555u} && three_parts->bytes == bigger);
        CHECK(three_parts->samples == 960u - 312u);

        const auto three_pages = parse_ogg_opus(stream_of({sound_one, sound_two, sound_three}));
        CHECK(three_pages && three_pages->samples == 2880u - 312u);
        // A first sound page that is also the last says where a short sound ends.
        const auto short_sound =
            parse_ogg_opus(stream_of({ogg_page(0x04, 480u, test_opus_serial, 2, {1u}, silent_packet)}));
        CHECK(short_sound && short_sound->samples == 480u - 312u);
        // An empty last page only ends the stream.
        const auto closed = parse_ogg_opus(stream_of({sound_one, ogg_page(0x04, 960u, test_opus_serial, 3, {}, {})}));
        CHECK(closed && closed->samples == 960u - 312u);
    }

    // Part 3: what the reader refuses.
    {
        // A cut-off file, at every length, without reading past its end.
        for (std::size_t length = 0; length < good.size(); ++length) {
            const std::vector<std::uint8_t> cut(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length));
            CHECK(!parse_ogg_opus(cut));
        }
        // A file that lost its last page whole: every page left is sound, but the stream never ends.
        {
            const std::vector<std::uint8_t> long_file =
                ogg_opus_file(head, std::vector<std::vector<std::uint8_t>>(300u, silent_packet));
            CHECK(parse_ogg_opus(long_file).has_value());
            const char magic[] = {0x4F, 0x67, 0x67, 0x53};
            const auto last_page = std::find_end(long_file.begin(), long_file.end(), std::begin(magic), std::end(magic));
            CHECK(last_page != long_file.end() && last_page != long_file.begin());
            CHECK(!parse_ogg_opus(std::vector<std::uint8_t>(long_file.begin(), last_page)));
        }
        // Pages are numbered one after another. A page lost from the middle leaves a gap: the sound
        // it held is gone, and the two ends of a packet around it are not one packet.
        CHECK(!parse_ogg_opus(stream_of({sound_one, sound_three})));
        CHECK(!parse_ogg_opus(stream_of({part_one, part_three})));
        // A page a sound packet ends on says where the sound stands after it.
        CHECK(!parse_ogg_opus(stream_of({sound_one, ogg_page(0x04, no_granule, test_opus_serial, 3, {1u}, silent_packet)})));
        CHECK(!parse_ogg_opus(stream_of({ogg_page(0x00, no_granule, test_opus_serial, 2, {1u}, silent_packet),
                                         ogg_page(0x04, 1920u, test_opus_serial, 3, {1u}, silent_packet)})));
        // The first sound page stands at no less than its packets hold, unless it is also the
        // last page (RFC 7845, section 4.5); a last page inside the pre-skip leaves no sound.
        CHECK(!parse_ogg_opus(stream_of({ogg_page(0x00, 480u, test_opus_serial, 2, {1u}, silent_packet),
                                         ogg_page(0x04, 1920u, test_opus_serial, 3, {1u}, silent_packet)})));
        CHECK(!parse_ogg_opus(stream_of({ogg_page(0x04, 300u, test_opus_serial, 2, {1u}, silent_packet)})));
        // The file is one stream and nothing else: no bytes after it, no second stream.
        std::vector<std::uint8_t> longer = good;
        longer.insert(longer.end(), {1u, 2u, 3u});
        CHECK(!parse_ogg_opus(longer));
        longer = good;
        longer.insert(longer.end(), good.begin(), good.end());
        CHECK(!parse_ogg_opus(longer));

        std::vector<std::uint8_t> damaged = good;
        damaged.back() ^= 0x01u; // the page checksum no longer fits
        CHECK(!parse_ogg_opus(damaged));
        damaged = good;
        damaged[0] = 0x58u; // not "OggS"
        CHECK(!parse_ogg_opus(damaged));

        CHECK(!parse_ogg_opus(ogg_opus_file(opus_head(3u, 312u), ten)));         // more than stereo
        CHECK(!parse_ogg_opus(ogg_opus_file(opus_head(1u, 312u, 0, 1u), ten)));  // a channel mapping table
        CHECK(!parse_ogg_opus(ogg_opus_file(opus_head(1u, 312u, 0, 0u, 16u), ten))); // a newer major version
        CHECK(!parse_ogg_opus(ogg_opus_file(head, {})));                         // no sound
        CHECK(!parse_ogg_opus(ogg_opus_file(head, {{0x0B}})));                   // a packet that is not valid
        CHECK(!parse_ogg_opus(ogg_opus_file(opus_head(1u, 9600u), ten)));        // nothing left after the pre-skip

        // A second stream's page, a first page that does not open a stream, and no tags packet.
        const std::vector<std::uint8_t> first = ogg_page(0x02, 0, test_opus_serial, 0, {19u}, head);
        const std::vector<std::uint8_t> sound = ogg_page(0x04, 960u, test_opus_serial, 1, {1u}, silent_packet);
        std::vector<std::uint8_t> file = first;
        const std::vector<std::uint8_t> other = ogg_page(0x00, 0, test_opus_serial + 1u, 1, {1u}, silent_packet);
        file.insert(file.end(), other.begin(), other.end());
        CHECK(!parse_ogg_opus(file));
        file = ogg_page(0x00, 0, test_opus_serial, 0, {19u}, head);
        file.insert(file.end(), sound.begin(), sound.end());
        CHECK(!parse_ogg_opus(file));
        file = first;
        file.insert(file.end(), sound.begin(), sound.end());
        CHECK(!parse_ogg_opus(file));

        // Three minutes is the longest sound, and max_opus_file_bytes the largest file.
        const std::vector<std::uint8_t> sixty_ms = {0x18};
        std::vector<std::vector<std::uint8_t>> minutes(3000u, sixty_ms);
        const auto longest = parse_ogg_opus(ogg_opus_file(opus_head(1u, 0u), minutes));
        CHECK(longest && longest->samples == vise::luau::max_opus_samples);
        minutes.push_back(sixty_ms);
        CHECK(!parse_ogg_opus(ogg_opus_file(opus_head(1u, 0u), minutes)));
        // The length is what is played: three minutes behind a pre-skip take one packet more
        // than three minutes of packets, and the last page trims what is over.
        const std::vector<std::vector<std::uint8_t>> trimmed(9001u, silent_packet);
        const std::uint64_t three_minutes = vise::luau::max_opus_samples + 312u;
        const auto exact = parse_ogg_opus(ogg_opus_file(head, trimmed, three_minutes));
        CHECK(exact && exact->samples == vise::luau::max_opus_samples);
        CHECK(!parse_ogg_opus(ogg_opus_file(head, trimmed, three_minutes + 1u)));
        CHECK(!parse_ogg_opus(ogg_opus_file(head, trimmed))); // not trimmed: 648 samples over
        CHECK(!parse_ogg_opus(std::vector<std::uint8_t>(vise::luau::max_opus_file_bytes + 1u)));
    }

    // Part 4: decoding, where the system has an Opus decoder (Windows 10 and 11).
    if (!vise::luau::opus_decoder_available()) {
        std::puts("no system Opus decoder here: the decode checks are skipped");
        CHECK(!decode_ogg_opus_to_wav(opus_tone_fixture));
    } else {
        const auto wav = decode_ogg_opus_to_wav(opus_tone_fixture);
        CHECK(wav.has_value());
        // A plain WAV image: PCM, mono, 48 kHz, 16 bit, exactly as long as the stream says.
        CHECK(wav->size() == 44u + 12000u * 2u);
        CHECK(std::memcmp(wav->data(), "RIFF", 4u) == 0 && std::memcmp(wav->data() + 8u, "WAVEfmt ", 8u) == 0);
        CHECK((*wav)[20] == 1 && (*wav)[21] == 0 && (*wav)[22] == 1 && (*wav)[23] == 0);
        CHECK((*wav)[24] == 0x80 && (*wav)[25] == 0xBB && (*wav)[26] == 0 && (*wav)[27] == 0);
        CHECK((*wav)[34] == 16 && (*wav)[35] == 0);
        CHECK(std::memcmp(wav->data() + 36u, "data", 4u) == 0);

        // The tone that went in: about 0.4 of full scale (0.283 RMS) at 440 Hz.
        const std::vector<std::int16_t> tone = wav_samples(*wav);
        const double level = rms_of(tone) / 32767.0;
        CHECK(level > 0.24 && level < 0.32);
        unsigned crossings = 0;
        for (std::size_t i = 2400u; i < 9600u; ++i)
            crossings += (tone[i - 1u] < 0 && tone[i] >= 0) ? 1u : 0u;
        CHECK(crossings >= 63u && crossings <= 69u); // 0.15 s of 440 Hz is 66 cycles

        // The header's output gain is applied, once: -6.02 dB halves the level.
        std::vector<std::uint8_t> quieter(std::begin(opus_tone_fixture), std::end(opus_tone_fixture));
        quieter[44] = 0xFBu; // -1541 in Q7.8, at bytes 16..17 of the OpusHead packet
        quieter[45] = 0xF9u;
        const std::uint32_t crc = vise::luau::ogg_page_crc(std::span<const std::uint8_t>(quieter.data(), 47u));
        for (std::size_t i = 0; i < 4u; ++i)
            quieter[22u + i] = static_cast<std::uint8_t>(crc >> (8u * i));
        const auto quiet_wav = decode_ogg_opus_to_wav(quieter);
        CHECK(quiet_wav.has_value());
        const double quiet_level = rms_of(wav_samples(*quiet_wav)) / 32767.0;
        CHECK(quiet_level > level * 0.45 && quiet_level < level * 0.55);

        // Empty frames decode to silence of the stated length.
        const auto silence = decode_ogg_opus_to_wav(good);
        CHECK(silence.has_value());
        const std::vector<std::int16_t> silent = wav_samples(*silence);
        CHECK(silent.size() == 9500u - 312u);
        CHECK(std::all_of(silent.begin(), silent.end(), [](std::int16_t s) { return s >= -1 && s <= 1; }));

        // A file the reader refuses gives no sound.
        std::vector<std::uint8_t> damaged = good;
        damaged.back() ^= 0x01u;
        CHECK(!decode_ogg_opus_to_wav(damaged));
    }

    // Part 5: from a script. A sound that cannot be read is false, never an error; a good one is
    // false only where there is no decoder or no sound device (the log line says which it was).
    {
        TempDir dir("audio-opus");
        CHECK(!dir.path.empty());
        CHECK(dir.write("bad.opus", "not an Ogg Opus file"));
        CHECK(dir.write("quiet.opus",
                        std::string_view(reinterpret_cast<const char*>(good.data()), good.size())));
        CHECK(dir.write("a.luau", R"(
            assert(vise.audio.play("missing.opus") == false)
            assert(vise.audio.play("bad.opus") == false)
            assert(vise.audio.play("a.luau") == false)
            local played = vise.audio.play("quiet.opus")
            assert(type(played) == "boolean")
            vise.log("quiet.opus played: " .. tostring(played))
        )"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.infos.size() == 1u);
        if (!vise::luau::opus_decoder_available())
            CHECK(has_info(host.logs, "quiet.opus played: false"));
    }

    return true;
}

// scripts/lib/game_ui.luau's map points against fake blip natives that, as
// the title does, answer MAP::DOES_BLIP_EXIST and MAP::REMOVE_BLIP only for
// blips the calling script made, while MAP::GET_BLIP_COORDS answers for any
// script: a point's blip made under one script stays the only one while ticks
// run under another, a blip the title removed comes back, and a point removed
// under another script loses its blip on a tick of the script that made it.
struct MapPointsTitle {
    int32_t next_blip = 100;
    uint32_t script = 1u;
    std::map<int32_t, uint32_t> live;
    int adds = 0;
};

vise_status_t map_points_add(void* ud, vise::core::NativeCallContext& ctx) noexcept
{
    auto& title = *static_cast<MapPointsTitle*>(ud);
    ++title.adds;
    const int32_t id = ++title.next_blip;
    title.live[id] = title.script;
    ctx.set_return_i32(id, 0u);
    return VISE_OK;
}

vise_status_t map_points_remove(void* ud, vise::core::NativeCallContext& ctx) noexcept
{
    auto& title = *static_cast<MapPointsTitle*>(ud);
    auto* const id = reinterpret_cast<int32_t*>(static_cast<std::uintptr_t>(ctx.arg_u64(0)));
    const auto it = title.live.find(*id);
    if (it != title.live.end() && it->second == title.script) {
        title.live.erase(it);
        *id = 0;
    }
    return VISE_OK;
}

vise_status_t map_points_exists(void* ud, vise::core::NativeCallContext& ctx) noexcept
{
    const auto& title = *static_cast<MapPointsTitle*>(ud);
    const auto it = title.live.find(ctx.arg_i32(0));
    ctx.set_return_u64(it != title.live.end() && it->second == title.script ? 1u : 0u, 0u);
    return VISE_OK;
}

vise_status_t map_points_coords(void* ud, vise::core::NativeCallContext& ctx) noexcept
{
    const auto& title = *static_cast<MapPointsTitle*>(ud);
    const bool live = title.live.count(ctx.arg_i32(0)) != 0u;
    const auto bits = [](float value) {
        return static_cast<uint64_t>(std::bit_cast<uint32_t>(value));
    };
    ctx.set_return_u64(live ? bits(7.0f) | (bits(8.0f) << 32u) : 0u, 0u);
    ctx.set_return_u64(live ? bits(9.0f) : 0u, 1u);
    return VISE_OK;
}

vise_status_t map_points_true(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ctx.set_return_u64(1u, 0u);
    return VISE_OK;
}

bool game_ui_map_points_tests()
{
    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("game-ui-map-points");
    CHECK(!dir.path.empty());
    std::error_code ec;
    CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);
    for (const char* name : {"game_ui", "game_ui_native", "prompt_helpers", "list_menu_helpers"}) {
        std::string source;
        CHECK(read_file_text(lib / (std::string(name) + ".luau"), source));
        CHECK(dir.write(("lib/" + std::string(name) + ".luau").c_str(), source));
    }

    MapPointsTitle title{};
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(0x09692FFDAAB262ACULL, map_points_add, &title,
                                   "MAP::BLIP_ADD_FOR_COORDS") == VISE_OK);
    CHECK(registry.register_native(0xB8555AB50D3C3625ULL, map_points_remove, &title,
                                   "MAP::REMOVE_BLIP") == VISE_OK);
    CHECK(registry.register_native(0xBF7F4C4E327D05E8ULL, map_points_exists, &title,
                                   "MAP::DOES_BLIP_EXIST") == VISE_OK);
    CHECK(registry.register_native(0x684259FCDFE3CE68ULL, map_points_coords, &title,
                                   "MAP::GET_BLIP_COORDS") == VISE_OK);
    CHECK(registry.register_native(0xB8122E322D15FD34ULL, map_points_true, &title,
                                   "MAP::_BLIP_OVERRIDE_COLOUR") == VISE_OK);

    CHECK(dir.write("points.luau", R"(
        local GameUI = require("game_ui")
        local point: number? = nil
        local ticks = 0
        vise.on_tick(function()
            GameUI.update()
            ticks += 1
            if point == nil then
                point = GameUI.map.poi("Lookout", { 7, 8, 9 }, "custom", { persist = false })
                vise.log("POINT " .. tostring(point))
            elseif ticks == 120 then
                vise.log("REMOVED " .. tostring(GameUI.map.remove_poi(point)))
            end
        end)
    )"));

    Host host;
    host.core.set_native_registry(&registry);
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);
    const auto ticks = [&host](int count) {
        for (int i = 0; i < count; ++i) {
            if (host.core.dispatch(0.25) != VISE_OK)
                return false;
        }
        return true;
    };
    CHECK(ticks(4));
    CHECK(has_info(host.logs, "POINT 1"));
    CHECK(title.adds == 1 && title.live.size() == 1u);

    // Ticks under another script: the blip is still there, so no other is made.
    title.script = 2u;
    CHECK(ticks(70));
    CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
    CHECK(title.adds == 1);
    CHECK(title.live.size() == 1u);

    // The title removed it: the point gets a blip again.
    title.live.clear();
    CHECK(ticks(40));
    CHECK(title.adds == 2 && title.live.size() == 1u);

    // The point is removed on a tick under the script that did not make its
    // blip: the blip goes on the next tick under the one that did.
    title.script = 1u;
    CHECK(ticks(40));
    CHECK(has_info(host.logs, "REMOVED true"));
    CHECK(title.live.size() == 1u);
    title.script = 2u;
    CHECK(ticks(1));
    CHECK(title.live.empty());
    CHECK(ticks(40));
    CHECK(title.adds == 2 && title.live.empty());
    CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);

    // Closing a map must survive the periodic blip repair pass. New points
    // are still live, and saving one keeps previously closed persistent rows.
    CHECK(dir.write("points.luau", R"(
        local UI = require("game_ui")
        local first = true
        vise.on_tick(function()
            if first then
                first = false
                assert(UI.map.poi("Saved", {7, 8, 9}, "custom"))
                assert(UI.map.poi("Temp", {7, 8, 9}, "custom", {persist = false}))
                UI.close_all()
                assert(UI.map.poi("New", {7, 8, 9}, "custom"))
                local rows = vise.storage.get("gameui_map_pois")
                assert(#rows == 2 and rows[1].name == "Saved" and rows[2].name == "New")
            end
            UI.update()
        end)
    )"));
    CHECK(ticks(65));
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 0);
    CHECK(title.adds == 5 && title.live.size() == 1u);
    CHECK(dir.write("points.luau", R"(
        local UI = require("game_ui")
        vise.on_tick(function()
            UI.update()
            if #UI.map.list_pois() == 2 then
                assert(UI.map.clear())
                vise.log("cleared restored points")
            end
        end)
    )"));
    CHECK(ticks(4));
    CHECK(has_info(host.logs, "cleared restored points"));
    CHECK(title.adds == 7 && title.live.empty());
    CHECK(host.logs.tick_failures == 0 && host.logs.reload_failures == 0);

    // Every labelled point costs seven JSON nodes. A full list must survive
    // both the per-value storage limit and a fresh VM reading the file.
    CHECK(dir.write("points.luau", R"(
        local UI = require("game_ui")
        local count = 0
        vise.on_tick(function()
            if count == 128 then return end
            count += 1
            local id, err = UI.map.poi("Point " .. count, {7, 8, 9}, "custom", {label = 123})
            assert(id == count and err == nil, tostring(err))
            if count == 128 then
                local rows = vise.storage.get("gameui_map_pois")
                assert(#rows == 128 and rows[128].label == 123)
                vise.log("full map saved")
            end
        end)
    )"));
    CHECK(ticks(130));
    CHECK(host.logs.tick_failures == 0 && has_info(host.logs, "full map saved"));
    CHECK(dir.write("points.luau", R"(
        local rows = require("game_ui").map.list_pois()
        assert(#rows == 128 and rows[128].name == "Point 128")
        vise.log("full map loaded")
    )"));
    CHECK(ticks(2));
    CHECK(host.logs.reload_failures == 0 && has_info(host.logs, "full map loaded"));
    CHECK(title.live.empty());

    // A read-only store returns false without throwing. A point can still be
    // displayed, but the caller must know it was not saved.
    CHECK(dir.write(".data/points.json", "{broken"));
    CHECK(dir.write("points.luau", R"(
        local UI = require("game_ui")
        vise.on_tick(function()
            local id, warning = UI.map.poi("Unsaved", {7, 8, 9}, "custom")
            assert(id and string.find(warning, "could not be saved", 1, true))
            local removed, err = UI.map.remove_poi(id)
            assert(not removed and err)
            local temp = assert(UI.map.poi("Temporary", {7, 8, 9}, "custom", {persist = false}))
            assert(UI.map.remove_poi(temp))
            vise.log("write failure reported")
        end)
    )"));
    CHECK(ticks(2));
    CHECK(host.logs.tick_failures == 0 && has_info(host.logs, "write failure reported"));
    CHECK(title.live.empty());
    std::string original;
    CHECK(read_file_text(dir.path / ".data/points.json", original) && original == "{broken");
    host.plugin.stop();
    return true;
}

// scripts/lib/ui_kit*.luau (the game-drawn UI kit) with its record backend:
// menus, rows, saving, submenus, dialogs, notices, styles and the sprite budget,
// driven by scripted input. The ui_kit examples must load and tick cleanly too.
bool ui_kit_tests()
{
    const auto examples_dir = std::filesystem::path(luau_examples_dir);
    const auto lib_src_dir = examples_dir.parent_path() / "lib";

    TempDir dir("ui-kit");
    CHECK(!dir.path.empty());
    std::error_code ec;
    CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);

    std::size_t libs = 0;
    for (const auto& entry : std::filesystem::directory_iterator(lib_src_dir, ec)) {
        const auto name = entry.path().filename().string();
        if (name.rfind("ui_kit", 0) != 0 || entry.path().extension() != ".luau")
            continue;
        std::string src;
        CHECK(read_file_text(entry.path(), src));
        std::ofstream out(dir.path / "lib" / name, std::ios::binary | std::ios::trunc);
        out.write(src.data(), static_cast<std::streamsize>(src.size()));
        CHECK(!!out);
        ++libs;
    }
    CHECK(libs >= 8u);

    std::size_t examples = 0;
    for (const auto& entry : std::filesystem::directory_iterator(examples_dir, ec)) {
        const auto name = entry.path().filename().string();
        if (name.rfind("ui_kit_", 0) != 0 || entry.path().extension() != ".luau")
            continue;
        std::string src;
        CHECK(read_file_text(entry.path(), src));
        CHECK(src.size() < 64u * 1024u);
        CHECK(dir.write(name.c_str(), src));
        ++examples;
    }
    CHECK(examples >= 7u);
    // Load the examples and check script together under the default folder limit.

    // One step a tick: a tick has an execution budget, and drawing a menu is
    // most of one.
    // A named constant: CHECK prints its argument, which would make the whole
    // script one string literal, past MSVC's limit of 16,380 bytes a literal.
    static const char* const ui_kit_script = R"(
        local UI = require("ui_kit")
        local Draw, Input = UI.draw, UI.input
        Draw.use("record")
        Draw.set_screen(1920, 1080)

        local plan = {}
        local function run(fn) table.insert(plan, { run = fn }) end
        local function idle() table.insert(plan, { held = {} }) end
        local function press(action)
            table.insert(plan, { held = { [action] = true } })
            idle()
        end

        local picked, toggled, level, mode = 0, nil, nil, nil
        local m, sub, again = nil, nil, nil
        local answer, index, name = nil, nil, nil
        local heard = {}

        run(function()
            -- Text measures grow with the text.
            local short, long = Draw.measure("Hello", 24), Draw.measure("Hello Hello", 24)
            assert(short > 0 and long > short)
            -- The game's faces: plain rows, condensed titles, heavy hints.
            local plain = Draw.measure("SETTINGS", 24, "plain")
            local cond = Draw.measure("SETTINGS", 24, "condensed")
            local heavy = Draw.measure("SETTINGS", 24, "heavy")
            assert(cond < plain * 0.95, "condensed " .. cond .. " vs plain " .. plain)
            assert(heavy < plain * 0.95, "heavy " .. heavy .. " vs plain " .. plain)
            assert(Draw.measure("SETTINGS", 24, true) == Draw.measure("SETTINGS", 24, "bold"))
            assert(Draw.measure("SETTINGS", 24) == plain)
            Draw.begin_frame()
            local before = #Draw.state.record
            Draw.text("AB", 0, 0, { size = 24, face = "condensed" })
            local a = Draw.state.record[before + 1]
            Draw.text("AB", 0, 0, { size = 24 })
            local b = Draw.state.record[before + 3]
            assert(a and b and (a[12] ~= b[12] or a[13] ~= b[13]), "condensed glyphs come from their own atlas rects")
            Draw.end_frame()
            -- Named images: atlas icons (stand-ins in the kit's own atlas), drawn buttons.
            local KitFont = require("ui_kit_font")
            assert(Draw.has_icon("lock") and Draw.has_icon("arrow_right") and Draw.has_icon("btn_a"))
            assert(not Draw.has_icon("no_such_icon"))
            Draw.begin_frame()
            before = #Draw.state.record
            assert(Draw.icon("lock", 10, 20, 32, 32))
            local p = Draw.state.record[before + 1]
            local r = KitFont.icons.lock
            assert(p and p[1] == "icon" and math.abs(p[12] - r[1] / KitFont.width) < 1e-6
                and math.abs(p[13] - r[2] / KitFont.height) < 1e-6, "lock comes from its atlas rect")
            before = #Draw.state.record
            assert(Draw.icon("btn_a", 0, 0, 26, 26))
            assert(#Draw.state.record - before >= 2, "a button is a disc and its letter")
            assert(not Draw.icon("no_such_icon", 0, 0, 10, 10))
            -- The game's button names (d-pad and stick directions) all draw; LB keeps
            -- its own shape: as wide as A, 0.6 as tall.
            assert(Draw.has_icon("btn_dpad_down") and Draw.has_icon("btn_rs_up") and Draw.has_icon("btn_l3"))
            assert(Draw.icon("btn_dpad_down", 0, 0, 30, 30), "a d-pad direction draws")
            local bw, bh = Draw.button_size("btn_lb", 30)
            assert(bw == 30 and bh > 17 and bh < 19.5, "LB is as wide as A and about 0.6 as tall")
            bw, bh = Draw.button_size("btn_a", 30)
            assert(bw == 30 and bh == 30, "A is round")
            Draw.end_frame()
        end)
        run(function()
            sub = UI.menu("Sub", { { "Inner", function() picked += 10 end } })
            m = UI.menu("Test", {
                { "Pick", function() picked += 1 end },
                UI.toggle("Flag", false, function(on) toggled = on end, { id = "flag" }),
                UI.slider("Level", { min = 0, max = 10, step = 2, value = 4, id = "level" }, function(v) level = v end),
                UI.choice("Mode", { "A", "B", "C" }, 1, function(text) mode = text end, { id = "mode" }),
                UI.submenu("More", sub),
                { "Off", function() picked += 100 end, disabled = true },
            }, { save = "kit_test" })
            assert(not UI.busy())
            m:open()
        end)
        idle()
        run(function()
            assert(UI.is_open(m) and UI.busy())
            local drawn = Draw.count()
            assert(drawn > 20 and drawn < 360, "menu pieces: " .. drawn)
        end)
        press("accept")
        run(function() assert(picked == 1) end)
        press("down")
        press("accept")
        run(function()
            assert(toggled == true and m:value("flag") == true)
            assert(vise.storage.get("ui_kit:kit_test:flag") == true)
        end)
        press("down")
        press("right")
        run(function() assert(level == 6 and m:value("level") == 6) end)
        press("down")
        press("left")
        run(function() assert(mode == "C", "choices wrap") end)
        press("down")
        press("accept")
        run(function() assert(UI.is_open(sub) and UI.is_open(m), "a menu counts as open while its submenu is") end)
        press("accept")
        run(function() assert(picked == 11) end)
        press("back")
        run(function() assert(UI.is_open(m) and not UI.is_open(sub)) end)
        press("down")
        press("accept")
        run(function() assert(picked == 11, "a disabled row does nothing") end)
        press("back")
        run(function()
            assert(not UI.is_open(m) and not UI.busy())
            -- Saved values come back in a new menu with the same save name.
            again = UI.menu("Again", {
                UI.toggle("Flag", false, nil, { id = "flag" }),
                UI.slider("Level", { min = 0, max = 10, step = 2, value = 0, id = "level" }),
                UI.choice("Mode", { "A", "B", "C" }, 1, nil, { id = "mode" }),
            }, { save = "kit_test" })
            assert(again:value("flag") == true and again:value("level") == 6 and again:value("mode") == "C")
        end)
        -- A row on_open hides gives up the highlight, and A does not run it.
        local hid, ran_hidden, ran_shown = nil, false, false
        run(function()
            hid = UI.menu("Hide", {
                UI.action("Gone", function() ran_hidden = true end, { id = "gone" }),
                UI.action("Here", function() ran_shown = true end),
            }, { on_open = function(menu) menu:get("gone").hidden = true end })
            hid:open()
        end)
        idle()
        press("accept")
        run(function()
            assert(not ran_hidden and ran_shown, "A runs the first row that is shown")
            UI.close_all()
        end)
        -- The game's full-screen alert, confirm and choose as alerts, and the
        -- in-world pieces, which are the game's own (the kit draws none).
        local alert, closed_with = nil, nil
        run(function()
            UI.close_all()
            alert = UI.alert({ title = "No network connection", body = "We couldn't connect.",
                on_close = function(a) closed_with = a end })
        end)
        idle()
        run(function()
            assert(UI.busy() and UI.is_open(alert), "an alert takes the controls")
            assert(alert.drawn.title == "NO NETWORK CONNECTION" and alert.drawn.lines == 1,
                tostring(alert.drawn.title) .. " " .. tostring(alert.drawn.lines))
            assert(alert.drawn.hints == 1, "one hint: GOT IT")
        end)
        press("back")
        run(function() assert(UI.is_open(alert) and closed_with == nil, "B does nothing without a B hint") end)
        press("accept")
        run(function()
            assert(not UI.busy() and closed_with == "accept", "A closes it: " .. tostring(closed_with))
            UI.confirm("Sell?", "The car goes for good.", function(yes) answer = yes end)
        end)
        idle()
        press("accept")
        run(function()
            assert(answer == true and not UI.busy(), "A says yes")
            UI.confirm("Sell?", "The car goes for good.", function(yes) answer = yes end)
        end)
        idle()
        press("back")
        run(function()
            assert(answer == false and not UI.busy(), "B says no")
            UI.choose("Where?", "Pick one.", { "X", "Y", "Z" }, function(i, n) index, name = i, n end)
        end)
        idle()
        press("alt")
        run(function()
            assert(index == 2 and name == "Y", "X picks the second: " .. tostring(index))
            assert(not pcall(UI.choose, "Where?", "Pick one.", { "1", "2", "3", "4" }, function() end),
                "four options are more than the game's buttons")
            UI.choose("Where?", "Pick one.", { "X", "Y" }, function(i, n) index, name = i, n end)
        end)
        idle()
        press("back")
        run(function()
            assert(index == nil and name == nil and not UI.busy(), "B picks nothing")
            local asked = {}
            UI.hooks.notice = function(kind, title, body, picture, seconds, answers)
                table.insert(asked, { kind, title, body, seconds })
                return 7
            end
            Draw.begin_frame()
            local before = Draw.count()
            local id = UI.notify("Saved.", { seconds = 3 })
            assert(id == 7 and Draw.count() == before, "a notice is the game's: nothing drawn")
            assert(#asked == 1 and asked[1][1] == "tip" and asked[1][3] == "Saved." and asked[1][4] == 3)
            UI.notify("Body", { title = "Title" })
            assert(asked[2][1] == "card" and asked[2][2] == "Title" and asked[2][3] == "Body")
            UI.band({ title = "Warning", body = "Leaving the area." })
            assert(asked[3][1] == "choice" and asked[3][2] == "Warning" and asked[3][3] == "Leaving the area.")
            assert(Draw.count() == before)
            Draw.end_frame()
            UI.hooks.notice = function() return false, "game ui bridge unavailable" end
            local ok, why = UI.notify("No bridge")
            assert(ok == false and why == "game ui bridge unavailable")
            UI.hooks.notice = nil
            -- The game's list menu needs the game: without its natives it says so.
            local l, why2 = UI.list({ rows = { "A", "B" }, on_select = function() end })
            assert(l == false and type(why2) == "string", tostring(why2))
        end)
        idle()
        -- The game's pause look: a pause screen asks for the world's blur while
        -- it is open; moves, picks and going back ask for the menu sounds.
        local blurs, sounds, bp = {}, {}, nil
        run(function()
            UI.close_all()
            UI.hooks.blur = function(on)
                table.insert(blurs, on)
                return true
            end
            UI.hooks.sound = function(name) table.insert(sounds, name) end
            bp = UI.menu("Blur", { UI.action("One"), UI.action("Two") })
            bp:open()
        end)
        idle()
        run(function()
            assert(#blurs == 1 and blurs[1] == true, "a pause screen asks for the blur: " .. #blurs)
        end)
        press("down")
        run(function() assert(sounds[#sounds] == "nav", "a move plays nav: " .. tostring(sounds[#sounds])) end)
        press("back")
        run(function()
            assert(not UI.is_open(bp), "B closes it")
            assert(#blurs == 2 and blurs[2] == false, "closing lets the blur go: " .. #blurs)
            assert(sounds[#sounds] == "back", "going back plays back: " .. tostring(sounds[#sounds]))
            -- an alert covers the world: no blur asked for
            UI.alert({ title = "T", body = "B" })
        end)
        idle()
        run(function()
            assert(blurs[#blurs] == false and #blurs <= 3, "an alert keeps the blur off")
            UI.close_all()
            UI.hooks.blur, UI.hooks.sound = nil, nil
        end)
        idle()
        -- A key can run a function too (the game's own list has no screen to open)
        local fired = 0
        run(function()
            UI.close_all()
            UI.open_with(function() fired += 1 end, { key = "F1" })
        end)
        press("combo:bind1")
        run(function()
            assert(fired == 1, "the bound function ran: " .. fired)
            assert(not UI.busy(), "a bound function takes no controls")
        end)
        idle()
        -- The game's pause screens.
        local Look = require("ui_kit_look")
        local home, game_page = nil, nil
        run(function()
            -- Text is placed by its cap height, as measured on the game's screens.
            local s = Draw.cap_size(17.6, "plain")
            assert(math.abs(Draw.cap_height(s, "plain") - 17.6) < 0.5, "cap size")
            local rows = {}
            for i = 1, 6 do
                table.insert(rows, UI.action("Row " .. i, nil, { icon = "menu_map" }))
            end
            home = UI.pause({ rows = rows })
            UI.close_all()
            home:open()
        end)
        idle()
        run(function()
            assert(home.drawn.logo and not home.drawn.title, "the home shows the logo, no title")
            assert(math.abs(home.drawn.bar_y - Look.pause.bar_y(1, true)) < 0.01, "highlight on row 1")
        end)
        press("down")
        run(function()
            assert(home.selected == 2 and math.abs(home.drawn.bar_y - Look.pause.bar_y(2, true)) < 0.01)
        end)
        for _ = 1, 5 do
            press("down")
        end
        run(function() assert(home.selected == 1, "the game's pause list wraps") end)
        press("back")
        run(function()
            assert(not UI.is_open(home), "B closes the home")
            game_page = UI.menu("Game", { UI.action("Save Game", function() error("boom") end), UI.action("Load Game") })
            game_page:open()
        end)
        idle()
        run(function() assert(game_page.drawn.title and not game_page.drawn.logo, "a sub-page has its title, no logo") end)
        press("accept")
        run(function()
            assert(UI.is_open(game_page), "a row that errors leaves the screen open")
            -- Two scripts open in one tick: the other one's announcement, then ours.
            UI.close_all()
            vise.events.emit("vise.ui_kit.focus", { owner = "a script that ticked first" })
            home:open()
        end)
        idle()
        run(function()
            assert(UI.is_open(home), "the newest of two opened in one tick stays")
            UI.close_all()
        end)
        local announced = 0
        run(function()
            vise.events.on("vise.ui_kit.focus", function(p)
                if p.owner ~= "the other mod" then announced += 1 end
            end)
            UI.confirm("Sure?", "", function() home:open() end) -- "no" goes back to the menu
        end)
        idle()
        run(function()
            announced = 0
            vise.events.emit("vise.ui_kit.focus", { owner = "the other mod" })
        end)
        idle()
        run(function()
            assert(not UI.busy(), "the other mod has the controls")
            assert(announced == 0, "a menu opened while giving up focus took it back")
        end)
        run(function()
            -- Measure each candidate before drawing the visible rows in one tick.
            Draw.begin_frame()
            for row = 1, 24 do
                local width = Draw.measure(string.rep("Settings ", 32), 20)
                Draw.text("Settings " .. row, width / 100, row * 24, { size = 20 })
            end
            local drawn = Draw.count()
            Draw.text("DONE", 0, 620, { size = 20 })
            assert(drawn >= 230 and Draw.count() == drawn + 4, "dense draw stopped early")
            Draw.end_frame()
        end)
    )"
    R"(
        local wordy = nil
        run(function()
            -- A description far longer than the screen can show.
            wordy = UI.page({ title = "Settings", tabs = { { name = "One", rows = {
                UI.action("Long", nil, { desc = string.rep("words and more words ", 100) }),
            } } } })
            wordy:open()
        end)
        idle()
        idle()
        run(function()
            assert(UI.is_open(wordy), "a long description must not stop the page")
            UI.close_all()
        end)
        local page, thumb = nil, 0
        run(function()
            -- The purple page: tabs (LB/RB), headings, value rows, a 40-row tab.
            local long = {}
            for i = 1, 40 do
                table.insert(long, UI.action("Item " .. i))
            end
            page = UI.page({
                title = "Settings",
                tabs = {
                    { name = "Gameplay", rows = {
                        UI.header("Combat"),
)" R"(                        UI.choice("A row label far too long to fit beside its value in the list at all",
                            { "Camera & Movement", "Camera" }),
                        UI.slider("Aim Assist Strength", { min = 0, max = 4, step = 1, value = 2, key = "ui_kit_test:aim" }),
                        UI.toggle("Shooting Assist", true),
                    } },
                    { name = "Long", rows = long },
                    { name = "Audio", rows = { UI.header("Setup"), UI.toggle("Mono Audio", false) } },
                },
            })
            UI.close_all()
            page:open()
        end)
        idle()
        run(function()
            assert(UI.is_open(page) and page.tab == 1 and page.drawn.tab == 1, "the page opens on its first tab")
            assert(page:list().selected == 2, "the highlight starts on the first row, under the heading")
            local d = page.drawn
            assert(d.label_end ~= nil and d.value_left ~= nil, "the long row was drawn")
            assert(d.label_end <= d.value_left, "a long label is cut before its value: " .. d.label_end .. " > " .. d.value_left)
        end)
        press("down")
        press("right")
        run(function()
            local r = page:list():current()
            assert(r.kind == "slider" and r.value == 3, "Right moves a slider")
            assert(vise.storage.get("ui_kit_test:aim") == 3, "a slider saves under its key")
        end)
        press("left")
        run(function()
            assert(page:list():current().value == 2 and vise.storage.get("ui_kit_test:aim") == 2, "Left moves it back")
        end)
        press("tab_right")
        run(function()
            assert(page.tab == 2 and page:list().selected == 1, "RB: the next tab, highlight on its first row")
            assert(page.drawn.counter == "1 / 40", tostring(page.drawn.counter))
            thumb = page.drawn.thumb_y
            assert(thumb ~= nil, "a 40-row tab has a scroll bar")
        end)
        for _ = 1, 20 do
            press("down")
        end
        run(function()
            assert(page.drawn.counter == "21 / 40", tostring(page.drawn.counter))
            assert(page.drawn.thumb_y > thumb, "the scroll bar's thumb moves down")
        end)
        press("tab_left")
        press("tab_left")
        run(function()
            assert(page.tab == 3 and page:list().selected == 2, "LB wraps to the last tab, highlight on its first row")
        end)
        press("back")
        run(function()
            assert(not UI.is_open(page), "B closes the page")
            page:open()
        end)
        idle()
        run(function()
            assert(page.drawn.tab == 3, "it opens again where it was")
            UI.close_all()
        end)
        local map, picked = nil, nil
        run(function()
            -- The map-section look: tab names in a top bar; a tab of picture
            -- cards, a sheet of stats and a filtered log.
            local cards = {}
            for i = 1, 12 do
                table.insert(cards, { label = "Card " .. i, image = "lock",
                    on_select = function(c) picked = c.label end })
            end
            local stats = {}
            for i = 1, 16 do
                table.insert(stats, { label = "Stat " .. i, value = tostring(i) })
            end
            map = UI.page({
                bar = "top",
                tabs = {
                    { name = "Jason", sheet = { title = "Jason Duval", rows = stats } },
                    { name = "Brief", filters = { "All", "Dialogue", "Help Text" }, rows = {
                        { text = "One", filter = "Dialogue" },
                        { text = "Two", filter = "Help Text" },
                        { text = "Three", filter = "Dialogue" },
                    } },
                    { name = "Progress", cards = cards },
                },
            })
            UI.close_all()
            map:open()
            map:set_tab(3)
        end)
        idle()
        run(function()
            assert(map.drawn.tab == 3 and map.drawn.counter == "1 / 12", tostring(map.drawn.counter))
        end)
        press("right")
        run(function()
            assert(map.drawn.counter == "2 / 12", "Right picks the next card: " .. tostring(map.drawn.counter))
        end)
        press("left")
        run(function()
            assert(map.drawn.counter == "1 / 12", "Left goes back: " .. tostring(map.drawn.counter))
        end)
        for _ = 1, 6 do
            press("right")
        end
        run(function()
            local d = map.drawn
            assert(d.counter == "7 / 12", tostring(d.counter))
            assert(d.card_x >= 0 and d.card_x + d.card_w <= Draw.width(), "the picked card scrolls into view: " .. d.card_x)
        end)
        press("accept")
        run(function()
            assert(picked == "Card 7", "A calls the card's on_select: " .. tostring(picked))
        end)
        press("tab_right")
        run(function()
            assert(map.tab == 1 and map.drawn.sheet_first == 1, "RB wraps to the sheet, at its top")
        end)
        press("down")
        run(function()
            assert(map.drawn.sheet_first == 2, "Down scrolls the sheet: " .. tostring(map.drawn.sheet_first))
        end)
        press("tab_right")
        run(function()
            assert(map.tab == 2 and map.drawn.entries == 3, "the log shows every entry under All: " .. tostring(map.drawn.entries))
        end)
        press("down")
        run(function()
            assert(map.drawn.entries == 2, "Dialogue shows its own two: " .. tostring(map.drawn.entries))
        end)
        press("back")
        run(function()
            assert(not UI.is_open(map), "B closes the page")
            map:open()
        end)
        idle()
        run(function()
            UI.close_all()
        end)
        run(function()
            assert(not UI.busy() and Draw.count() > 0)
            -- Opening a menu tells the kit in every other script...
            vise.events.on("vise.ui_kit.focus", function(p) table.insert(heard, p) end)
            again:open()
            assert(#heard == 1 and type(heard[1]) == "table" and type(heard[1].owner) == "string")
            -- ...and another script's menu opening closes ours on our next tick.
            vise.events.emit("vise.ui_kit.focus", { owner = "another script" })
            assert(UI.busy(), "closes on the next tick, not inside the event")
        end)
        idle()
        run(function()
            assert(not UI.busy() and not UI.is_open(again), "another script's menu took over")
            -- Our own announcement never closes our own menu.
            again:open()
            vise.events.emit("vise.ui_kit.focus", heard[1])
        end)
        idle()
        run(function()
            assert(UI.is_open(again), "our own menu stays")
            UI.close_all()
            vise.log("UI_KIT_OK")
        end)
        -- Ready-made HUD pieces in the game's look: drawn every tick without
        -- taking the controls, hidden under a screen (a hold prompt reads its button).
        run(function()
            UI.close_all()
            Input.set_test({})
            local function rect_w(w)
                for _, p in ipairs(Draw.state.record) do
                    if p[1] == "rect" and math.abs(p[4] - w) < 0.01 then
                        return true
                    end
                end
                return false
            end
            -- a bar: the fill is that part of the track, never more than all of it
            Draw.begin_frame()
            local bh = UI.bar(100, 100, 300, 0.5, { label = "Fuel", value = "50%" })
            assert(bh > 0 and rect_w(150), "half a bar")
            UI.bar(100, 200, 300, 1.7)
            assert(rect_w(300) and not rect_w(510), "a bar stops at full")
            Draw.end_frame()
            -- a panel: drawn every tick, as tall as its lines, hidden on request
            local p = UI.panel({ title = "Delivery", value = "2 / 5", lines = { "Pick up at the docks", "Cash on drop" } })
            UI.tick(1 / 60)
            assert(#Draw.state.record > 0, "the panel draws")
            local below_cash = false
            for _, r in ipairs(Draw.state.record) do
                below_cash = below_cash or (r[1] == "rect" and r[3] == 56 + 64 and r[4] == 520)
            end
            assert(below_cash, "top right: under the game's money")
            local _, h2 = p:size()
            p:set({ lines = { "Pick up at the docks" } })
            local _, h1 = p:size()
            assert(h1 < h2, "fewer lines, a shorter panel")
            p:set({ meter = { 0.5, "Cargo", "50%" } })
            local _, hm = p:size()
            UI.tick(1 / 60)
            assert(hm > h1 and rect_w(230), "a meter under the lines: half of the inner width")
            p:hide()
            UI.tick(1 / 60)
            assert(#Draw.state.record == 0, "a hidden panel draws nothing")
            p:remove()
            -- a checklist's items can start failed
            local failed = UI.checklist({ items = { { "Gone", false }, { "Done", true }, "To do" } })
            assert(failed.items[1].state == false and failed.items[2].state == true and failed.items[3].state == nil,
                "false in the list is failed: " .. tostring(failed.items[1].state))
            failed:remove()
            -- a page with one tab shows no LB / RB: they have nothing to switch to
            local function bumpers(tabs)
                local G = UI.look.page
                local one = UI.page({ title = "One", tabs = tabs })
                one:open()
                Draw.begin_frame()
                one:draw(true)
                local n = 0
                for _, q in ipairs(Draw.state.record) do
                    if math.abs(q[2] - G.lb_x) < 0.5 and math.abs(q[3] - G.pill_y) < 0.5 then
                        n += 1
                    end
                end
                UI.close_all()
                return n
            end
            assert(bumpers({ { name = "Only", rows = { UI.action("Row") } } }) == 0, "one tab: no LB")
            assert(bumpers({ { name = "A", rows = { UI.action("Row") } }, { name = "B", rows = {} } }) > 0, "two tabs: LB")
            -- a meter with its fields named works too
            local named = UI.panel({ title = "Named", meter = { fraction = 0.25, label = "Cargo" } })
            UI.tick(1 / 60)
            assert(rect_w(115), "named: a quarter of the inner width")
            named:remove()
            -- a timer counts down, says once that it ran out, and pauses
            local done = 0
            local t = UI.timer(1, { label = "Time Left", on_done = function() done += 1 end })
            for _ = 1, 3 do UI.tick(0.25) end
            assert(t:text() == "0:01", "a part second left shows as one: " .. t:text())
            for _ = 1, 3 do UI.tick(0.25) end
            assert(t.left == 0 and done == 1 and t:text() == "0:00", "ran out once")
            t:set(75)
            assert(t:text() == "1:15", t:text())
            t:pause()
            UI.tick(0.25)
            assert(t.left == 75, "a paused timer keeps its time")
            t:remove()
            -- an objective shows for its time, then fades out
            local o = UI.objective("Take the car to the **garage**.", { time = 1 })
            UI.tick(0.25)
            assert(#Draw.state.record > 0 and o:showing(), "the objective shows")
            for _ = 1, 6 do UI.tick(0.25) end
            assert(not o:showing() and #Draw.state.record == 0, "and goes after its time")
            o:remove()
        end)
        run(function()
            -- a hold prompt fires once its button is held long enough, once a hold
            local fired = 0
            local hp = UI.hold("extra", "Hold to Sell", { time = 0.5, on_done = function() fired += 1 end })
            Input.set_test({ extra = true })
            UI.tick(0.25)
            assert(fired == 0 and hp.progress > 0 and hp.progress < 1, "filling")
            UI.tick(0.25)
            UI.tick(0.25)
            assert(fired == 1, "fired once while held: " .. fired)
            Input.set_test({})
            UI.tick(0.25)
            assert(hp.progress == 0, "let go: empty again")
            -- a screen on top has the controls: the prompt waits
            local mm = UI.menu("Hold Test", { UI.action("Row") })
            mm:open()
            Input.set_test({ extra = true })
            UI.tick(0.25)
            UI.tick(0.25)
            UI.tick(0.25)
            assert(fired == 1 and hp.progress == 0, "no progress under a screen")
            UI.close_all()
            hp:remove()
            Input.set_test({})
            vise.log("UI_KIT_PIECES_OK")
        end)
        run(function()
            -- a label over a person or a place, with its distance; nothing off screen or too far
            UI.hooks.world_to_screen = function(x, _y, _z)
                if x > 100 then
                    return nil, nil
                end
                return 0.5, 0.25
            end
            UI.hooks.entity_pos = function(_h) return 1, 2, 3 end
            UI.hooks.player_pos = function() return 1, 2, -7 end
            local lb = UI.label(7, "Target", { distance = true })
            UI.tick(1 / 60)
            local mid = false
            for _, r in ipairs(Draw.state.record) do
                mid = mid or (r[1] == "rect" and math.abs(r[2] + r[4] / 2 - Draw.width() / 2) < 0.01 and r[3] < 270)
            end
            assert(mid and lb.detail == "10 m", "centred over the point, its distance under it: " .. tostring(lb.detail))
            lb:set({ max_distance = 5 })
            UI.tick(1 / 60)
            assert(#Draw.state.record == 0, "too far: not drawn")
            lb:remove()
            local off = UI.label({ 200, 0, 0 }, "Behind You")
            UI.tick(1 / 60)
            assert(#Draw.state.record == 0, "off screen: not drawn")
            off:remove()
            UI.hooks.world_to_screen, UI.hooks.entity_pos, UI.hooks.player_pos = nil, nil, nil
            -- a busy spinner with its words
            local sp = UI.spinner("Saving")
            UI.tick(0.25)
            assert(#Draw.state.record >= 9, "dots and words")
            sp:set("Loading")
            sp:hide()
            UI.tick(0.25)
            assert(#Draw.state.record == 0, "hidden")
            sp:remove()
            -- a checklist: ticked, failed, added
            local cl = UI.checklist({ title = "Jobs", items = { "Find the van", "Drive to the docks", "Drop the cargo" } })
            UI.tick(1 / 60)
            assert(#Draw.state.record > 0, "the checklist draws")
            local _, h3 = cl:size()
            cl:check(1)
            cl:check(3, false)
            assert(cl.items[1].state == true and cl.items[2].state == nil and cl.items[3].state == false)
            cl:add("Get paid")
            local _, h4 = cl:size()
            assert(h4 > h3, "one more row")
)" R"(            UI.tick(1 / 60)
            cl:remove()
            -- subtitles: in turn, each for its time; long words wrap
            local sub = UI.subtitles()
            sub:say("Lucia", "Get in the car.", 1)
            sub:say(nil, "Second line.", 1)
            UI.tick(0.25)
            assert(sub:current() == "Get in the car." and #Draw.state.record > 0, "the first line")
            for _ = 1, 4 do UI.tick(0.25) end
            assert(sub:current() == "Second line.", "then the next: " .. tostring(sub:current()))
            for _ = 1, 4 do UI.tick(0.25) end
            assert(sub:current() == nil and #Draw.state.record == 0, "then nothing")
            sub:say("A", string.rep("words ", 60), 1)
            UI.tick(1 / 60)
            assert(sub:lines() >= 2, "a long line wraps")
            sub:remove()
            vise.log("UI_KIT_PIECES2_OK")
        end)
        -- One Mods menu for every script that uses the kit: each registers its
        -- screens, one script hosts the list, and picking another script's row
        -- asks that script to open it.
        local mine, hub, asked, listed = nil, nil, nil, 0
        run(function()
            vise.events.on("vise.ui_kit.mods", function(p)
                if type(p) == "table" and p.kind == "open" then
                    asked = p
                end
            end)
            mine = UI.menu("Mine", { UI.action("Row") })
            -- "!" sorts first: the example scripts beside this one list theirs too
            UI.register("!Test Mod", mine, { desc = "A test mod." })
            vise.events.emit("vise.ui_kit.mods", { kind = "add", owner = "~another script", name = "!Other Mod", desc = "Someone else's." })
        end)
        idle()
        run(function()
            local names = UI.mods()
            listed = #names
            assert(names[1] == "!Other Mod" and names[2] == "!Test Mod", "both listed, by name")
            hub = UI.open_mods()
            assert(hub ~= nil and UI.is_open(hub), "this script hosts the list")
        end)
        press("accept")
        idle()
        run(function()
            assert(asked ~= nil and asked.owner == "~another script" and asked.name == "!Other Mod", "the other script is asked")
        end)
        press("down")
        press("accept")
        run(function()
            assert(UI.is_open(mine), "our own opens over the list")
        end)
        press("back")
        run(function()
            assert(UI.is_open(hub) and not UI.is_open(mine), "back: the list again")
            UI.close_all()
            vise.events.emit("vise.ui_kit.mods", { kind = "bye", owner = "~another script" })
        end)
        idle()
        run(function()
            assert(#UI.mods() == listed - 1, "a script that unloads leaves the list")
        end)
        -- a quick-pick wheel: the D-pad or stick points, A picks, B closes
        local wheel, wheel_pick = nil, nil
        run(function()
            wheel = UI.wheel({ "Map", "Phone", "Camera", "Radio", "Car", "Wave", "Whistle", "Call" },
                function(i) wheel_pick = i end)
            UI.focus(wheel)
        end)
        table.insert(plan, { held = { up = true, right = true } })
        run(function()
            assert(wheel.selected == 2, "up and right: the second, at 45 degrees: " .. tostring(wheel.selected))
        end)
        table.insert(plan, { held = { left = true } })
        run(function()
            assert(wheel.selected == 7, "left: the seventh")
        end)
        table.insert(plan, { held = { left = true, accept = true } })
        idle()
        run(function()
            assert(wheel_pick == 7 and not UI.is_open(wheel), "A picks it and closes")
        end)
        -- an on-screen keyboard: D-pad and A type, X deletes, Y is done
        local kb, typed = nil, nil
        run(function()
            kb = UI.keyboard({ title = "Name Your Car", on_done = function(t) typed = t end })
            UI.focus(kb)
        end)
        press("accept")
        press("right")
        press("accept")
        run(function()
            assert(kb.value == "Qw", "the first letter a capital: " .. kb.value)
        end)
        press("alt")
        run(function()
            assert(kb.value == "Q")
            kb:type("uick")
        end)
        press("extra")
        run(function()
            assert(typed == "Quick" and not UI.is_open(kb), "done: " .. tostring(typed))
            local n = UI.keyboard({ numeric = true, max = 3 })
            n:type("12a345")
            assert(n.value == "123", "numbers only, three at most: " .. n.value)
            assert(UI.keyboard({ value = "Coupe" }).value == "Coupe", "a starting value")
        end)
        -- a direction still held from the screen before (the stick pointing at
        -- the wheel's choice) must not repeat into the screen that opens
        -- (opened over another screen, as from the wheel over the Mods page)
        local kb2 = nil
        run(function()
            UI.focus(UI.menu("Under", { UI.action("Row") }))
            kb2 = UI.keyboard({})
        end)
        table.insert(plan, { held = { right = true } })
        run(function()
            UI.focus(kb2)
        end)
        for _ = 1, 50 do
            table.insert(plan, { held = { right = true } })
        end
        run(function()
            assert(kb2.col == 1, "a held key did not move it: " .. tostring(kb2.col))
        end)
        idle()
        press("right")
        run(function()
            assert(kb2.col == 2, "let go and pressed again, it moves")
            UI.close_all()
            vise.log("UI_KIT_MODS_OK")
        end)
        -- The game's look comes from the game while it runs: text and buttons
        -- from the atlas VISE builds from the game's files, pictures from the
        -- game's own texture sets, given back when the kit stops drawing them.
        run(function()
            UI.close_all()
            local GAME = "0x00000000000000AB"
            local TABS, CONTROLS = "0xF12C8D5E71C5119B", "0x75C5206AEF67001B"
            local atlas_asks, set_asks, released = 0, {}, {}
            Draw.hooks.game_atlas = function()
                atlas_asks += 1
                if atlas_asks == 1 then
                    return nil, "building"
                end
                return { key = GAME, name = "vise_ui_kit_game_atlas", hash = 4321, width = 2048, height = 256,
                    fonts = { { face = "plain", size = 30, line = 40, ascent = 31, descent = 9, pad = 2,
                        cap_top = 12, cap = 21, glyphs = { 65, 100, 0, 20, 44, -1, 20, 63, 130, 0, 18, 44, -1, 16 } } },
                    shapes = {}, icons = { btn_a = { 554, 1, 13, 13 }, lock = { 504, 0, 32, 32 } } }
            end
            Draw.hooks.texture_set = function(set)
                set_asks[set] = (set_asks[set] or 0) + 1
                return set_asks[set] >= 2
            end
            Draw.hooks.texture_set_release = function(set)
                released[set] = (released[set] or 0) + 1
                return true
            end

            -- While VISE builds the atlas: the kit's own glyphs; a picture whose
            -- set is loading: its stand-in, or false when the kit has none.
            Draw.begin_frame(1)
            assert(atlas_asks == 1 and Draw.font_source() == "kit", "asked once: " .. atlas_asks)
            Draw.text("A", 0, 0, { size = 30 })
            assert(Draw.state.record[1][10] ~= GAME, "kit glyphs while building")
            assert(Draw.icon("lock", 0, 0, 32, 32))
            assert(Draw.state.record[2][10] ~= CONTROLS, "the lock's stand-in first")
            assert(not Draw.icon("menu_map", 0, 0, 64, 64), "no stand-in for a tab picture")
            assert(#Draw.state.record == 2)
            Draw.begin_frame(0.5)
            assert(atlas_asks == 1, "at most once a second")
            Draw.begin_frame(0.5)
            assert(atlas_asks == 2 and Draw.font_source() == "game", "ready: " .. atlas_asks)
            Draw.text("A", 0, 0, { size = 30 })
            local g = Draw.state.record[1]
            assert(g[10] == GAME and g[11] == 4321 and math.abs(g[12] - 100 / 2048) < 1e-6, "the game's glyph")
            assert(Draw.icon("btn_a", 0, 0, 26, 26) and #Draw.state.record == 2 and Draw.state.record[2][10] == GAME,
                "a button is the game's own icon")
            assert(Draw.icon("menu_map", 0, 0, 64, 64))
            local p = Draw.state.record[3]
            assert(p[10] == TABS and p[11] == vise.joaat("index_map") and p[12] == 0 and p[15] == 1,
                "the tab picture from its set")
            assert(Draw.icon("lock", 0, 0, 32, 32) and Draw.state.record[4][10] == CONTROLS)
            assert(set_asks[TABS] == 2 and set_asks[CONTROLS] == 2)
            assert(Draw.icon_size("vi_logo") == 260, "a game picture's own size")

            -- A set not drawn for 10 s is given back, once; one still drawn is kept.
            Draw.begin_frame(5.5)
            Draw.icon("lock", 0, 0, 32, 32)
            Draw.begin_frame(5.5)
            Draw.icon("lock", 0, 0, 32, 32)
            assert(released[TABS] == 1 and released[CONTROLS] == nil, "tabs given back after 11 s unused")
            Draw.begin_frame(5.5)
            assert(released[TABS] == 1, "given back once")
            -- A temporary refusal must not lose the last hold or spin every frame.
            local attempts = 0
            Draw.hooks.texture_set_release = function(set)
                attempts += 1
                if attempts == 1 then return false, "unavailable" end
                return true
            end
            Draw.begin_frame(5.5)
            assert(attempts == 1)
            Draw.begin_frame(0.5)
            assert(attempts == 1)
            Draw.begin_frame(0.5)
            assert(attempts == 2, "retry the failed release")
            Draw.icon("lock", 0, 0, 32, 32)

            -- No keys or delayed releases from the old host survive a rebind.
            Draw.hooks.generation = function() return 100 end
            Draw.hooks.game_atlas = function() return nil, "building" end
            Draw.state.atlas_key = "stale"
            Draw.begin_frame(11)
            assert(Draw.state.atlas_key == nil and Draw.font_source() == "kit")
            assert(attempts == 2, "old holds belong to the old host")
            Draw.text("A", 0, 0, {size = 30})
            assert(Draw.state.record[1][10] ~= GAME)
            Draw.hooks.generation = nil
            Draw.hooks.game_atlas, Draw.hooks.texture_set, Draw.hooks.texture_set_release = nil, nil, nil
            vise.log("UI_KIT_LOOK_OK")
        end)

        vise.on_tick(function()
            local item = table.remove(plan, 1)
            if item == nil then
                return
            end
            if item.run ~= nil then
                item.run()
            else
                Input.set_test(item.held)
                UI.tick(1 / 60)
            end
        end)
    )";
    CHECK(dir.write("check_ui_kit.luau", ui_kit_script));

    Host host;
    CHECK(host.start());
    CHECK(host.watch(dir.path) == VISE_OK);
    CHECK(host.core.dispatch(0.0) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    for (int i = 0; i < 640; ++i)
        CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.reload_failures == 0u);
    CHECK(host.logs.tick_failures == 0u);
    CHECK(has_info(host.logs, "UI_KIT_OK"));
    CHECK(has_info(host.logs, "UI_KIT_LOOK_OK"));
    CHECK(has_info(host.logs, "UI_KIT_PIECES_OK"));
    CHECK(has_info(host.logs, "UI_KIT_PIECES2_OK"));
    CHECK(has_info(host.logs, "UI_KIT_MODS_OK"));
    // Without the game the kit still draws in its own look, and each script
    // drawing with it says why once (the examples run beside the check).
    const auto told = std::count(host.logs.infos.begin(), host.logs.infos.end(),
                                 std::string("ui_kit: the game's look is not ready (game ui bridge "
                                             "unavailable): the kit's own font and buttons for now"));
    CHECK(told >= 1 && told <= 16);
    host.plugin.stop();
    return true;
}

// A game UI table with only the kit atlas in it: the first call is still
// building, the second hands out a two-glyph atlas, later ones fail.
struct FakeAtlasBridge {
    vise_gameui_api_v1 api{};
    vise_gameui_glyph glyphs[2] = {{72u, 1u, 2u, 3u, 4u, -1, 5}, {73u, 6u, 7u, 8u, 9u, 0, 10}};
    vise_gameui_atlas_font font{};
    vise_gameui_atlas_rect shape{"white", 0u, 0u, 8u, 8u};
    vise_gameui_atlas_rect icon{"btn_a", 10u, 11u, 12u, 13u};
    vise_gameui_atlas atlas{};
    int calls = 0;
};

vise_status_t VISE_CALL fake_game_atlas(void* ctx, const vise_gameui_atlas** out, const char** reason)
{
    auto& fake = *static_cast<FakeAtlasBridge*>(ctx);
    ++fake.calls;
    *out = nullptr;
    *reason = nullptr;
    if (fake.calls == 1) {
        *reason = "building";
        return VISE_OK;
    }
    if (fake.calls == 2) {
        *out = &fake.atlas;
        return VISE_OK;
    }
    *reason = "the game has no archive scaleform_fontlib.rpf open (looked at 12)";
    return VISE_ERR_NOT_FOUND;
}

// Texture sets: 0x1111 loads on the second ask, 0x2222 is unknown, 0x3333
// finds every hold taken; 0x1111 can be given back once. 0x4444 is shared by
// two scripts and loaded at once.
struct FakeSetBridge {
    int asks = 0;
    int releases = 0;
    int shared_asks = 0;
    int shared_releases = 0;
    bool refuse_release = false;
};
FakeSetBridge g_fake_sets;

vise_status_t VISE_CALL fake_texture_set_request(void*, uint64_t key, int32_t* out_loaded)
{
    *out_loaded = 0;
    if (key == 0x4444u) {
        ++g_fake_sets.shared_asks;
        *out_loaded = 1;
        return VISE_OK;
    }
    if (key == 0x1111u) {
        *out_loaded = ++g_fake_sets.asks >= 2 ? 1 : 0;
        return VISE_OK;
    }
    return key == 0x3333u ? VISE_ERR_OUT_OF_MEMORY : VISE_ERR_NOT_FOUND;
}

vise_status_t VISE_CALL fake_texture_set_release(void*, uint64_t key)
{
    if (key == 0x4444u) {
        if (g_fake_sets.refuse_release) {
            g_fake_sets.refuse_release = false;
            return VISE_ERR_UNAVAILABLE;
        }
        ++g_fake_sets.shared_releases;
        return VISE_OK;
    }
    if (key != 0x1111u || g_fake_sets.releases > 0)
        return VISE_ERR_NOT_FOUND;
    ++g_fake_sets.releases;
    return VISE_OK;
}

bool gameui_atlas_tests()
{
    FakeAtlasBridge fake;
    fake.font.face = "plain";
    fake.font.size = 30u;
    fake.font.line = 40;
    fake.font.ascent = 31;
    fake.font.descent = 9;
    fake.font.pad = 2;
    fake.font.cap_top = 12;
    fake.font.cap = 21;
    fake.font.glyph_count = 2u;
    fake.font.glyphs = fake.glyphs;
    fake.atlas.key = 0xDEADBEEFull;
    fake.atlas.texture_hash = 0x1234ABCDu;
    fake.atlas.width = 2048u;
    fake.atlas.height = 256u;
    fake.atlas.font_count = 1u;
    fake.atlas.fonts = &fake.font;
    fake.atlas.shape_count = 1u;
    fake.atlas.shapes = &fake.shape;
    fake.atlas.icon_count = 1u;
    fake.atlas.icons = &fake.icon;
    fake.api.size = sizeof(vise_gameui_api_v1);
    fake.api.version = VISE_GAMEUI_API_VERSION;
    fake.api.ctx = &fake;
    fake.api.game_atlas = &fake_game_atlas;
    fake.api.texture_set_request = &fake_texture_set_request;
    fake.api.texture_set_release = &fake_texture_set_release;
    g_fake_sets = {};

    TempDir dir("gameui-atlas");
    CHECK(!dir.path.empty());
    CHECK(dir.write("check_atlas.luau", R"(
        local step = 0
        vise.on_tick(function()
            step += 1
            local a, why = vise.gameui.game_atlas()
            if step == 1 then
                assert(a == nil and why == "building", "first call: " .. tostring(why))
            elseif step == 2 then
                assert(a ~= nil and why == nil, tostring(why))
                assert(a.key == "0x00000000DEADBEEF", a.key)
                assert(a.name == "vise_ui_kit_game_atlas")
                assert(a.hash == 0x1234ABCD and a.width == 2048 and a.height == 256)
                local f = a.fonts[1]
                assert(#a.fonts == 1 and f.face == "plain" and f.size == 30 and f.line == 40)
                assert(f.ascent == 31 and f.descent == 9 and f.pad == 2 and f.cap_top == 12 and f.cap == 21)
                assert(#f.glyphs == 14, "glyphs are flat, 7 numbers each")
                assert(f.glyphs[1] == 72 and f.glyphs[6] == -1 and f.glyphs[7] == 5)
                assert(f.glyphs[8] == 73 and f.glyphs[14] == 10)
                local b = a.icons.btn_a
                assert(#b == 4 and b[1] == 10 and b[2] == 11 and b[3] == 12 and b[4] == 13)
                assert(a.shapes.white[3] == 8 and a.shapes.white[4] == 8)
                vise.log("ATLAS_OK")
            elseif step == 3 then
                assert(a == nil and why ~= nil and string.find(why, "scaleform_fontlib.rpf", 1, true), tostring(why))
                vise.log("ATLAS_FAILURE_OK")
            end
        end)
    )"));

    CHECK(dir.write("check_sets.luau", R"(
        local done = false
        vise.on_tick(function()
            if done then return end
            done = true
            local a, why = vise.gameui.texture_set("0x1111")
            assert(a == false and why == nil, "loading: " .. tostring(a) .. " " .. tostring(why))
            a, why = vise.gameui.texture_set(0x1111)
            assert(a == true and why == nil, "loaded: " .. tostring(a))
            a, why = vise.gameui.texture_set("0x2222")
            assert(a == nil and why == "not_found", tostring(why))
            a, why = vise.gameui.texture_set("0x3333")
            assert(a == nil and why == "out_of_memory", tostring(why))
            a, why = vise.gameui.texture_set("nope")
            assert(a == nil and why ~= nil, "a bad key is refused")
            -- the whole string is the key: no NUL and trailing text, no sign, no overflow
            for _, bad in { "5\0tail", "-1", "18446744073709551616", " 0x10" } do
                a, why = vise.gameui.texture_set(bad)
                assert(a == nil and why ~= "not_found", "refused: " .. bad)
            end
            a, why = vise.gameui.texture_set("8738")
            assert(a == nil and why == "not_found", "decimal keys still reach the game: " .. tostring(why))
            assert(vise.gameui.texture_set_release("0x1111") == true)
            local ok, err = vise.gameui.texture_set_release("0x1111")
            assert(ok == false and err == "not_found", tostring(err))
            vise.log("SETS_OK")
        end)
    )"));

    // Two scripts hold 0x4444: the first to let go keeps the hold for the other.
    CHECK(dir.write("check_share_a.luau", R"(
        local step = 0
        vise.on_tick(function()
            step += 1
            if step == 1 then
                assert(vise.gameui.texture_set("0x4444") == true)
                assert(vise.gameui.texture_set("0x4444") == true) -- asked again: still one user
            elseif step == 3 then
                assert(vise.gameui.texture_set_release("0x4444") == true)
                vise.log("SHARE_A_RELEASED")
            end
        end)
    )"));
    CHECK(dir.write("check_share_b.luau", R"(
        local step = 0
        vise.on_tick(function()
            step += 1
            if step == 1 then
                assert(vise.gameui.texture_set("0x4444") == true)
            elseif step == 5 then
                assert(vise.gameui.texture_set_release("0x4444") == true)
                vise.log("SHARE_B_RELEASED")
            end
        end)
    )"));

    Host host;
    CHECK(host.start());
    CHECK(host.set_gameui_bridge != nullptr);
    CHECK(host.set_gameui_bridge(&fake.api) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    CHECK(host.core.dispatch(0.0) == VISE_OK);
    CHECK(host.core.dispatch(0.25) == VISE_OK);
    for (int i = 0; i < 8; ++i)
        CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(host.logs.reload_failures == 0u);
    CHECK(host.logs.tick_failures == 0u);
    CHECK(has_info(host.logs, "ATLAS_OK"));
    CHECK(has_info(host.logs, "ATLAS_FAILURE_OK"));
    CHECK(has_info(host.logs, "SETS_OK"));
    CHECK(g_fake_sets.asks == 2 && g_fake_sets.releases == 1);
    CHECK(has_info(host.logs, "SHARE_A_RELEASED") && has_info(host.logs, "SHARE_B_RELEASED"));
    CHECK(g_fake_sets.shared_asks == 3 && g_fake_sets.shared_releases == 1);

    const auto settle = [&] {
        return host.core.dispatch(0.25) == VISE_OK && host.core.dispatch(0.25) == VISE_OK;
    };
    CHECK(dir.write("owner.luau", R"(
        local ok, err = vise.gameui.texture_set_release("0x4444")
        assert(not ok and err == "not_found")
        assert(vise.gameui.texture_set("0x4444"))
    )"));
    CHECK(settle());
    CHECK(host.logs.reload_failures == 0 && g_fake_sets.shared_releases == 1);
    CHECK(dir.write("owner.luau", R"(
        assert(vise.gameui.texture_set("0x4444"))
        error("abort replacement")
    )"));
    CHECK(settle());
    CHECK(host.logs.reload_failures == 1 && g_fake_sets.shared_releases == 1);
    CHECK(std::filesystem::remove(dir.path / "owner.luau"));
    CHECK(settle());
    CHECK(g_fake_sets.shared_releases == 2);

    // Rebinding the same host keeps its hold. A different host must never
    // receive a release for a key acquired through the original table.
    CHECK(dir.write("owner.luau", "assert(vise.gameui.texture_set('0x4444'))"));
    CHECK(settle());
    CHECK(host.set_gameui_bridge(&fake.api) == VISE_OK && g_fake_sets.shared_releases == 2);
    auto replacement = fake.api;
    CHECK(host.set_gameui_bridge(&replacement) == VISE_OK && g_fake_sets.shared_releases == 3);
    CHECK(std::filesystem::remove(dir.path / "owner.luau"));
    CHECK(settle() && g_fake_sets.shared_releases == 3);
    CHECK(dir.write("owner.luau", "assert(vise.gameui.texture_set('0x4444'))"));
    CHECK(settle());
    CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
    CHECK(g_fake_sets.shared_releases == 4);
    CHECK(host.set_gameui_bridge(&fake.api) == VISE_OK);
    g_fake_sets.refuse_release = true;
    CHECK(dir.write("owner.luau", R"(
        assert(vise.gameui.texture_set("0x4444"))
        local ok, err = vise.gameui.texture_set_release("0x4444")
        assert(not ok and err == "unavailable")
        assert(vise.gameui.texture_set_release("0x4444"))
        assert(vise.gameui.texture_set("0x4444"))
    )"));
    CHECK(settle() && host.logs.reload_failures == 1 && g_fake_sets.shared_releases == 5);
    host.plugin.stop();
    CHECK(g_fake_sets.shared_releases == 6);
    return true;
}

} // namespace

bool contains_line(const std::vector<std::string>& lines, std::string_view text)
{
    return std::any_of(lines.begin(), lines.end(), [text](const std::string& line) {
        return line.find(text) != std::string::npos;
    });
}

// Runtime errors say what failed, where, and how to recover.
bool error_messages_tests()
{
    // Part 1: DirectoryWatch counts every loadable script past max_scripts, and stops at the
    // entry limit, so the plugin can say which limit was hit.
    {
        TempDir dir("unit-dw-limits");
        CHECK(!dir.path.empty());
        CHECK(dir.write("a.luau", "return 1\n"));
        CHECK(dir.write("b.luau", "return 2\n"));
        CHECK(dir.write("c.luau", "return 3\n"));

        vise::luau::DirectoryWatch watch(dir.path, 2u);
        CHECK(watch.poll(0.25) == nullptr);
        CHECK(watch.unavailable_reason() == vise::luau::DirectoryWatch::Unavailable::too_many_scripts);
        CHECK(watch.scripts_found() == 3u);

        std::filesystem::remove(dir.path / "c.luau");
        CHECK(watch.poll(0.25) == nullptr);
        CHECK(!watch.unavailable());
        CHECK(watch.poll(0.25) != nullptr);

        vise::luau::DirectoryWatch one(dir.path, 1u);
        CHECK(one.entry_limit() == 64u);
        for (int i = 0; i < 64; ++i)
            CHECK(dir.write(("note" + std::to_string(i) + ".txt").c_str(), "x"));
        CHECK(one.poll(0.25) == nullptr);
        CHECK(one.unavailable_reason() == vise::luau::DirectoryWatch::Unavailable::too_many_entries);

        vise::luau::DirectoryWatch missing(dir.path / "missing");
        CHECK(missing.poll(0.25) == nullptr);
        CHECK(missing.unavailable_reason() == vise::luau::DirectoryWatch::Unavailable::unreadable);
    }

    // Part 2: a folder over max_scripts names the count, the limit and both ways out.
    {
        TempDir dir("watch-over-max-scripts");
        CHECK(!dir.path.empty());
        CHECK(dir.write("vise.ini", "[luau]\nmax_scripts = 2\n"));
        CHECK(dir.write("a.luau", "vise.log(\"a\")\n"));
        CHECK(dir.write("b.luau", "vise.log(\"b\")\n"));
        CHECK(dir.write("c.luau", "vise.log(\"c\")\n"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.infos.empty());
        CHECK(host.logs.warns.size() == 1u);
        CHECK(host.logs.warns[0] ==
              "Luau scripts folder has 3 .luau scripts, over max_scripts = 2, so new scripts and "
              "edits are not loaded; raise max_scripts under [luau] in vise.ini (up to 64) or run "
              "'vise-manage scripts disable <name> --target <game folder>'");

        // Logged once, not on every poll.
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.warns.size() == 1u);
        host.plugin.stop();
    }

    // Part 3: a failing on_tick handler logs its stack trace and how to get it running again.
    {
        TempDir dir("watch-tick-trace");
        CHECK(!dir.path.empty());
        CHECK(dir.write("boom.luau",
                        "local function explode()\n"
                        "    error(\"kaboom\")\n"
                        "end\n"
                        "vise.on_tick(function()\n"
                        "    explode()\n"
                        "end)\n"));

        Host host;
        CHECK(host.start());
        CHECK(host.watch(dir.path) == VISE_OK);
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.tick_failures == 1u);
        CHECK(contains_line(host.logs.errors, "boom.luau:2: kaboom"));
        CHECK(contains_line(host.logs.errors, "  at boom.luau:2 function explode"));
        CHECK(contains_line(host.logs.errors, "  at boom.luau:5"));
        CHECK(host.logs.errors.back() == "on_tick handler stopped; edit and save boom.luau to reload it");

        // The handler stays stopped: no second failure.
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.tick_failures == 1u);
        host.plugin.stop();
    }
    {
        Host host;
        CHECK(host.start());
        CHECK(host.queue("vise.on_tick(function() error(\"queued\") end)\n") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.tick_failures == 1u);
        CHECK(host.logs.errors.back() == "on_tick handler stopped until the script is reloaded");
        host.plugin.stop();
    }

    // Part 4: print names its replacement, and the libraries the VS Code settings hide are absent.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.queue(R"lua(
            assert(os == nil and coroutine == nil and utf8 == nil and debug == nil)
            local ok, err = pcall(function() print("hello") end)
            assert(not ok)
            assert(string.find(err, "print is not available in VISE Luau; use vise.log(message)", 1, true))
            assert(string.find(err, "offline Luau:3:", 1, true))
            vise.log("print_ok")
        )lua") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0);
        CHECK(host.logs.last_info() == "print_ok");
        host.plugin.stop();
    }

    // Part 5: a native name that does not resolve is named in the error, capped at 128 bytes.
    {
        vise::core::NativeRegistry reg;
        unsigned calls = 0;
        auto mock = [](void* u, vise::core::NativeCallContext&) noexcept -> vise_status_t {
            ++(*static_cast<unsigned*>(u));
            return VISE_OK;
        };
        CHECK(reg.register_native(0x3333333333333333ULL, mock, &calls, "PLAYER::PLAYER_PED_ID") ==
              VISE_OK);

        Host host;
        host.core.set_native_registry(&reg);
        CHECK(host.start());
        CHECK(host.queue(R"(
            vise.on_tick(function()
                local ok, err = pcall(vise.native.call, "PLAYER::PLAYER_PED_IDD", "->")
                assert(not ok)
                assert(string.find(err, "vise.native.call resolve failed for 'PLAYER::PLAYER_PED_IDD': not_found", 1, true))

                local long = string.rep("N", 300)
                ok, err = pcall(vise.native.call, long, "->")
                assert(not ok)
                assert(string.find(err, "for '" .. string.rep("N", 128) .. "': not_found", 1, true))

                vise.native.call("PLAYER::PLAYER_PED_ID", "->")
                vise.log("native_name_ok")
            end)
        )") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0 && host.logs.tick_failures == 0);
        CHECK(host.logs.last_info() == "native_name_ok");
        CHECK(calls == 1u);
        host.plugin.stop();
    }
    return true;
}

bool phone_home_apps_tests()
{
    struct PhoneHome {
        uint32_t launches = 0u;
        bool present = false;
        bool supported = false;
        unsigned pictures = 0u;
    } phone;
    constexpr uint64_t icon_key = 0xF123456789ABCDEFull;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &phone;
    bridge.status = [](void* ctx, const char** out) -> vise_status_t {
        *out = static_cast<PhoneHome*>(ctx)->supported ? "phone_app_events=ready"
                                                     : "phone_app_events=not_supported";
        return VISE_OK;
    };
    bridge.picture_load = [](void* ctx, const char* path, const char*, uint64_t* out) -> vise_status_t {
        ++static_cast<PhoneHome*>(ctx)->pictures;
        if (std::strcmp(path, "icons/eats.png") != 0)
            return VISE_ERR_NOT_FOUND;
        *out = icon_key;
        return VISE_OK;
    };
    bridge.phone_app_add = [](void* ctx, const char* name, const char* label, uint64_t key,
                              uint32_t* out) -> vise_status_t {
        auto& state = *static_cast<PhoneHome*>(ctx);
        if (std::strcmp(name, "eats") != 0 || !label || std::strcmp(label, "ViceEats") != 0 ||
            key != icon_key)
            return VISE_ERR_INVALID_ARG;
        state.present = true;
        *out = 19u;
        return VISE_ERR_UNAVAILABLE; // id assigned while the phone is closed
    };
    bridge.phone_app_remove = [](void* ctx, uint32_t id) -> vise_status_t {
        auto& state = *static_cast<PhoneHome*>(ctx);
        if (id != 19u || !state.present)
            return VISE_ERR_NOT_FOUND;
        state.present = false;
        state.launches = 0u;
        return VISE_OK;
    };
    bridge.phone_app_poll = [](void* ctx, uint32_t id, uint32_t* out) -> vise_status_t {
        auto& state = *static_cast<PhoneHome*>(ctx);
        if (id != 19u || !state.present)
            return VISE_ERR_NOT_FOUND;
        *out = state.launches != 0u ? id : 0u;
        if (*out != 0u)
            --state.launches;
        return VISE_OK;
    };

    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("phone-home-apps");
    CHECK(!dir.path.empty());
    std::error_code ec;
    CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);
    for (const char* name : {"game_ui", "game_ui_native", "phone_app", "prompt_helpers",
                             "list_menu_helpers"}) {
        std::string source;
        const auto path = std::string(name) + ".luau";
        CHECK(read_file_text(lib / path, source));
        CHECK(dir.write(("lib/" + path).c_str(), source));
    }
    CHECK(dir.write("phone-home.luau", R"lua(
        local GameUI = require("game_ui")
        local PhoneApp = require("phone_app")
        local phase = 0
        local launches = 0
        vise.on_tick(function()
            phase += 1
            GameUI.update()
            if phase == 1 then
                assert(GameUI.capabilities.phone_app_events == false)
                local unavailable, why = GameUI.phone.app({
                    id = "eats", icon_path = "icons/eats.png", on_open = function() end,
                })
                assert(unavailable == nil and why == "not_supported")
                vise.log("PHONE_APP_UNSUPPORTED")
            elseif phase == 2 then
                assert(GameUI.capabilities.phone_app_events == "native")
                assert(GameUI.phone.app({ id = "eats" }) == nil)
                assert(GameUI.phone.app({ id = "eats", icon_path = "icons/missing.png" }) == nil)
                assert(PhoneApp.register_home({
                    id = "eats", label = "ViceEats", icon_path = "icons/eats.png",
                    on_open = function(id)
                        launches += 1
                        assert(id == 19)
                        assert(GameUI.phone.remove("app", id))
                    end,
                }) == 19)
                assert(vise.gameui.phone.app_poll(19) == 0)
                vise.log("PHONE_APP_QUEUED")
            elseif phase == 3 then
                assert(launches == 1)
                assert(vise.gameui.phone.app_poll(19) == false)
                assert(GameUI.phone.app({
                    id = "eats", label = "ViceEats", icon_key = "0xF123456789ABCDEF",
                    on_open = function()
                        launches += 1
                    end,
                }) == 19)
                vise.log("PHONE_APP_REPLACED")
            elseif phase == 4 then
                assert(launches == 1)
                GameUI.close_all()
                assert(vise.gameui.phone.app_poll(19) == false)
                vise.log("PHONE_APP_CLOSED")
            end
        end)
    )lua"));

    {
        Host legacy_host(false);
        CHECK(legacy_host.start() && legacy_host.set_gameui_bridge != nullptr);
        auto legacy = bridge;
        legacy.size = static_cast<uint32_t>(offsetof(vise_gameui_api_v1, phone_app_poll));
        CHECK(legacy_host.set_gameui_bridge(&legacy) == VISE_OK);
        CHECK(legacy_host.queue(R"lua(
            local opened, why = vise.gameui.phone.app_poll(19)
            assert(opened == false and why == "not_supported")
            vise.log("PHONE_APP_LEGACY")
        )lua") == VISE_OK);
        CHECK(legacy_host.core.dispatch(0.016) == VISE_OK);
        CHECK(has_info(legacy_host.logs, "PHONE_APP_LEGACY"));
        legacy_host.plugin.stop();
    }
    Host host(false);
    CHECK(host.start() && host.set_gameui_bridge != nullptr);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    for (int i = 0; i < 4 && !has_info(host.logs, "PHONE_APP_UNSUPPORTED"); ++i)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(has_info(host.logs, "PHONE_APP_UNSUPPORTED") && phone.pictures == 0u);
    phone.supported = true;
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "PHONE_APP_QUEUED") && phone.present && phone.pictures == 2u);
    phone.launches = 1u;
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "PHONE_APP_REPLACED") && phone.present && phone.launches == 0u);
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "PHONE_APP_CLOSED") && !phone.present);
    host.plugin.stop();
    CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
    return true;
}

bool phone_contacts_tests()
{
    struct Contacts {
        std::array<bool, 2> live{};
        std::array<uint32_t, 2> polls{};
        uint32_t called = 0u;
        bool supported = false;
    } contacts;
    vise_gameui_api_v1 bridge{};
    bridge.size = sizeof(bridge);
    bridge.version = VISE_GAMEUI_API_VERSION;
    bridge.available = 1u;
    bridge.ctx = &contacts;
    bridge.status = [](void* ctx, const char** out) -> vise_status_t {
        *out = static_cast<Contacts*>(ctx)->supported
            ? "phone_contacts=ready"
            : "phone_contacts=not_supported";
        return VISE_OK;
    };
    bridge.phone_contact_add = [](void* ctx, uint32_t id, const char* name, const char* subtitle,
                                  uint64_t picture, uint32_t* out) -> vise_status_t {
        auto& state = *static_cast<Contacts*>(ctx);
        if (!state.supported)
            return VISE_ERR_NOT_SUPPORTED;
        if (std::strcmp(name, "Handler") == 0 &&
            (std::strcmp(subtitle, "Contracts") != 0 || picture != 0x1234u))
            return VISE_ERR_INVALID_ARG;
        if (id != 0u) {
            if (id > state.live.size() || !state.live[id - 1u])
                return VISE_ERR_NOT_FOUND;
            *out = id;
            return VISE_OK;
        }
        for (std::size_t i = 0u; i < state.live.size(); ++i) {
            if (state.live[i])
                continue;
            state.live[i] = true;
            *out = static_cast<uint32_t>(i + 1u);
            return VISE_OK;
        }
        return VISE_ERR_OUT_OF_MEMORY;
    };
    bridge.phone_contact_remove = [](void* ctx, uint32_t id) -> vise_status_t {
        auto& state = *static_cast<Contacts*>(ctx);
        if (id == 0u || id > state.live.size() || !state.live[id - 1u])
            return VISE_ERR_NOT_FOUND;
        state.live[id - 1u] = false;
        if (state.called == id)
            state.called = 0u;
        return VISE_OK;
    };
    bridge.phone_contact_poll = [](void* ctx, uint32_t id, uint32_t* out) -> vise_status_t {
        auto& state = *static_cast<Contacts*>(ctx);
        if (id == 0u || id > state.live.size() || !state.live[id - 1u])
            return VISE_ERR_NOT_FOUND;
        ++state.polls[id - 1u];
        *out = state.called == id ? id : 0u;
        if (*out != 0u)
            state.called = 0u;
        return VISE_OK;
    };

    {
        auto legacy = bridge;
        legacy.size = static_cast<uint32_t>(offsetof(vise_gameui_api_v1, phone_contact_add));
        Host host;
        CHECK(host.start() && host.set_gameui_bridge != nullptr);
        CHECK(host.set_gameui_bridge(&legacy) == VISE_OK);
        CHECK(host.queue(R"lua(
            local id, err = vise.gameui.phone_contact_add("Handler")
            assert(id == false and err == "not_supported")
            local called, why = vise.gameui.phone_contact_poll(1)
            assert(called == false and why == "not_supported")
            vise.log("LEGACY_CONTACTS_OK")
        )lua") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(has_info(host.logs, "LEGACY_CONTACTS_OK"));
        host.plugin.stop();
    }

    const auto lib = std::filesystem::path(luau_examples_dir).parent_path() / "lib";
    TempDir dir("phone-contacts");
    CHECK(!dir.path.empty());
    std::error_code ec;
    CHECK(std::filesystem::create_directories(dir.path / "lib", ec) && !ec);
    for (const char* name : {"game_ui", "game_ui_native", "prompt_helpers", "list_menu_helpers"}) {
        std::string source;
        const auto path = std::string(name) + ".luau";
        CHECK(read_file_text(lib / path, source));
        CHECK(dir.write(("lib/" + path).c_str(), source));
    }
    CHECK(dir.write("contacts.luau", R"lua(
        local GameUI = require("game_ui")
        local registered: number? = nil
        local phase = 0
        local called = 0
        vise.on_tick(function()
            phase += 1
            GameUI.update()
            if phase == 1 then
                assert(GameUI.capabilities.phone_contacts == false)
                assert(GameUI.capabilities.phone_dial == false)
                assert(GameUI.capabilities.phone_call == false)
                local id, err = GameUI.phone.contact({ name = "Handler" })
                assert(id == nil and err == "not_supported")
                vise.log("CONTACTS_UNSUPPORTED")
            elseif phase == 2 then
                assert(GameUI.capabilities.phone_contacts == "native")
                local id = assert(GameUI.phone.contact({
                    name = "Handler", subtitle = "Contracts", picture = "0x1234",
                    on_call = function()
                        called = -1
                    end,
                }))
                registered = id
                assert(GameUI.phone.contact({
                    id = id, name = "Updated", on_call = function(value)
                        called = value
                    end,
                }) == id)
                local other = assert(GameUI.phone.contact({ name = "Dispatcher" }))
                local extra, why = GameUI.phone.contact({ name = "Capacity" })
                assert(extra == nil and why == "out_of_memory")
                GameUI.update()
                assert(GameUI.phone.remove("contact", other))
                local bad, err = vise.gameui.phone_contact_add("bad\0name")
                assert(bad == false and err == "invalid_arg")
                vise.log("CONTACTS_REGISTERED")
            elseif phase == 3 then
                assert(called == registered)
                assert(vise.gameui.phone_contact_poll(registered) == 0)
                GameUI.close_all()
                assert(vise.gameui.phone_contact_poll(registered) == false)
                vise.log("CONTACTS_CLOSED")
            elseif phase == 4 then
                assert(type(vise.gameui.phone_contact_add("Unload")) == "number")
                vise.log("CONTACTS_UNLOAD_READY")
            end
        end)
    )lua"));

    Host host;
    CHECK(host.start() && host.set_gameui_bridge != nullptr);
    CHECK(host.set_gameui_bridge(&bridge) == VISE_OK);
    CHECK(host.watch(dir.path) == VISE_OK);
    for (int i = 0; i < 4 && !has_info(host.logs, "CONTACTS_UNSUPPORTED"); ++i)
        CHECK(host.core.dispatch(0.25) == VISE_OK);
    CHECK(has_info(host.logs, "CONTACTS_UNSUPPORTED"));
    contacts.supported = true;
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "CONTACTS_REGISTERED"));
    CHECK(contacts.live[0] && !contacts.live[1]);
    CHECK(contacts.polls[1] == 1u);
    contacts.called = 1u;
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "CONTACTS_CLOSED"));
    CHECK(!contacts.live[0] && !contacts.live[1]);
    CHECK(host.core.dispatch(0.016) == VISE_OK);
    CHECK(has_info(host.logs, "CONTACTS_UNLOAD_READY"));
    CHECK(contacts.live[0]);
    host.plugin.stop();
    CHECK(!contacts.live[0] && !contacts.live[1]);
    CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
    return true;
}

bool phone_canvas_tests()
{
    struct MockUi {
        uint32_t next_id = 1u;
        std::map<uint32_t, std::pair<uint32_t, uint32_t>> canvases;
        unsigned update_calls = 0u;
        std::size_t last_update_bytes = 0u;
        uint32_t last_update_stride = 0u;
        uint8_t last_first_byte = 0u;
        unsigned draw_canvas_calls = 0u;
        unsigned destroy_calls = 0u;
        int clip_depth = 0;
        int max_clip_depth = 0;
        unsigned rect_outline_calls = 0u;
        unsigned draw_rect_calls = 0u;
        unsigned draw_text_calls = 0u;
        float viewport_w = 1920.0f;
        float viewport_h = 1080.0f;
    };

    struct MockGameUi {
        int phone_open = 0;
        float x = 0.775f;
        float y = 0.445f;
        float w = 0.175f;
        float h = 0.485f;
    };

    MockUi ui{};
    vise_luau_ui_bridge_v1 ui_bridge{};
    ui_bridge.size = sizeof(vise_luau_ui_bridge_v1);
    ui_bridge.ctx = &ui;
    ui_bridge.draw_rect = [](void* ctx, float, float, float, float, float, float, float, float, float) noexcept {
        ++static_cast<MockUi*>(ctx)->draw_rect_calls;
    };
    ui_bridge.draw_text = [](void* ctx, float, float, const char*, float, float, float, float) noexcept {
        ++static_cast<MockUi*>(ctx)->draw_text_calls;
    };
    ui_bridge.measure_text = [](void*, const char* text, uint32_t, float* out_w, float* out_h) noexcept {
        const std::size_t len = text ? std::strlen(text) : 0u;
        if (out_w)
            *out_w = static_cast<float>(len) * 8.0f;
        if (out_h)
            *out_h = 16.0f;
    };
    ui_bridge.create_canvas = [](void* ctx, uint32_t w, uint32_t h) noexcept -> uint32_t {
        auto& m = *static_cast<MockUi*>(ctx);
        if (w == 0u || h == 0u || w > 1024u || h > 1024u || m.canvases.size() >= 16u)
            return 0u;
        const uint32_t id = m.next_id++;
        m.canvases.emplace(id, std::make_pair(w, h));
        return id;
    };
    ui_bridge.update_canvas = [](void* ctx, uint32_t id, const uint8_t* rgba, std::size_t bytes, uint32_t stride) noexcept -> int {
        auto& m = *static_cast<MockUi*>(ctx);
        const auto it = m.canvases.find(id);
        if (it == m.canvases.end() || rgba == nullptr)
            return 0;
        const uint32_t row_bytes = it->second.first * 4u;
        const uint32_t eff_stride = stride == 0u ? row_bytes : stride;
        if (eff_stride < row_bytes || bytes < static_cast<std::size_t>(eff_stride) * it->second.second)
            return 0;
        ++m.update_calls;
        m.last_update_bytes = bytes;
        m.last_update_stride = eff_stride;
        m.last_first_byte = static_cast<const uint8_t*>(rgba)[0];
        return 1;
    };
    ui_bridge.draw_canvas = [](void* ctx, uint32_t id, float, float, float, float, float, float, float, float) noexcept -> int {
        auto& m = *static_cast<MockUi*>(ctx);
        if (!m.canvases.contains(id))
            return 0;
        ++m.draw_canvas_calls;
        return 1;
    };
    ui_bridge.destroy_canvas = [](void* ctx, uint32_t id) noexcept {
        auto& m = *static_cast<MockUi*>(ctx);
        const std::size_t erased = m.canvases.erase(id);
        if (erased > 0u)
            ++m.destroy_calls;
    };
    ui_bridge.get_viewport_size = [](void* ctx, float* out_w, float* out_h) noexcept {
        const auto& m = *static_cast<MockUi*>(ctx);
        if (out_w)
            *out_w = m.viewport_w;
        if (out_h)
            *out_h = m.viewport_h;
    };
    ui_bridge.push_clip_rect = [](void* ctx, float, float, float, float) noexcept {
        auto& m = *static_cast<MockUi*>(ctx);
        ++m.clip_depth;
        if (m.clip_depth > m.max_clip_depth)
            m.max_clip_depth = m.clip_depth;
    };
    ui_bridge.pop_clip_rect = [](void* ctx) noexcept {
        auto& m = *static_cast<MockUi*>(ctx);
        if (m.clip_depth > 0)
            --m.clip_depth;
    };
    ui_bridge.draw_rect_outline = [](void* ctx, float, float, float, float, float, float, float, float, float, float) noexcept {
        ++static_cast<MockUi*>(ctx)->rect_outline_calls;
    };

    MockGameUi gameui{};
    vise_gameui_api_v1 gameui_api{};
    gameui_api.size = sizeof(vise_gameui_api_v1);
    gameui_api.version = VISE_GAMEUI_API_VERSION;
    gameui_api.available = 1u;
    gameui_api.ctx = &gameui;
    gameui_api.phone_is_open = [](void* ctx, int32_t* out_open) noexcept -> vise_status_t {
        if (!ctx || !out_open)
            return VISE_ERR_INVALID_ARG;
        *out_open = static_cast<const MockGameUi*>(ctx)->phone_open;
        return VISE_OK;
    };
    gameui_api.phone_screen_rect = [](void* ctx, float* x, float* y, float* w, float* h) noexcept -> vise_status_t {
        const auto& g = *static_cast<const MockGameUi*>(ctx);
        if (!x || !y || !w || !h)
            return VISE_ERR_INVALID_ARG;
        *x = g.x;
        *y = g.y;
        *w = g.w;
        *h = g.h;
        return VISE_OK;
    };
    gameui_api.phone_set_screen_rect = [](void* ctx, float x, float y, float w, float h) noexcept -> vise_status_t {
        auto& g = *static_cast<MockGameUi*>(ctx);
        if (x < 0.0f || y < 0.0f || w <= 0.0f || h <= 0.0f || x + w > 1.0f || y + h > 1.0f)
            return VISE_ERR_INVALID_ARG;
        g.x = x;
        g.y = y;
        g.w = w;
        g.h = h;
        return VISE_OK;
    };

    // Part 1: Direct Luau canvas + clip leak recovery + phone rect + auto-destroy on reload.
    {
        Host host;
        CHECK(host.start());
        CHECK(host.set_ui_bridge != nullptr && host.set_gameui_bridge != nullptr &&
              host.dispatch_ui != nullptr);
        CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
        CHECK(host.set_gameui_bridge(&gameui_api) == VISE_OK);

        CHECK(host.queue(R"lua(
            local vw, vh = vise.ui.viewport_size()
            assert(vw == 1920 and vh == 1080)
            assert(vise.gameui.phone.is_open() == false)
            local px, py, pw, ph = vise.gameui.phone.screen_rect()
            assert(math.abs(px - 0.775) < 0.001 and math.abs(ph - 0.485) < 0.001)
            local ok, err = vise.gameui.phone.set_screen_rect(0.8, 0.4, 0.15, 0.5)
            assert(ok == true and err == nil)
            local bad_ok = vise.gameui.phone.set_screen_rect(0.95, 0.4, 0.2, 0.5)
            assert(bad_ok == false)

            local cid = vise.ui.canvas_create(16, 16)
            assert(type(cid) == "number" and cid >= 1)
            local buf = buffer.create(16 * 16 * 4)
            buffer.writeu8(buf, 0, 0xAB)
            assert(vise.ui.canvas_update(cid, buf) == true)
            assert(vise.ui.canvas_update(cid, buf, 16 * 4) == true)
            -- Canvas owned by someone else (unknown id) must fail.
            assert(vise.ui.canvas_update(cid + 99, buf) == false)

            vise.ui.on_hud(function()
                vise.ui.push_clip_rect(10, 20, 200, 300)
                vise.ui.draw_rect_outline(10, 20, 200, 300, 1, 0.5, 0.2, 1, 8, 2)
                assert(vise.ui.canvas_draw(cid, 12, 22, 196, 296) == true)
                -- Intentionally leak one clip rect to verify auto-balancing!
            end)
            vise.log("canvas_part1_init")
        )lua") == VISE_OK);

        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
        CHECK(host.logs.last_info() == "canvas_part1_init");
        CHECK(ui.canvases.size() == 1u);
        CHECK(ui.update_calls == 2u);
        CHECK(ui.last_first_byte == 0xABu);

        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.ui_failures == 0u);
        CHECK(ui.draw_canvas_calls == 1u);
        CHECK(ui.rect_outline_calls == 1u);
        CHECK(ui.max_clip_depth == 1);
        CHECK(ui.clip_depth == 0); // Leaked clip rect auto-popped!

        // Replacing the script must auto-destroy the old script's canvas.
        CHECK(host.queue(R"lua(
            vise.log("canvas_part1_replaced")
        )lua") == VISE_OK);
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(ui.canvases.empty());
        CHECK(ui.destroy_calls == 1u);

        CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
        CHECK(host.set_ui_bridge(nullptr) == VISE_OK);
        host.plugin.stop();
    }

    // Part 2: End-to-end `require("phone_app")` smoke test (launcher + live canvas + uninstall).
    {
        TempDir dir("phone-app-lib");
        CHECK(!dir.path.empty());
        std::error_code ec;
        std::filesystem::create_directories(dir.path / "lib", ec);
        CHECK(!ec);
        std::string phone_app_src;
        CHECK(read_file_text(std::filesystem::path(luau_examples_dir).parent_path() / "lib" / "phone_app.luau",
                             phone_app_src));
        CHECK(dir.write("lib/phone_app.luau", phone_app_src));
        CHECK(dir.write("demo.luau", R"lua(
            local PhoneApp = require("phone_app")
            local rect = PhoneApp.screen_pixels()
            assert(rect.w >= 64 and rect.h >= 96 and rect.is_open == true)

            local canvas = PhoneApp.create_canvas(32, 32)
            assert(canvas ~= nil and canvas:is_valid())
            canvas:clear(10, 20, 30, 255)
            canvas:fill_rect(4, 4, 8, 8, 255, 80, 120, 255)
            assert(canvas:present() == true)

            local uninstalled_called = false
            local app = PhoneApp.create_app({
                id = "smoke",
                title = "Smoke App",
                subtitle = "Phone Toolkit",
                uninstallable = true,
                on_uninstall = function()
                    uninstalled_called = true
                end,
                rows = {
                    { kind = "header", label = "Main" },
                    { kind = "toggle", label = "Flag", value = false },
                },
            })
            app.visible = true

            vise.ui.on_hud(function()
                app:draw()
                assert(canvas:draw_in_phone(4) == true)
            end)

            local tick_n = 0
            vise.on_tick(function()
                tick_n += 1
                if tick_n == 1 then
                    return
                end
                app:activate_selected() -- toggles Flag
                assert(app.rows[2].value == true)
                app:move_selection(1)   -- selects Uninstall App
                app:activate_selected() -- triggers uninstall
                assert(uninstalled_called == true and app.installed == false and app.visible == false)
                assert(canvas:destroy() == true)
                vise.log("phone_app_ok")
            end)
        )lua"));

        gameui.phone_open = 1;
        ui.draw_rect_calls = 0u;
        ui.draw_text_calls = 0u;
        ui.draw_canvas_calls = 0u;

        Host host;
        CHECK(host.start());
        CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
        CHECK(host.set_gameui_bridge(&gameui_api) == VISE_OK);
        CHECK(host.watch(dir.path) == VISE_OK);

        // Poll directory (0.25s interval) so demo.luau loads and runs tick #1.
        CHECK(host.core.dispatch(0.0) == VISE_OK);
        CHECK(host.core.dispatch(0.25) == VISE_OK);
        CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);

        // Render one HUD frame while visible to exercise app:draw() + canvas:draw_in_phone().
        CHECK(host.dispatch_ui(0) == VISE_OK);
        CHECK(host.logs.ui_failures == 0u);
        CHECK(ui.draw_rect_calls > 0u);
        CHECK(ui.draw_text_calls > 0u);
        CHECK(ui.draw_canvas_calls == 1u);
        CHECK(ui.clip_depth == 0);

        // Tick #2 exercises input/toggle/uninstall/canvas destroy.
        CHECK(host.core.dispatch(0.016) == VISE_OK);
        CHECK(host.logs.tick_failures == 0u);
        CHECK(host.logs.last_info() == "phone_app_ok");
        CHECK(ui.canvases.empty());

        CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
        CHECK(host.set_ui_bridge(nullptr) == VISE_OK);
        host.plugin.stop();
    }

    // Part 3: Shutdown/detach canvas cleanup, legacy GameUI ABI compatibility,
    // clip-rect & draw bounds validation, and phone_app.luau NaN/non-selectable hardening.
    {
        ui.canvases.clear();
        ui.destroy_calls = 0u;
        ui.draw_canvas_calls = 0u;
        ui.rect_outline_calls = 0u;
        ui.clip_depth = 0;

        // 3a: Canvas auto-destroy on plugin shutdown (without prior set_ui_bridge(nullptr)).
        {
            Host host;
            CHECK(host.start());
            CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
            CHECK(host.queue(R"lua(
                local cid = vise.ui.canvas_create(8, 8)
                assert(cid ~= nil)
                vise.ui.on_hud(function()
                    -- Non-positive canvas_draw dimensions must return false without calling bridge.
                    assert(vise.ui.canvas_draw(cid, 0, 0, 0, 10) == false)
                    assert(vise.ui.canvas_draw(cid, 0, 0, 10, -4) == false)
                    -- Non-positive draw_rect_outline dimensions must no-op without calling bridge.
                    vise.ui.draw_rect_outline(0, 0, -5, 10, 1, 1, 1, 1)
                    vise.ui.draw_rect_outline(0, 0, 10, 0, 1, 1, 1, 1)
                    -- Negative clip_rect dimensions must error without pushing onto the clip stack.
                    local ok_w = pcall(vise.ui.push_clip_rect, 0, 0, -1, 10)
                    local ok_h = pcall(vise.ui.push_clip_rect, 0, 0, 10, -1)
                    assert(ok_w == false and ok_h == false)
                end)
                vise.log("canvas_part3a_ok")
            )lua") == VISE_OK);
            CHECK(host.core.dispatch(0.016) == VISE_OK);
            CHECK(host.logs.last_info() == "canvas_part3a_ok");
            CHECK(ui.canvases.size() == 1u);

            CHECK(host.dispatch_ui(0) == VISE_OK);
            CHECK(host.logs.ui_failures == 0u);
            CHECK(ui.draw_canvas_calls == 0u);
            CHECK(ui.rect_outline_calls == 0u);
            CHECK(ui.clip_depth == 0);

            // Stopping the plugin directly while ui_bridge is still bound must destroy owned canvases.
            host.plugin.stop();
            CHECK(ui.canvases.empty());
            CHECK(ui.destroy_calls == 1u);
        }

        // 3b: Canvas auto-destroy on set_ui_bridge(nullptr) + legacy vise_gameui_api_v1 ABI size.
        {
            ui.canvases.clear();
            ui.destroy_calls = 0u;

            vise_gameui_api_v1 legacy_gameui = gameui_api;
            legacy_gameui.size = static_cast<uint32_t>(offsetof(vise_gameui_api_v1, phone_is_open));

            Host host;
            CHECK(host.start());
            CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
            CHECK(host.set_gameui_bridge(&legacy_gameui) == VISE_OK);
            CHECK(host.queue(R"lua(
                assert(vise.gameui.phone.is_open() == false)
                local rx = vise.gameui.phone.screen_rect()
                assert(rx == nil)
                local ok_set = vise.gameui.phone.set_screen_rect(0.7, 0.4, 0.2, 0.5)
                assert(ok_set == false)
                local cid = vise.ui.canvas_create(8, 8)
                assert(cid ~= nil)
                vise.log("canvas_part3b_ok")
            )lua") == VISE_OK);
            CHECK(host.core.dispatch(0.016) == VISE_OK);
            CHECK(host.logs.last_info() == "canvas_part3b_ok");
            CHECK(ui.canvases.size() == 1u);

            // Detaching the UI bridge must destroy owned canvases before clearing the bridge.
            CHECK(host.set_ui_bridge(nullptr) == VISE_OK);
            CHECK(ui.canvases.empty());
            CHECK(ui.destroy_calls == 1u);

            CHECK(host.set_gameui_bridge(nullptr) == VISE_OK);
            host.plugin.stop();
        }

        // 3c: phone_app.luau NaN canvas/drawing guards and non-selectable row activation safety.
        {
            TempDir dir("phone-app-hardening");
            CHECK(!dir.path.empty());
            std::error_code ec;
            std::filesystem::create_directories(dir.path / "lib", ec);
            CHECK(!ec);
            std::string phone_app_src;
            CHECK(read_file_text(
                std::filesystem::path(luau_examples_dir).parent_path() / "lib" / "phone_app.luau",
                phone_app_src));
            CHECK(dir.write("lib/phone_app.luau", phone_app_src));
            CHECK(dir.write("hardening.luau", R"lua(
                local PhoneApp = require("phone_app")
                local nan = 0 / 0

                -- NaN dimensions return nil instead of throwing a Luau arg error.
                assert(PhoneApp.create_canvas(nan, 16) == nil)
                assert(PhoneApp.create_canvas(16, nan) == nil)

                local c = PhoneApp.create_canvas(8, 8)
                assert(c ~= nil and c:is_valid())
                -- NaN coordinates/sizes safely no-op without buffer out-of-bounds errors.
                c:set_pixel(nan, 0, 255, 0, 0, 255)
                c:set_pixel(0, nan, 255, 0, 0, 255)
                c:fill_rect(nan, 0, 4, 4, 255, 0, 0, 255)
                c:fill_rect(0, 0, nan, 4, 255, 0, 0, 255)
                assert(c:present() == true)

                -- Header-only app must not activate a non-selectable row.
                local header_called = false
                local readonly_app = PhoneApp.create_app({
                    id = "readonly",
                    title = "Info Only",
                    rows = {
                        {
                            kind = "header",
                            label = "Status",
                            on_select = function()
                                header_called = true
                            end,
                        },
                        { kind = "info", label = "Offline" },
                    },
                })
                readonly_app:move_selection(1)
                readonly_app:move_selection(nan)
                readonly_app:activate_selected()
                assert(header_called == false)

                -- NaN / fractional delta must not corrupt choice index.
                local choice_app = PhoneApp.create_app({
                    id = "choice",
                    title = "Choices",
                    rows = {
                        { kind = "choice", label = "Mode", choices = { "A", "B", "C" }, value = 1 },
                    },
                })
                choice_app:adjust_selected(nan)
                assert(choice_app.rows[1].value == 1)
                choice_app:adjust_selected(0.5)
                assert(choice_app.rows[1].value == 1)
                choice_app:adjust_selected(1)
                assert(choice_app.rows[1].value == 2)

                assert(c:destroy() == true)
                vise.log("phone_app_hardening_ok")
            )lua"));

            Host host;
            CHECK(host.start());
            CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
            CHECK(host.watch(dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
            CHECK(host.logs.last_info() == "phone_app_hardening_ok");
            CHECK(ui.canvases.empty());
            host.plugin.stop();
        }
    }

    // Part 4: the shipped arcade example (open, launch the canvas, Back twice),
    // large canvas fills, and the overlay-off hint.
    {
        const auto scripts_dir = std::filesystem::path(luau_examples_dir).parent_path();
        std::string phone_app_src;
        std::string arcade_src;
        CHECK(read_file_text(scripts_dir / "lib" / "phone_app.luau", phone_app_src));
        CHECK(read_file_text(std::filesystem::path(luau_examples_dir) / "phone_app_arcade.luau", arcade_src));

        {
            TempDir dir("phone-arcade");
            CHECK(!dir.path.empty());
            std::error_code ec;
            std::filesystem::create_directories(dir.path / "lib", ec);
            CHECK(!ec);
            // Keyboard input is scripted: the example and the library both read it from
            // this stand-in, and the example's tick handler is driven one key per tick.
            CHECK(dir.write("lib/fake_vise.luau", R"lua(
                local fake = {}
                fake.vise = setmetatable({
                    input = {
                        just_pressed = function(k) return k == fake.key end,
                        pad_just_pressed = function() return false end,
                    },
                    on_tick = function(fn) fake.tick = fn end,
                }, { __index = vise })
                return fake
            )lua"));
            const std::string shim = "local vise = require(\"fake_vise\").vise\n";
            CHECK(dir.write("lib/phone_app.luau", shim + phone_app_src));
            const std::string source = "local real = vise\n" + shim + arcade_src + R"lua(
                local fake = require("fake_vise")
                local steps = { "F9", "ENTER", "", "BACKSPACE", "BACKSPACE" }
                local n = 0
                real.on_tick(function(dt)
                    n += 1
                    if n <= #steps then
                        fake.key = steps[n]
                        fake.tick(dt)
                    end
                end)
            )lua";
            CHECK(dir.write("demo.luau", source));

            Host host;
            CHECK(host.start());
            CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
            CHECK(host.watch(dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK); // F9 opens the app
            CHECK(host.core.dispatch(0.016) == VISE_OK); // ENTER launches the canvas
            const unsigned updates_before = ui.update_calls;
            CHECK(host.core.dispatch(0.016) == VISE_OK); // renders one frame
            CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
            CHECK(ui.update_calls == updates_before + 1u);
            ui.draw_canvas_calls = 0u;
            CHECK(host.dispatch_ui(0) == VISE_OK);
            CHECK(ui.draw_canvas_calls == 1u);

            CHECK(host.core.dispatch(0.016) == VISE_OK); // Back: canvas -> launcher
            ui.draw_canvas_calls = 0u;
            ui.draw_rect_calls = 0u;
            CHECK(host.dispatch_ui(0) == VISE_OK);
            CHECK(ui.draw_canvas_calls == 0u && ui.draw_rect_calls > 0u);

            CHECK(host.core.dispatch(0.016) == VISE_OK); // Back: closes the app
            CHECK(host.logs.tick_failures == 0u);
            ui.draw_rect_calls = 0u;
            CHECK(host.dispatch_ui(0) == VISE_OK);
            CHECK(ui.draw_rect_calls == 0u && host.logs.ui_failures == 0u);

            CHECK(host.set_ui_bridge(nullptr) == VISE_OK);
            host.plugin.stop();
        }

        {
            TempDir dir("phone-big-canvas");
            CHECK(!dir.path.empty());
            std::error_code ec;
            std::filesystem::create_directories(dir.path / "lib", ec);
            CHECK(!ec);
            CHECK(dir.write("lib/phone_app.luau", phone_app_src));
            CHECK(dir.write("demo.luau", R"lua(
                local PhoneApp = require("phone_app")
                local canvas = PhoneApp.create_canvas(256, 256)
                local function at(x, y)
                    return buffer.readu32(canvas.pixels, (y * 256 + x) * 4)
                end
                vise.on_tick(function()
                    canvas:clear(1, 2, 3, 4)
                    assert(at(0, 0) == 0x04030201 and at(255, 0) == 0x04030201 and at(255, 255) == 0x04030201)
                    canvas:fill_rect(1, 1, 254, 254, 5, 6, 7, 8)
                    assert(at(1, 1) == 0x08070605 and at(254, 1) == 0x08070605 and at(254, 254) == 0x08070605)
                    assert(at(0, 1) == 0x04030201 and at(255, 254) == 0x04030201)
                    assert(at(1, 0) == 0x04030201 and at(254, 255) == 0x04030201)
                    assert(canvas:present() == true)
                    vise.log("big_canvas_ok")
                end)
            )lua"));

            Host host;
            CHECK(host.start());
            CHECK(host.set_ui_bridge(&ui_bridge) == VISE_OK);
            CHECK(host.watch(dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
            CHECK(host.logs.last_info() == "big_canvas_ok");

            CHECK(host.set_ui_bridge(nullptr) == VISE_OK);
            host.plugin.stop();
        }

        {
            // Without the overlay bridge (enable_overlay = false) the example says why nothing shows.
            TempDir dir("phone-no-overlay");
            CHECK(!dir.path.empty());
            std::error_code ec;
            std::filesystem::create_directories(dir.path / "lib", ec);
            CHECK(!ec);
            CHECK(dir.write("lib/phone_app.luau", phone_app_src));
            CHECK(dir.write("demo.luau", arcade_src));

            Host host;
            CHECK(host.start());
            CHECK(host.watch(dir.path) == VISE_OK);
            CHECK(host.core.dispatch(0.0) == VISE_OK);
            CHECK(host.core.dispatch(0.25) == VISE_OK);
            CHECK(host.logs.reload_failures == 0u && host.logs.tick_failures == 0u);
            bool hinted = false;
            for (const auto& line : host.logs.infos)
                hinted = hinted || line.find("enable_overlay = true") != std::string::npos;
            CHECK(hinted);
            host.plugin.stop();
        }
    }

    return true;
}

int main(int argc, char** argv)
{
    const std::string_view scenario = argc == 2 ? argv[1] : "";
    if (scenario == "unit")
        return unit_storage_and_input() ? 0 : 1;
    if (scenario == "events")
        return (events_pubsub_and_hot_reload() && native_to_luau_event_channel()) ? 0 : 1;
    if (scenario == "storage")
        return storage_persistence_and_isolation() ? 0 : 1;
    if (scenario == "input")
        return input_offline_and_invalid_keys() ? 0 : 1;
    if (scenario == "linux_evdev_input")
        return linux_evdev_input_tests() ? 0 : 1;
    if (scenario == "diagnostics")
        return runtime_diagnostics_and_telemetry() ? 0 : 1;
    if (scenario == "showcases")
        return showcases_smoke() ? 0 : 1;
    if (scenario == "timers_hashes")
        return timers_and_hashes() ? 0 : 1;
    if (scenario == "gameui_choices")
        return gameui_choices() ? 0 : 1;
    if (scenario == "gameui_demo")
        return gameui_demo() ? 0 : 1;
    if (scenario == "gameui_ownership")
        return gameui_ownership() ? 0 : 1;
    if (scenario == "gameui_pages")
        return gameui_pages() ? 0 : 1;
    if (scenario == "gameui_cleanup")
        return gameui_partial_bridge() && gameui_cleanup() && gameui_radio_owners() ? 0 : 1;
    if (scenario == "settings_callbacks")
        return settings_callbacks() ? 0 : 1;
    if (scenario == "module_reload")
        return module_reload() ? 0 : 1;
    if (scenario == "require_and_config")
        return require_and_config_limits() ? 0 : 1;
    if (scenario == "menu_owners")
        return menu_owner_tests() ? 0 : 1;
    if (scenario == "menu_bridge_and_libs")
        return menu_bridge_and_libs_tests() ? 0 : 1;
    if (scenario == "list_menu_helpers")
        return list_menu_helpers_tests() ? 0 : 1;
    if (scenario == "directory_watch")
        return directory_watch_unit_tests() ? 0 : 1;
    if (scenario == "unload")
        return unload_handlers_tests() ? 0 : 1;
    if (scenario == "audio_opus")
        return audio_opus_tests() ? 0 : 1;
    if (scenario == "game_ui_map_points")
        return game_ui_map_points_tests() ? 0 : 1;
    if (scenario == "error_messages")
        return error_messages_tests() ? 0 : 1;
    if (scenario == "phone_canvas")
        return phone_canvas_tests() ? 0 : 1;
    if (scenario == "phone_contacts")
        return phone_contacts_tests() ? 0 : 1;
    if (scenario == "phone_home_apps")
        return phone_home_apps_tests() ? 0 : 1;
    if (scenario == "ui_kit")
        return ui_kit_tests() ? 0 : 1;
    if (scenario == "gameui_atlas")
        return gameui_atlas_tests() ? 0 : 1;
    std::fputs(
        "Expected unit, events, storage, input, linux_evdev_input, diagnostics, showcases, timers_hashes, require_and_config, module_reload, settings_callbacks, gameui_cleanup, gameui_pages, gameui_ownership, gameui_demo, gameui_choices, menu_owners, menu_bridge_and_libs, list_menu_helpers, directory_watch, unload, audio_opus, game_ui_map_points, error_messages, phone_canvas, phone_contacts, ui_kit, or gameui_atlas\n",
        stderr);
    return 2;
}
