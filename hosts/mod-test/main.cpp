// vise-mod-test: runs a Luau mod's tests offline against a fake game.
//
// Each `<tests>/*.test.luau` file runs in a fresh copy of the mod's scripts folder with the
// first-party Luau plugin and a fake game: every native in the natives map answers with zeros
// unless the test fakes it (scripts/lib/vise_test.luau talks to this runner over vise.events).
// The exit code is 0 when every test passed, 1 when one failed, 2 when the run could not start.

#include <vise/cash.hpp>
#include <vise/gps_route.hpp>
#include <vise/hud_hint.hpp>
#include <vise/interaction_text.hpp>
#include <vise/model_outfits.hpp>
#include <vise/native_registry.hpp>
#include <vise/objective_text.hpp>
#include <vise/outfit_collections.hpp>
#include <vise/outfit_items.hpp>
#include <vise/ped_spawn.hpp>
#include <vise/text_labels.hpp>
#include <vise/text_messages.hpp>
#include <vise/timecycle_vars.hpp>
#include <vise/vehicle_create.hpp>
#include <vise/offline_core.hpp>
#include <vise/offline_plugin.hpp>
#include <vise.hpp>
#include <vise_luau.h>

#include "../../plugins/luau/src/guarded_read.hpp"
#include "../../plugins/luau/src/storage.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using vise::luau::DataArray;
using vise::luau::DataObject;
using vise::luau::DataValue;

constexpr std::size_t max_recorded_calls = 64;
constexpr std::size_t max_reply_calls = 64;
constexpr std::size_t max_log_lines = 4096;
constexpr std::size_t max_captured_str_bytes = 1024;
constexpr std::size_t max_captured_buf_bytes = 64;
constexpr std::size_t max_out_buf_bytes = 1024;
constexpr std::size_t max_captured_events = 256;
constexpr const char* test_prefix = "vise_test__";

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

fs::path from_utf8(const std::string& text)
{
    return fs::path(std::u8string(text.begin(), text.end()));
}

fs::path executable_path()
{
#if defined(_WIN32)
    std::vector<wchar_t> buffer(32768);
    const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size())
        throw std::runtime_error("could not locate the vise-mod-test executable");
    return fs::path(buffer.data(), buffer.data() + length);
#else
    return fs::canonical("/proc/self/exe");
#endif
}

bool read_text(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

bool write_text(const fs::path& path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

std::vector<std::string> split_types(std::string_view list)
{
    std::vector<std::string> out;
    std::string current;
    for (const char c : list) {
        if (c == ',') {
            out.push_back(current);
            current.clear();
        } else if (c != ' ' && c != '\t') {
            current.push_back(c);
        }
    }
    if (!current.empty() || !out.empty())
        out.push_back(current);
    return out;
}

const DataValue* field(const DataValue& object, const char* name)
{
    if (!object.is_object())
        return nullptr;
    const auto& map = std::get<DataObject>(object.value);
    const auto it = map.find(name);
    return it == map.end() ? nullptr : &it->second;
}

std::string text_field(const DataValue& object, const char* name)
{
    const auto* v = field(object, name);
    return (v != nullptr && v->is_string()) ? std::get<std::string>(v->value) : std::string{};
}

uint32_t f32_bits(double value)
{
    return std::bit_cast<uint32_t>(static_cast<float>(value));
}

double from_f32_bits(uint64_t cell)
{
    return static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(cell)));
}

// Turns typed values into native return cells, the way the Luau plugin reads them back.
bool encode_returns(std::string_view kind, const DataArray& values, std::vector<uint64_t>& cells,
                    std::string& error)
{
    std::size_t next = 0;
    const auto number = [&](double& out) -> bool {
        if (next >= values.size()) {
            error = "fewer values than the types '" + std::string(kind) + "' need";
            return false;
        }
        const auto& v = values[next++];
        if (v.is_bool()) {
            out = std::get<bool>(v.value) ? 1.0 : 0.0;
            return true;
        }
        if (!v.is_number() || !std::isfinite(std::get<double>(v.value))) {
            error = "value " + std::to_string(next) + " must be a number";
            return false;
        }
        out = std::get<double>(v.value);
        return true;
    };
    cells.clear();
    for (const auto& type : split_types(kind)) {
        double a = 0, b = 0, c = 0;
        if (type == "i32" || type == "int") {
            if (!number(a))
                return false;
            cells.push_back(static_cast<uint32_t>(static_cast<int32_t>(a)));
        } else if (type == "u32") {
            if (!number(a))
                return false;
            cells.push_back(static_cast<uint32_t>(a));
        } else if (type == "i64") {
            if (!number(a))
                return false;
            cells.push_back(static_cast<uint64_t>(static_cast<int64_t>(a)));
        } else if (type == "u64") {
            if (!number(a))
                return false;
            cells.push_back(static_cast<uint64_t>(a));
        } else if (type == "f32" || type == "float") {
            if (!number(a))
                return false;
            cells.push_back(f32_bits(a));
        } else if (type == "b" || type == "bool") {
            if (!number(a))
                return false;
            cells.push_back(a != 0.0 ? 1u : 0u);
        } else if (type == "h" || type == "handle") {
            if (!number(a))
                return false;
            cells.push_back(static_cast<uint64_t>(a));
            cells.push_back(0u);
        } else if (type == "v3" || type == "vec3") {
            if (!number(a) || !number(b) || !number(c))
                return false;
            cells.push_back(static_cast<uint64_t>(f32_bits(a)) | (static_cast<uint64_t>(f32_bits(b)) << 32u));
            cells.push_back(f32_bits(c));
        } else {
            error = "unknown return type '" + type + "' (use i32, u32, i64, u64, f32, b, h or v3)";
            return false;
        }
    }
    if (cells.size() > vise::core::NativeCallContext::max_native_returns) {
        error = "a native returns at most 4 cells";
        return false;
    }
    if (next != values.size()) {
        error = "more values than the types '" + std::string(kind) + "' take";
        return false;
    }
    return true;
}

struct RecordedCall {
    std::vector<uint64_t> cells;
    std::map<std::size_t, std::string> strings;
    std::map<std::size_t, std::vector<uint8_t>> bufs;
};

struct OutBufWrite {
    std::size_t slot = 0;
    std::vector<uint8_t> bytes;
};

bool encode_out_buf(std::string_view kind, const DataArray& values, std::vector<uint8_t>& out,
                    std::string& error)
{
    out.clear();
    const auto append_le = [&](auto val) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&val);
        out.insert(out.end(), raw, raw + sizeof(val));
    };
    std::size_t next = 0;
    const auto number = [&](double& v_out) -> bool {
        if (next >= values.size()) {
            error = "fewer values than the types '" + std::string(kind) + "' need";
            return false;
        }
        const auto& v = values[next++];
        if (v.is_bool()) {
            v_out = std::get<bool>(v.value) ? 1.0 : 0.0;
            return true;
        }
        if (!v.is_number() || !std::isfinite(std::get<double>(v.value))) {
            error = "value " + std::to_string(next) + " must be a number";
            return false;
        }
        v_out = std::get<double>(v.value);
        return true;
    };
    const auto types = split_types(kind);
    if (types.size() == 1u && types[0] == "bytes") {
        for (const auto& v : values) {
            if (!v.is_number() || !std::isfinite(std::get<double>(v.value))) {
                error = "bytes values must be numbers 0..255";
                return false;
            }
            const double d = std::get<double>(v.value);
            if (d < 0.0 || d > 255.0) {
                error = "bytes values must be in 0..255";
                return false;
            }
            out.push_back(static_cast<uint8_t>(d));
        }
        if (out.size() > max_out_buf_bytes) {
            error = "out-buffer payload exceeds " + std::to_string(max_out_buf_bytes) + " bytes";
            return false;
        }
        return true;
    }
    for (const auto& type : types) {
        double a = 0, b = 0, c = 0;
        if (type == "i32" || type == "int") {
            if (!number(a))
                return false;
            append_le(static_cast<int32_t>(a));
        } else if (type == "u32") {
            if (!number(a))
                return false;
            append_le(static_cast<uint32_t>(a));
        } else if (type == "i64") {
            if (!number(a))
                return false;
            append_le(static_cast<int64_t>(a));
        } else if (type == "u64") {
            if (!number(a))
                return false;
            append_le(static_cast<uint64_t>(a));
        } else if (type == "f32" || type == "float") {
            if (!number(a))
                return false;
            append_le(static_cast<float>(a));
        } else if (type == "b" || type == "bool") {
            if (!number(a))
                return false;
            append_le(static_cast<uint32_t>(a != 0.0 ? 1u : 0u));
        } else if (type == "v3" || type == "vec3") {
            if (!number(a) || !number(b) || !number(c))
                return false;
            append_le(static_cast<float>(a));
            append_le(static_cast<float>(b));
            append_le(static_cast<float>(c));
        } else if (type == "str" || type == "string") {
            if (next >= values.size() || !values[next].is_string()) {
                error = "str out-buffer value must be a string";
                return false;
            }
            const auto& s = std::get<std::string>(values[next++].value);
            out.insert(out.end(), s.begin(), s.end());
            out.push_back(0u);
        } else {
            error = "unknown out-buffer type '" + type + "' (use i32, u32, i64, u64, f32, b, v3, str or bytes)";
            return false;
        }
    }
    if (out.size() > max_out_buf_bytes) {
        error = "out-buffer payload exceeds " + std::to_string(max_out_buf_bytes) + " bytes";
        return false;
    }
    if (next != values.size()) {
        error = "more values than the types '" + std::string(kind) + "' take";
        return false;
    }
    return true;
}

// Reads recorded argument cells with a signature's argument types.
bool decode_args(std::string_view signature, const RecordedCall& call, DataArray& out,
                 std::string& error)
{
    const auto& cells = call.cells;
    std::size_t next = 0;
    out.clear();
    if (signature.empty()) {
        for (const auto cell : cells)
            out.emplace_back(static_cast<double>(cell));
        return true;
    }
    const auto take = [&]() -> uint64_t { return next < cells.size() ? cells[next++] : 0u; };
    for (const auto& type : split_types(signature)) {
        if (type == "i32" || type == "int") {
            out.emplace_back(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(take()))));
        } else if (type == "u32") {
            out.emplace_back(static_cast<double>(static_cast<uint32_t>(take())));
        } else if (type == "i64") {
            out.emplace_back(static_cast<double>(static_cast<int64_t>(take())));
        } else if (type == "u64" || type == "ptr") {
            out.emplace_back(static_cast<double>(take()));
        } else if (type == "str" || type == "string") {
            const std::size_t slot = next;
            const uint64_t addr = take();
            if (const auto it = call.strings.find(slot); it != call.strings.end()) {
                out.emplace_back(it->second);
            } else if (addr == 0u) {
                out.emplace_back(nullptr);
            } else {
                out.emplace_back(static_cast<double>(addr));
            }
        } else if (type == "buf" || type == "buffer" || type == "sbuf" || type.starts_with("buf:")) {
            std::size_t want = max_captured_buf_bytes;
            if (type.starts_with("buf:")) {
                const auto num = type.substr(4u);
                char* end = nullptr;
                const unsigned long parsed = std::strtoul(num.c_str(), &end, 10);
                if (num.empty() || end == num.c_str() || *end != '\0' || parsed == 0ul ||
                    parsed > max_captured_buf_bytes) {
                    error = "invalid buf length in '" + type + "' (use 1.." +
                            std::to_string(max_captured_buf_bytes) + ")";
                    return false;
                }
                want = static_cast<std::size_t>(parsed);
            }
            const std::size_t slot = next;
            const uint64_t addr = take();
            if (const auto it = call.bufs.find(slot); it != call.bufs.end()) {
                DataArray bytes;
                const std::size_t count = std::min(want, it->second.size());
                bytes.reserve(count);
                for (std::size_t b = 0; b < count; ++b)
                    bytes.emplace_back(static_cast<double>(it->second[b]));
                out.emplace_back(std::move(bytes));
            } else if (addr == 0u) {
                out.emplace_back(nullptr);
            } else {
                out.emplace_back(static_cast<double>(addr));
            }
        } else if (type == "f32" || type == "float") {
            out.emplace_back(from_f32_bits(take()));
        } else if (type == "b" || type == "bool") {
            out.emplace_back(static_cast<uint32_t>(take()) != 0u);
        } else if (type == "h" || type == "handle") {
            const uint64_t lo = take();
            (void)take();
            out.emplace_back(static_cast<double>(lo));
        } else if (type == "v3" || type == "vec3") {
            const uint64_t xy = take();
            const uint64_t z = take();
            DataObject v;
            v["x"] = DataValue(from_f32_bits(xy));
            v["y"] = DataValue(from_f32_bits(xy >> 32u));
            v["z"] = DataValue(from_f32_bits(z));
            out.emplace_back(std::move(v));
        } else {
            error = "unknown argument type '" + type + "' (use i32, u32, i64, u64, f32, b, h, v3, str or buf)";
            return false;
        }
    }
    return true;
}

struct FakeNative {
    uint64_t hash = 0;
    std::string name;
    bool faked = false;
    std::vector<uint64_t> returns;
    std::vector<std::vector<uint64_t>> return_sequence;
    std::size_t sequence_cursor = 0;
    std::vector<OutBufWrite> out_bufs;
    std::deque<RecordedCall> calls;
};

struct RecordedEvent {
    std::string name;
    std::string payload_json;
};

struct Result {
    std::string name;
    bool ok = false;
    std::string message;
    double duration_ms = 0.0;
};

// VISE's own natives (VISE::_...). In the game the core offers each once it finds the game
// code it needs; offline they answer zeros like every other native, so a mod that uses them
// can be tested, and faked.
constexpr std::pair<uint64_t, const char*> vise_builtin_natives[] = {
    {vise::core::cash_native_hash, vise::core::cash_native_name},
    {vise::core::gps_route_native_hash, vise::core::gps_route_native_name},
    {vise::core::hud_hint_native_hash, vise::core::hud_hint_native_name},
    {vise::core::interaction_text_native_hash, vise::core::interaction_text_native_name},
    {vise::core::model_outfit_request_native_hash, vise::core::model_outfit_request_native_name},
    {vise::core::objective_show_native_hash, vise::core::objective_show_native_name},
    {vise::core::objective_clear_native_hash, vise::core::objective_clear_native_name},
    {vise::core::outfit_collection_load_native_hash, vise::core::outfit_collection_load_native_name},
    {vise::core::outfit_collection_item_native_hash, vise::core::outfit_collection_item_native_name},
    {vise::core::ped_spawn_native_hash, vise::core::ped_spawn_native_name},
    {vise::core::text_label_set_native_hash, vise::core::text_label_set_native_name},
    {vise::core::text_label_clear_native_hash, vise::core::text_label_clear_native_name},
    {vise::core::text_label_get_native_hash, vise::core::text_label_get_native_name},
    {vise::core::text_message_add_native_hash, vise::core::text_message_add_native_name},
    {vise::core::timecycle_var_set_native_hash, vise::core::timecycle_var_set_native_name},
    {vise::core::timecycle_var_clear_native_hash, vise::core::timecycle_var_clear_native_name},
    {vise::core::timecycle_var_get_native_hash, vise::core::timecycle_var_get_native_name},
    {vise::core::vehicle_create_native_hash, vise::core::vehicle_create_native_name},
};

// The fake game and what one test file reported.
// The events vise_test sends; Game keeps one subscription for each.
constexpr const char* test_events[] = {"vise_test:fake",   "vise_test:unfake", "vise_test:reset",
                                       "vise_test:calls",  "vise_test:logged", "vise_test:result",
                                       "vise_test:done",   "vise_test:key",    "vise_test:pad",   "vise_test:fake_out_buf",
                                       "vise_test:fake_seq", "vise_test:events", "vise_test:clear_events",
                                       "vise_test:reload",   "vise_test:storage_seed", "vise_test:storage_read"};

struct Game {
    std::vector<std::unique_ptr<FakeNative>> natives;
    std::map<std::string, FakeNative*, std::less<>> by_name;
    std::vector<std::string> logs;
    std::vector<std::string> script_errors;
    std::vector<Result> results;
    std::deque<RecordedEvent> captured_events;
    bool done = false;
    bool verbose = false;
    bool quiet = false;
    std::chrono::steady_clock::time_point last_result_time = std::chrono::steady_clock::now();
    bool error_detail = false; // the last error line began a script failure
    std::string copy_name;     // the test's file name in the workspace...
    std::string shown_name;    // ...and as messages show it
    fs::path workspace;
    unsigned reload_generation = 0;
    const vise_host_api_v1* host = nullptr;
    vise_luau_set_test_key_fn set_test_key = nullptr; // null with an older plugin
    vise_luau_set_test_pad_fn set_test_pad = nullptr;

    // Every key up and the controller unplugged; afterwards only the tests press anything.
    void reset_input() const
    {
        if (set_test_key != nullptr)
            (void)set_test_key(vise::view(std::string_view{}), 0);
        if (set_test_pad != nullptr)
            (void)set_test_pad(vise::view(std::string_view{}), 0.0f);
    }
    vise_handle_t subscriptions[std::size(test_events)]{};
    vise_handle_t wildcard_subscription{};

    void reset_fakes()
    {
        for (auto& n : natives) {
            n->faked = false;
            n->returns.clear();
            n->return_sequence.clear();
            n->sequence_cursor = 0;
            n->out_bufs.clear();
            n->calls.clear();
        }
    }
};

Game* active_game = nullptr;

vise_status_t fake_native(void* user, vise::core::NativeCallContext& ctx) noexcept
{
    auto& native = *static_cast<FakeNative*>(user);
    try {
        RecordedCall recorded;
        recorded.cells.assign(ctx.args.begin(), ctx.args.begin() + ctx.arg_count);
        char str_buf[max_captured_str_bytes];
        uint8_t raw_buf[max_captured_buf_bytes];
        for (std::size_t i = 0; i < ctx.arg_count; ++i) {
            const uint64_t addr = ctx.args[i];
            if (addr < 0x10000u)
                continue;
            const auto str_read = vise::luau::read_c_string(addr, str_buf, sizeof(str_buf));
            if (str_read.ok)
                recorded.strings.emplace(i, std::string(str_buf, str_read.length));
            // Capture bounded raw bytes for buf arguments, shrinking if near a page end.
            for (std::size_t probe : {max_captured_buf_bytes, std::size_t{32}, std::size_t{16},
                                      std::size_t{8}, std::size_t{4}, std::size_t{1}}) {
                if (vise::luau::read_bytes(addr, raw_buf, probe)) {
                    recorded.bufs.emplace(i, std::vector<uint8_t>(raw_buf, raw_buf + probe));
                    break;
                }
            }
        }
        if (native.calls.size() >= max_recorded_calls)
            native.calls.pop_front();
        native.calls.push_back(std::move(recorded));
    } catch (...) {
    }
    for (const auto& out : native.out_bufs) {
        if (out.slot < ctx.arg_count && !out.bytes.empty() && ctx.args[out.slot] >= 0x10000u) {
            uint8_t probe[max_out_buf_bytes];
            if (out.bytes.size() <= sizeof(probe) &&
                vise::luau::read_bytes(ctx.args[out.slot], probe, out.bytes.size())) {
                std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.args[out.slot])),
                            out.bytes.data(), out.bytes.size());
            }
        }
    }
    if (!native.return_sequence.empty()) {
        const std::size_t idx = std::min(native.sequence_cursor, native.return_sequence.size() - 1u);
        const auto& seq = native.return_sequence[idx];
        if (native.sequence_cursor + 1u < native.return_sequence.size())
            ++native.sequence_cursor;
        ctx.return_count = static_cast<uint32_t>(seq.size());
        for (std::size_t i = 0; i < seq.size(); ++i)
            ctx.returns[i] = seq[i];
    } else if (native.faked) {
        ctx.return_count = static_cast<uint32_t>(native.returns.size());
        for (std::size_t i = 0; i < native.returns.size(); ++i)
            ctx.returns[i] = native.returns[i];
    }
    return VISE_OK;
}

void log_sink(void* user, vise_log_level_t level, vise_str_view_t message) noexcept
{
    auto& game = *static_cast<Game*>(user);
    try {
        const std::string text = message.data ? std::string(message.data, message.len) : std::string{};
        if (level >= VISE_LOG_ERROR) {
            // A script failure is a "Luau ... failed" line, then the error and stack lines.
            if (text.starts_with("Luau ")) {
                game.script_errors.push_back(text);
                game.error_detail = true;
            } else if (game.error_detail && !game.script_errors.empty()) {
                game.script_errors.back() += "\n     " + text;
            }
            std::string shown = text;
            if (!game.copy_name.empty()) {
                for (auto at = shown.find(game.copy_name); at != std::string::npos;
                     at = shown.find(game.copy_name, at + game.shown_name.size()))
                    shown.replace(at, game.copy_name.size(), game.shown_name);
            }
            if (!game.quiet)
                std::fprintf(stdout, "  [error] %s\n", shown.c_str());
        } else if (level == VISE_LOG_WARN) {
            game.error_detail = false;
            if (!game.quiet)
                std::fprintf(stdout, "  [warning] %s\n", text.c_str());
        } else {
            game.error_detail = false;
            if (game.logs.size() < max_log_lines)
                game.logs.push_back(text);
            if (game.verbose && !game.quiet)
                std::fprintf(stdout, "  [log] %s\n", text.c_str());
        }
    } catch (...) {
    }
}

void reply(Game& game, const DataValue& payload)
{
    std::string json;
    if (!vise::luau::serialize_json(payload, json, VISE_EVENT_MAX_PAYLOAD_BYTES)) {
        DataObject too_big;
        too_big["error"] = DataValue(std::string("the answer is too large; ask for fewer calls"));
        (void)vise::luau::serialize_json(DataValue(std::move(too_big)), json, VISE_EVENT_MAX_PAYLOAD_BYTES);
    }
    (void)vise::Host(game.host).emit_event("vise_test:reply", json);
}

void reply_error(Game& game, std::string message)
{
    DataObject o;
    o["error"] = DataValue(std::move(message));
    reply(game, DataValue(std::move(o)));
}

FakeNative* find_native(Game& game, const std::string& name)
{
    const auto it = game.by_name.find(name);
    return it == game.by_name.end() ? nullptr : it->second;
}

void on_test_event(void* user, vise_str_view_t name_view, vise_str_view_t payload_view) noexcept
{
    auto& game = *static_cast<Game*>(user);
    try {
        const std::string_view name(name_view.data ? name_view.data : "", name_view.len);
        DataValue payload;
        if (payload_view.len != 0 &&
            !vise::luau::parse_json(std::string_view(payload_view.data, payload_view.len), payload,
                                    VISE_EVENT_MAX_PAYLOAD_BYTES)) {
            reply_error(game, "the runner could not read the request");
            return;
        }
        if (name == "vise_test:fake") {
            const auto native_name = text_field(payload, "native");
            auto* native = find_native(game, native_name);
            if (native == nullptr) {
                reply_error(game, "unknown native '" + native_name + "'");
                return;
            }
            const auto* list = field(payload, "values");
            const DataArray empty;
            const auto& values = (list != nullptr && list->is_array()) ? std::get<DataArray>(list->value) : empty;
            std::vector<uint64_t> cells;
            std::string error;
            if (!encode_returns(text_field(payload, "kind"), values, cells, error)) {
                reply_error(game, native_name + ": " + error);
                return;
            }
            native->faked = true;
            native->returns = std::move(cells);
            native->return_sequence.clear();
            native->sequence_cursor = 0;
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:unfake") {
            const auto native_name = text_field(payload, "native");
            auto* native = find_native(game, native_name);
            if (native == nullptr) {
                reply_error(game, "unknown native '" + native_name + "'");
                return;
            }
            native->faked = false;
            native->returns.clear();
            native->return_sequence.clear();
            native->sequence_cursor = 0;
            native->out_bufs.clear();
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:fake_out_buf") {
            const auto native_name = text_field(payload, "native");
            auto* native = find_native(game, native_name);
            if (native == nullptr) {
                reply_error(game, "unknown native '" + native_name + "'");
                return;
            }
            const auto* arg_field = field(payload, "arg");
            if (arg_field == nullptr || !arg_field->is_number()) {
                reply_error(game, native_name + ": arg index must be a 1-based integer");
                return;
            }
            const double raw_arg = std::get<double>(arg_field->value);
            if (!std::isfinite(raw_arg) || raw_arg < 1.0 || raw_arg > static_cast<double>(VISE_NATIVE_MAX_ARGS)) {
                reply_error(game, native_name + ": arg index out of range (1.." +
                                      std::to_string(VISE_NATIVE_MAX_ARGS) + ")");
                return;
            }
            const auto slot = static_cast<std::size_t>(raw_arg) - 1u;
            const auto* list = field(payload, "values");
            const DataArray empty;
            const auto& values = (list != nullptr && list->is_array()) ? std::get<DataArray>(list->value) : empty;
            std::vector<uint8_t> bytes;
            std::string error;
            if (!encode_out_buf(text_field(payload, "kind"), values, bytes, error)) {
                reply_error(game, native_name + ": " + error);
                return;
            }
            auto it = std::find_if(native->out_bufs.begin(), native->out_bufs.end(),
                                   [slot](const OutBufWrite& w) { return w.slot == slot; });
            if (bytes.empty()) {
                if (it != native->out_bufs.end())
                    native->out_bufs.erase(it);
            } else if (it != native->out_bufs.end()) {
                it->bytes = std::move(bytes);
            } else {
                native->out_bufs.push_back(OutBufWrite{slot, std::move(bytes)});
            }
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:key") {
            const auto key = text_field(payload, "key");
            const auto* down = field(payload, "down");
            if (game.set_test_key == nullptr) {
                reply_error(game, "this Luau plugin cannot fake keys (build a newer VISE)");
                return;
            }
            if (key.empty() || down == nullptr || !down->is_bool()) {
                reply_error(game, "a key needs a name and down = true or false");
                return;
            }
            if (game.set_test_key(vise::view(key), std::get<bool>(down->value) ? 1 : 0) != VISE_OK) {
                reply_error(game, "unknown key '" + key + "' (use the names vise.input takes)");
                return;
            }
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:pad") {
            const auto control = text_field(payload, "name");
            const auto* value = field(payload, "value");
            if (game.set_test_pad == nullptr) {
                reply_error(game, "this Luau plugin cannot fake a controller (build a newer VISE)");
                return;
            }
            if (control.empty() || value == nullptr || !value->is_number()) {
                reply_error(game, "a controller input needs a name and a value");
                return;
            }
            const double amount = std::get<double>(value->value);
            if (game.set_test_pad(vise::view(control), static_cast<float>(amount)) != VISE_OK) {
                reply_error(game, "unknown controller button or axis '" + control +
                                      "', or a value out of range (sticks -1..1, triggers 0..1)");
                return;
            }
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:fake_seq") {
            const auto native_name = text_field(payload, "native");
            auto* native = find_native(game, native_name);
            if (native == nullptr) {
                reply_error(game, "unknown native '" + native_name + "'");
                return;
            }
            const auto* results_field = field(payload, "results");
            if (results_field == nullptr || !results_field->is_array() ||
                std::get<DataArray>(results_field->value).empty()) {
                reply_error(game, native_name + ": fake_seq needs a non-empty array of results");
                return;
            }
            const auto kind = text_field(payload, "kind");
            std::vector<std::vector<uint64_t>> encoded;
            for (const auto& entry : std::get<DataArray>(results_field->value)) {
                DataArray step_values;
                if (entry.is_array()) {
                    step_values = std::get<DataArray>(entry.value);
                } else {
                    step_values.push_back(entry);
                }
                std::vector<uint64_t> cells;
                std::string error;
                if (!encode_returns(kind, step_values, cells, error)) {
                    reply_error(game, native_name + ": " + error);
                    return;
                }
                encoded.push_back(std::move(cells));
            }
            native->faked = true;
            native->returns.clear();
            native->return_sequence = std::move(encoded);
            native->sequence_cursor = 0;
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:events") {
            const auto filter_name = text_field(payload, "name");
            DataArray out_events;
            for (const auto& ev : game.captured_events) {
                if (!filter_name.empty() && ev.name != filter_name)
                    continue;
                DataObject item;
                item["name"] = DataValue(ev.name);
                if (!ev.payload_json.empty()) {
                    DataValue parsed;
                    if (vise::luau::parse_json(ev.payload_json, parsed, VISE_EVENT_MAX_PAYLOAD_BYTES))
                        item["payload"] = std::move(parsed);
                    else
                        item["payload"] = DataValue(ev.payload_json);
                }
                out_events.emplace_back(std::move(item));
            }
            DataObject o;
            o["events"] = DataValue(std::move(out_events));
            reply(game, DataValue(std::move(o)));
        } else if (name == "vise_test:clear_events") {
            game.captured_events.clear();
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:reset") {
            game.reset_fakes();
            game.reset_input();
            game.captured_events.clear();
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:calls") {
            const auto native_name = text_field(payload, "native");
            auto* native = find_native(game, native_name);
            if (native == nullptr) {
                reply_error(game, "unknown native '" + native_name + "'");
                return;
            }
            DataArray calls;
            const std::size_t skip =
                native->calls.size() > max_reply_calls ? native->calls.size() - max_reply_calls : 0u;
            for (std::size_t i = skip; i < native->calls.size(); ++i) {
                DataArray args;
                std::string error;
                if (!decode_args(text_field(payload, "signature"), native->calls[i], args, error)) {
                    reply_error(game, native_name + ": " + error);
                    return;
                }
                calls.emplace_back(std::move(args));
            }
            DataObject o;
            o["calls"] = DataValue(std::move(calls));
            reply(game, DataValue(std::move(o)));
        } else if (name == "vise_test:logged") {
            const auto text = text_field(payload, "text");
            double count = 0;
            for (const auto& line : game.logs) {
                if (!text.empty() && line.find(text) != std::string::npos)
                    ++count;
            }
            DataObject o;
            o["count"] = DataValue(count);
            reply(game, DataValue(std::move(o)));
        } else if (name == "vise_test:result") {
            Result r;
            r.name = text_field(payload, "name");
            const auto* ok = field(payload, "ok");
            r.ok = ok != nullptr && ok->is_bool() && std::get<bool>(ok->value);
            r.message = text_field(payload, "message");
            const auto now = std::chrono::steady_clock::now();
            r.duration_ms = std::chrono::duration<double, std::milli>(now - game.last_result_time).count();
            game.last_result_time = now;
            game.results.push_back(std::move(r));
        } else if (name == "vise_test:reload") {
            const auto target = text_field(payload, "script");
            auto bump_file = [&](const fs::path& file_path) -> bool {
                std::string contents;
                if (!read_text(file_path, contents))
                    return false;
                const std::string marker = "\n-- vise_test_reload_";
                const auto pos = contents.rfind(marker);
                if (pos != std::string::npos && contents.find('\n', pos + 1u) == contents.size() - 1u)
                    contents.erase(pos);
                contents += marker + std::to_string(++game.reload_generation) + "\n";
                return write_text(file_path, contents);
            };
            std::size_t reloaded = 0;
            if (!target.empty()) {
                if (target.find('/') != std::string::npos || target.find('\\') != std::string::npos ||
                    target.find("..") != std::string::npos) {
                    reply_error(game, "reload script name must be a plain filename");
                    return;
                }
                std::string filename = target;
                if (!filename.ends_with(".luau"))
                    filename += ".luau";
                if (filename == game.copy_name) {
                    reply_error(game, "cannot reload the active test file itself");
                    return;
                }
                const fs::path file_path = game.workspace / from_utf8(filename);
                std::error_code ec;
                if (!fs::is_regular_file(file_path, ec)) {
                    reply_error(game, "script '" + filename + "' not found in mod workspace");
                    return;
                }
                if (!bump_file(file_path)) {
                    reply_error(game, "could not rewrite '" + filename + "' for reload");
                    return;
                }
                reloaded = 1;
            } else {
                std::error_code ec;
                for (const auto& entry : fs::directory_iterator(game.workspace, ec)) {
                    if (!entry.is_regular_file(ec))
                        continue;
                    const auto fname = utf8(entry.path().filename());
                    if (!fname.ends_with(".luau") || fname == game.copy_name)
                        continue;
                    if (!bump_file(entry.path())) {
                        reply_error(game, "could not rewrite '" + fname + "' for reload");
                        return;
                    }
                    ++reloaded;
                }
                if (reloaded == 0u) {
                    reply_error(game, "no mod scripts found to reload");
                    return;
                }
            }
            DataObject o;
            o["reloaded"] = DataValue(static_cast<double>(reloaded));
            reply(game, DataValue(std::move(o)));
        } else if (name == "vise_test:storage_seed") {
            const auto stem = text_field(payload, "stem");
            const auto* data = field(payload, "data");
            if (stem.empty() || data == nullptr || !data->is_object()) {
                reply_error(game, "storage_seed needs a script stem and a table");
                return;
            }
            const auto storage_path = vise::luau::resolve_storage_path(game.workspace, stem);
            if (!storage_path) {
                reply_error(game, "invalid storage stem '" + stem + "'");
                return;
            }
            std::string json;
            if (!vise::luau::serialize_json(*data, json, vise::luau::max_storage_bytes)) {
                reply_error(game, "could not serialize storage_seed table");
                return;
            }
            std::error_code ec;
            fs::create_directories(storage_path->parent_path(), ec);
            if (ec || !write_text(*storage_path, json)) {
                reply_error(game, "could not write storage file for '" + stem + "'");
                return;
            }
            reply(game, DataValue(DataObject{}));
        } else if (name == "vise_test:storage_read") {
            const auto stem = text_field(payload, "stem");
            if (stem.empty()) {
                reply_error(game, "storage_read needs a script stem");
                return;
            }
            const auto storage_path = vise::luau::resolve_storage_path(game.workspace, stem);
            if (!storage_path) {
                reply_error(game, "invalid storage stem '" + stem + "'");
                return;
            }
            DataObject o;
            std::error_code ec;
            if (!fs::is_regular_file(*storage_path, ec)) {
                o["exists"] = DataValue(false);
                o["data"] = DataValue(DataObject{});
                reply(game, DataValue(std::move(o)));
                return;
            }
            std::string text;
            DataValue parsed;
            if (!read_text(*storage_path, text) ||
                !vise::luau::parse_json(text, parsed, vise::luau::max_storage_bytes) || !parsed.is_object()) {
                reply_error(game, "could not read storage file for '" + stem + "'");
                return;
            }
            o["exists"] = DataValue(true);
            o["data"] = std::move(parsed);
            reply(game, DataValue(std::move(o)));
        } else if (name == "vise_test:done") {
            game.done = true;
        }
    } catch (...) {
    }
}

void on_any_event(void* user, vise_str_view_t name_view, vise_str_view_t payload_view) noexcept
{
    auto& game = *static_cast<Game*>(user);
    try {
        const std::string_view name(name_view.data ? name_view.data : "", name_view.len);
        if (name.starts_with("vise_test:"))
            return;
        if (game.captured_events.size() >= max_captured_events)
            game.captured_events.pop_front();
        RecordedEvent ev;
        ev.name = std::string(name);
        if (payload_view.data != nullptr && payload_view.len > 0u)
            ev.payload_json.assign(payload_view.data, payload_view.len);
        game.captured_events.push_back(std::move(ev));
    } catch (...) {
    }
}

vise_status_t VISE_CALL fake_game_init(const vise_host_api_v1* host, vise_plugin_info_v1* info) noexcept
{
    const vise::Host api(host);
    if (const auto st = api.check(); st != VISE_OK)
        return st;
    if (active_game == nullptr || !api.has_events())
        return VISE_ERR_NOT_SUPPORTED;
    if (const auto st = vise::fill_info(info, "vise-mod-test", "1.0.0", "VISE"); st != VISE_OK)
        return st;
    active_game->host = host;
    for (std::size_t i = 0; i < std::size(test_events); ++i) {
        if (const auto st = api.subscribe_event(test_events[i], on_test_event, active_game,
                                                &active_game->subscriptions[i]);
            st != VISE_OK)
            return st;
    }
    if (const auto st = api.subscribe_event("*", on_any_event, active_game,
                                            &active_game->wildcard_subscription);
        st != VISE_OK)
        return st;
    return VISE_OK;
}

void VISE_CALL fake_game_shutdown(const vise_host_api_v1* host) noexcept
{
    if (active_game == nullptr || active_game->host != host)
        return;
    const vise::Host api(host);
    for (auto& handle : active_game->subscriptions) {
        if (vise_handle_valid(handle))
            (void)api.unsubscribe_event(handle);
        handle = {};
    }
    if (vise_handle_valid(active_game->wildcard_subscription))
        (void)api.unsubscribe_event(active_game->wildcard_subscription);
    active_game->wildcard_subscription = {};
    active_game->host = nullptr;
}

struct Options {
    fs::path mod;
    fs::path tests;
    fs::path lib;
    fs::path natives;
    fs::path plugin;
    std::string filter;
    std::string json_out;
    fs::path junit_out;
    double seconds = 120.0;
    double tick = 0.05;
    bool verbose = false;
    bool keep = false;
};

[[noreturn]] void usage(const std::string& problem)
{
    throw std::invalid_argument(
        problem +
        "\nusage: vise-mod-test <mod scripts folder> [--tests <folder>] [--filter <text>]\n"
        "                     [--seconds <game seconds per file>] [--tick <seconds>] [--verbose] [--keep]\n"
        "                     [--json <path|->] [--junit <path>]\n"
        "                     [--lib <VISE scripts/lib>] [--natives <natives.json>] [--plugin <vise-luau>]");
}

fs::path first_existing(std::initializer_list<fs::path> candidates)
{
    for (const auto& p : candidates) {
        std::error_code ec;
        if (!p.empty() && fs::exists(p, ec))
            return p;
    }
    return {};
}

Options parse_options(const std::vector<std::string>& args)
{
    Options o;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        const auto value = [&]() -> std::string {
            if (i + 1 >= args.size())
                usage(a + " needs a value");
            return args[++i];
        };
        if (a == "--tests")
            o.tests = from_utf8(value());
        else if (a == "--lib")
            o.lib = from_utf8(value());
        else if (a == "--natives")
            o.natives = from_utf8(value());
        else if (a == "--plugin")
            o.plugin = from_utf8(value());
        else if (a == "--filter")
            o.filter = value();
        else if (a == "--json")
            o.json_out = value();
        else if (a == "--junit")
            o.junit_out = from_utf8(value());
        else if (a == "--seconds" || a == "--tick") {
            const auto text = value();
            char* end = nullptr;
            const double v = std::strtod(text.c_str(), &end);
            // Under a millisecond a tick would take ages to cover --seconds, or never get there
            // (once elapsed + tick == elapsed, time stops), so both have bounds.
            const bool tick = a == "--tick";
            if (end == text.c_str() || *end != '\0' || !std::isfinite(v) || v < 0.001 ||
                v > (tick ? 1.0 : 3600.0))
                usage(tick ? "--tick needs 0.001 to 1 seconds" : "--seconds needs 0.001 to 3600 seconds");
            (a == "--seconds" ? o.seconds : o.tick) = v;
        } else if (a == "--verbose")
            o.verbose = true;
        else if (a == "--keep")
            o.keep = true;
        else if (a.starts_with("--"))
            usage("unknown option " + a);
        else if (o.mod.empty())
            o.mod = from_utf8(a);
        else
            usage("one mod folder at a time");
    }
    if (o.mod.empty())
        usage("give the mod's scripts folder");
    std::error_code ec;
    o.mod = fs::absolute(o.mod, ec);
    if (!fs::is_directory(o.mod, ec))
        usage("'" + utf8(o.mod) + "' is not a folder");
    if (o.tests.empty())
        o.tests = o.mod / "tests";
    o.tests = fs::absolute(o.tests, ec);

    const auto bin = executable_path().parent_path();
    if (o.plugin.empty())
        o.plugin = first_existing({bin / "vise-luau.asi", bin / "vise-luau.so", bin / "libvise-luau.so"});
    if (o.lib.empty())
        o.lib = first_existing({bin.parent_path() / "scripts" / "lib" / "vise_test.luau",
                                bin / "scripts" / "lib" / "vise_test.luau"})
                    .parent_path();
    if (o.natives.empty())
        o.natives = first_existing({bin.parent_path() / "profiles" / "natives.1.0.2.1.json",
                                    bin / "profiles" / "natives.1.0.2.1.json"});
    if (o.plugin.empty() || !fs::is_regular_file(o.plugin, ec))
        usage("could not find the Luau plugin next to vise-mod-test; pass --plugin");
    if (o.lib.empty() || !fs::is_regular_file(o.lib / "vise_test.luau", ec))
        usage("could not find VISE's scripts/lib (with vise_test.luau); pass --lib");
    if (o.natives.empty() || !fs::is_regular_file(o.natives, ec))
        usage("could not find profiles/natives.1.0.2.1.json; pass --natives");
    return o;
}

// Copies the mod into the workspace: its files and folders, without dot-folders and the tests.
void copy_mod(const Options& o, const fs::path& workspace)
{
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(o.mod, ec)) {
        const auto name = entry.path().filename();
        const auto text = utf8(name);
        if (text.empty() || text.front() == '.' || fs::equivalent(entry.path(), o.tests, ec))
            continue;
        ec.clear();
        if (entry.is_directory(ec)) {
            fs::copy(entry.path(), workspace / name, fs::copy_options::recursive, ec);
        } else if (entry.is_regular_file(ec)) {
            fs::copy_file(entry.path(), workspace / name, ec);
        }
        if (ec)
            throw std::runtime_error("could not copy '" + utf8(entry.path()) + "': " + ec.message());
    }
    // VISE's own modules, unless the mod brings its own copy.
    fs::create_directories(workspace / "lib", ec);
    for (const auto& entry : fs::directory_iterator(o.lib, ec)) {
        if (entry.path().extension() != ".luau" || !entry.is_regular_file())
            continue;
        const auto target = workspace / "lib" / entry.path().filename();
        if (!fs::exists(target))
            fs::copy_file(entry.path(), target, ec);
    }
}

std::string script_stem_for(const fs::path& test_file)
{
    std::string stem = utf8(test_file.filename());
    stem = stem.substr(0, stem.size() - std::string_view(".test.luau").size());
    for (auto& c : stem) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok)
            c = '_';
    }
    return test_prefix + stem;
}

// Points a Luau error at the test file instead of the runner's copy.
std::string rewrite(std::string text, const std::string& stem, const std::string& shown)
{
    const std::string from = stem + ".luau";
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + shown.size()))
        text.replace(at, from.size(), shown);
    return text;
}

// A number of seconds as given on the command line: 0.5, 120, 2.25 (no rounding to whole seconds).
std::string seconds_text(double seconds)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%g", seconds);
    return text;
}

bool on_github_actions()
{
#if defined(_WIN32)
    char value[8]{};
    const DWORD length = GetEnvironmentVariableA("GITHUB_ACTIONS", value, static_cast<DWORD>(sizeof(value)));
    return length == 4 && std::string_view(value, length) == "true";
#else
    const char* value = std::getenv("GITHUB_ACTIONS");
    return value != nullptr && std::string_view(value) == "true";
#endif
}

// `file` is the test file as GitHub wants it (from the workspace); `shown` is how messages name it.
void annotate(const std::string& file, const std::string& shown, const std::string& message)
{
    if (!on_github_actions())
        return;
    std::string line;
    const auto at = message.find(shown + ":");
    if (at != std::string::npos) {
        const auto start = at + shown.size() + 1;
        const auto end = message.find(':', start);
        if (end != std::string::npos)
            line = message.substr(start, end - start);
    }
    // GitHub's workflow command escaping: the message needs %, CR and LF escaped, a property
    // (the file) also its separators, : and , (a drive letter, a comma in a file name).
    const auto escape = [](const std::string& text, bool property) {
        std::string out;
        for (const char c : text) {
            if (c == '%')
                out += "%25";
            else if (c == '\r')
                out += "%0D";
            else if (c == '\n')
                out += "%0A";
            else if (property && c == ':')
                out += "%3A";
            else if (property && c == ',')
                out += "%2C";
            else
                out += c;
        }
        return out;
    };
    const auto escaped = escape(message, false);
    const auto escaped_file = escape(file, true);
    if (!line.empty() && line.find_first_not_of("0123456789") == std::string::npos)
        std::printf("::error file=%s,line=%s::%s\n", escaped_file.c_str(), line.c_str(), escaped.c_str());
    else
        std::printf("::error file=%s::%s\n", escaped_file.c_str(), escaped.c_str());
}

struct FileOutcome {
    std::string file;
    unsigned passed = 0;
    unsigned failed = 0;
    double duration_ms = 0.0;
    std::vector<Result> tests;
};

std::string json_escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 8u);
    for (const unsigned char c : text) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string xml_escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 8u);
    for (const unsigned char c : text) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else if (c == '\'')
            out += "&apos;";
        else if (c == '\t' || c == '\n' || c == '\r' || c >= 0x20u)
            out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string format_json_report(const std::vector<FileOutcome>& outcomes, unsigned total_passed,
                               unsigned total_failed, double total_duration_ms)
{
    std::string out;
    char num[512];
    out += "{\n  \"schema\": \"vise.mod_test_report.v1\",\n";
    std::snprintf(num, sizeof(num), "  \"passed\": %u,\n  \"failed\": %u,\n  \"duration_ms\": %.3f,\n",
                  total_passed, total_failed, total_duration_ms);
    out += num;
    out += "  \"files\": [\n";
    for (std::size_t fi = 0; fi < outcomes.size(); ++fi) {
        const auto& f = outcomes[fi];
        out += "    {\n";
        out += "      \"file\": \"" + json_escape(f.file) + "\",\n";
        std::snprintf(num, sizeof(num),
                      "      \"passed\": %u,\n      \"failed\": %u,\n      \"duration_ms\": %.3f,\n",
                      f.passed, f.failed, f.duration_ms);
        out += num;
        out += "      \"tests\": [\n";
        for (std::size_t ti = 0; ti < f.tests.size(); ++ti) {
            const auto& t = f.tests[ti];
            out += "        {\n";
            out += "          \"name\": \"" + json_escape(t.name) + "\",\n";
            out += std::string("          \"ok\": ") + (t.ok ? "true" : "false") + ",\n";
            std::snprintf(num, sizeof(num), "          \"duration_ms\": %.3f", t.duration_ms);
            out += num;
            if (!t.ok && !t.message.empty()) {
                out += ",\n          \"message\": \"" + json_escape(t.message) + "\"\n";
            } else {
                out += "\n";
            }
            out += (ti + 1u < f.tests.size()) ? "        },\n" : "        }\n";
        }
        out += "      ]\n";
        out += (fi + 1u < outcomes.size()) ? "    },\n" : "    }\n";
    }
    out += "  ]\n}\n";
    return out;
}

std::string format_junit_report(const std::vector<FileOutcome>& outcomes, unsigned total_passed,
                                unsigned total_failed, double total_duration_ms)
{
    std::string out;
    char num[512];
    out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    std::snprintf(num, sizeof(num),
                  "<testsuites tests=\"%u\" failures=\"%u\" time=\"%.6f\">\n",
                  total_passed + total_failed, total_failed, total_duration_ms / 1000.0);
    out += num;
    for (const auto& f : outcomes) {
        out += "  <testsuite name=\"" + xml_escape(f.file) + "\" ";
        std::snprintf(num, sizeof(num), "tests=\"%u\" failures=\"%u\" time=\"%.6f\">\n",
                      f.passed + f.failed, f.failed, f.duration_ms / 1000.0);
        out += num;
        for (const auto& t : f.tests) {
            out += "    <testcase classname=\"" + xml_escape(f.file) + "\" name=\"" + xml_escape(t.name) + "\" ";
            std::snprintf(num, sizeof(num), "time=\"%.6f\"", t.duration_ms / 1000.0);
            out += num;
            if (t.ok) {
                out += " />\n";
            } else {
                out += ">\n      <failure message=\"" + xml_escape(t.message) + "\">" +
                       xml_escape(t.message) + "</failure>\n    </testcase>\n";
            }
        }
        out += "  </testsuite>\n";
    }
    out += "</testsuites>\n";
    return out;
}

FileOutcome run_file(const Options& o, const std::vector<vise::core::NativeMapEntry>& map,
                     const fs::path& test_file, const std::string& shown, const std::string& annotated)
{
    const auto file_start = std::chrono::steady_clock::now();
    const bool quiet = (o.json_out == "-");
    FileOutcome outcome;
    outcome.file = shown;
    const auto finish_outcome = [&]() -> FileOutcome {
        outcome.duration_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - file_start).count();
        return outcome;
    };
    const auto fail_file = [&](const std::string& why) {
        ++outcome.failed;
        Result r;
        r.name = shown;
        r.ok = false;
        r.message = why;
        outcome.tests.push_back(std::move(r));
        if (!quiet)
            std::printf("FAIL %s: %s\n", shown.c_str(), why.c_str());
        annotate(annotated, shown, why);
    };

    std::string source;
    if (!read_text(test_file, source)) {
        fail_file("could not read the file");
        return outcome;
    }

    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    const fs::path workspace =
        fs::temp_directory_path() / ("vise-mod-test-" + std::to_string(pid) + "-" + std::to_string(nonce));
    std::error_code ec;
    if (!fs::create_directories(workspace, ec)) {
        fail_file("could not make a workspace: " + ec.message());
        return outcome;
    }
    struct Cleanup {
        fs::path path;
        bool keep;
        ~Cleanup()
        {
            std::error_code ignored;
            if (keep)
                std::printf("  (kept the workspace at %s)\n", utf8(path).c_str());
            else
                fs::remove_all(path, ignored);
        }
    } cleanup{workspace, o.keep};

    const auto stem = script_stem_for(test_file);
    try {
        copy_mod(o, workspace);
    } catch (const std::exception& e) {
        fail_file(e.what());
        return outcome;
    }
    if (!write_text(workspace / (stem + ".luau"), source)) {
        fail_file("could not write the test into the workspace");
        return outcome;
    }

    Game game;
    game.verbose = o.verbose;
    game.quiet = quiet;
    game.last_result_time = std::chrono::steady_clock::now();
    game.copy_name = stem + ".luau";
    game.shown_name = shown;
    game.workspace = workspace;
    vise::core::NativeRegistry registry;
    game.natives.reserve(map.size());
    const auto add_native = [&](uint64_t hash, std::string_view name) {
        auto native = std::make_unique<FakeNative>();
        native->hash = hash;
        native->name = std::string(name);
        if (registry.register_native(hash, fake_native, native.get(), native->name) != VISE_OK)
            return;
        game.by_name.emplace(native->name, native.get());
        game.natives.push_back(std::move(native));
    };
    for (const auto& entry : map)
        add_native(entry.hash, entry.name);
    for (const auto& [hash, name] : vise_builtin_natives) {
        if (!registry.contains(hash))
            add_native(hash, name);
    }

    vise::offline::Core core(log_sink, &game, true);
    core.set_native_registry(&registry);
    OfflineModule module(o.plugin);
    vise::offline::Core::Plugin luau(core);
    const auto diagnostic = vise::offline::start_offline_plugin(module, luau);
    if (diagnostic.error != vise::offline::PluginLoadError::none) {
        fail_file(diagnostic.message);
        return outcome;
    }
    active_game = &game;
    vise::offline::Core::Plugin fake(core);
    if (fake.start(fake_game_init, fake_game_shutdown) != VISE_OK) {
        active_game = nullptr;
        luau.stop();
        fail_file("could not start the fake game");
        return outcome;
    }
    // Keys and controller input come only from the tests: the real ones are not read.
    game.set_test_key = module.symbol<vise_luau_set_test_key_fn>("vise_luau_set_test_key");
    game.set_test_pad = module.symbol<vise_luau_set_test_pad_fn>("vise_luau_set_test_pad");
    game.reset_input();
    const auto watch = module.symbol<vise_luau_watch_directory_fn>("vise_luau_watch_directory");
    const auto folder = utf8(workspace);
    if (watch == nullptr || watch(vise::view(folder)) != VISE_OK) {
        fake.stop();
        luau.stop();
        active_game = nullptr;
        fail_file("the Luau plugin could not load the mod's folder");
        return outcome;
    }

    // A test file that does not load (a compile error, or an error at its top level) can never
    // finish. A runtime error in one of its handlers is reported, and the other tests go on.
    const auto test_broken = [&] {
        return std::any_of(game.script_errors.begin(), game.script_errors.end(), [&](const std::string& e) {
            return e.starts_with("Luau reload rejected") && e.find(game.copy_name) != std::string::npos;
        });
    };
    double elapsed = 0.0;
    while (!game.done && elapsed < o.seconds && !test_broken()) {
        if (core.dispatch(o.tick) != VISE_OK)
            break;
        elapsed += o.tick;
    }
    fake.stop();
    luau.stop();
    active_game = nullptr;

    for (const auto& r : game.results) {
        if (!o.filter.empty() && r.name.find(o.filter) == std::string::npos)
            continue;
        Result recorded = r;
        if (r.ok) {
            ++outcome.passed;
            if (!quiet)
                std::printf("PASS %s > %s\n", shown.c_str(), r.name.c_str());
        } else {
            ++outcome.failed;
            recorded.message = rewrite(r.message, stem, shown);
            if (!quiet)
                std::printf("FAIL %s > %s\n     %s\n", shown.c_str(), r.name.c_str(), recorded.message.c_str());
            annotate(annotated, shown, r.name + ": " + recorded.message);
        }
        outcome.tests.push_back(std::move(recorded));
    }
    if (!game.done && !test_broken()) {
        fail_file(game.results.empty() && elapsed < o.seconds
                      ? std::string("the tests did not start (does the file require(\"vise_test\")?)")
                      : "the tests did not finish within " + seconds_text(o.seconds) +
                            " seconds of game time (raise --seconds)");
    } else if (game.done && game.results.empty()) {
        fail_file("no tests: add some with T.test(name, function() ... end)");
    }
    for (const auto& e : game.script_errors)
        fail_file(rewrite(e, stem, shown));
    return finish_outcome();
}

int run(const std::vector<std::string>& args)
{
    const Options o = parse_options(args);

    std::string map_text;
    if (!read_text(o.natives, map_text))
        throw std::runtime_error("could not read '" + utf8(o.natives) + "'");
    const auto map = vise::core::parse_native_map_json(map_text);
    if (!map)
        throw std::runtime_error("could not read the natives map: " + map.message);

    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_directory(o.tests, ec)) {
        for (const auto& entry : fs::recursive_directory_iterator(o.tests, ec)) {
            const auto name = utf8(entry.path().filename());
            if (entry.is_regular_file() && name.size() > 10 && name.ends_with(".test.luau"))
                files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    if (files.empty())
        throw std::invalid_argument("no tests found: put files named <name>.test.luau in '" + utf8(o.tests) + "'");

    const auto run_start = std::chrono::steady_clock::now();
    unsigned passed = 0, failed = 0;
    std::vector<FileOutcome> outcomes;
    outcomes.reserve(files.size());
    for (const auto& file : files) {
        const auto rel = fs::relative(file, o.mod, ec);
        const auto shown = utf8(!ec && !rel.empty() && *rel.begin() != ".." ? rel : file);
        const auto from_cwd = fs::relative(file, fs::current_path(ec), ec);
        const auto annotated = utf8(!ec && !from_cwd.empty() && *from_cwd.begin() != ".." ? from_cwd : file);
        auto outcome = run_file(o, map.entries, file, shown, annotated);
        passed += outcome.passed;
        failed += outcome.failed;
        outcomes.push_back(std::move(outcome));
    }
    const double total_duration_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_start).count();
    if (!o.json_out.empty()) {
        const auto report = format_json_report(outcomes, passed, failed, total_duration_ms);
        if (o.json_out == "-") {
            std::fwrite(report.data(), 1, report.size(), stdout);
        } else {
            const fs::path p = from_utf8(o.json_out);
            if (p.has_parent_path())
                fs::create_directories(p.parent_path(), ec);
            if (!write_text(p, report))
                throw std::runtime_error("could not write JSON report to '" + o.json_out + "'");
        }
    }
    if (!o.junit_out.empty()) {
        const auto report = format_junit_report(outcomes, passed, failed, total_duration_ms);
        if (o.junit_out.has_parent_path())
            fs::create_directories(o.junit_out.parent_path(), ec);
        if (!write_text(o.junit_out, report))
            throw std::runtime_error("could not write JUnit report to '" + utf8(o.junit_out) + "'");
    }
    if (o.json_out != "-") {
        std::printf("\n%u passed, %u failed (%zu file%s)\n", passed, failed, files.size(),
                    files.size() == 1 ? "" : "s");
    }
    return failed == 0 ? 0 : 1;
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const auto text = fs::path(argv[i]).u8string();
        args.emplace_back(text.begin(), text.end());
    }
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args(argv + 1, argv + argc);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        return run(args);
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "vise-mod-test: %s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "vise-mod-test: %s\n", e.what());
        return 2;
    }
}
