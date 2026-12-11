#include <vise.hpp>
#include <vise_luau.h>

#include "directory_watch.hpp"
#include "guarded_read.hpp"
#include "input_keys.hpp"
#include "input_pad.hpp"
#include "luau_config.hpp"
#include "native_marshal.hpp"
#include "opus_audio.hpp"
#include "storage.hpp"

#include <lua.h>
#include <luacode.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <mutex>
#endif

namespace {

// Caps the bytes a script's VM gets from Script::allocate. Luau serves objects
// up to 1 KiB from its own pages (16 KiB, 32 KiB above 512 bytes), one page per
// size class for GC objects and another for plain blocks, so this counts pages,
// not live data: one page in every class is ~1.4 MiB by itself. 8 MiB leaves
// room for that plus live data and still stops a runaway script quickly. A
// live-byte cap would need Luau's internal count and a page cap besides.
constexpr std::size_t vm_quota = 8 * 1024 * 1024;
constexpr unsigned interrupt_limit = 20000;
constexpr std::size_t handler_limit = 8;
constexpr std::size_t log_limit = 16;
constexpr std::size_t log_length = 256;
constexpr std::size_t max_native_name_in_error = 128;
constexpr int color_stack_limit = 64;
constexpr int font_stack_limit = 32;
constexpr int clip_stack_limit = 32;
constexpr std::size_t max_event_name_bytes = 128;
constexpr std::size_t max_event_subs_per_script = 64;
constexpr std::size_t max_event_emit_depth = 8;
constexpr std::size_t max_init_queued_events = 32;
constexpr std::size_t max_timers_per_script = 64;
constexpr double max_timer_delay_ms = 86400000.0;
constexpr double min_timer_interval_ms = 1.0;
constexpr std::string_view runtime_version = "0.2.0";
constexpr std::string_view runtime_engine = "luau";

std::filesystem::path utf8_path(std::string_view utf8)
{
    std::u8string bytes;
    bytes.reserve(utf8.size());
    for (unsigned char ch : utf8)
        bytes.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(bytes);
}

#if defined(_WIN32)
// Local copies so mmsystem.h is not included: that header pulls winmm.lib in
// with a pragma, and vise-luau.asi keeps a KERNEL32-only import table.
constexpr DWORD kSndAsync = 0x0001u;
constexpr DWORD kSndNoDefault = 0x0002u;
constexpr DWORD kSndMemory = 0x0004u;
constexpr DWORD kSndFilename = 0x00020000u;
using PlaySoundWFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);

PlaySoundWFn play_sound_fn = nullptr;

BOOL WINAPI load_play_sound_once(PINIT_ONCE, PVOID, PVOID*) noexcept
{
    const HMODULE mod = ::LoadLibraryW(L"winmm.dll");
    if (mod != nullptr)
        play_sound_fn = reinterpret_cast<PlaySoundWFn>(::GetProcAddress(mod, "PlaySoundW"));
    return TRUE;
}

PlaySoundWFn play_sound_w() noexcept
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    ::InitOnceExecuteOnce(&once, load_play_sound_once, nullptr, nullptr);
    return play_sound_fn;
}

// PlaySound reads an SND_MEMORY sound while it plays, so a decoded sound has
// to outlive the call that starts it. The sound before it is kept until the
// next one starts: the player thread may still be letting go of it. Neither
// is freed at unload, for the reason winmm.dll stays loaded.
struct DecodedSounds {
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<std::uint8_t> playing;
    std::vector<std::uint8_t> previous;
};

// Decodes an Ogg Opus file with the system's decoder and plays the result.
bool play_opus_file(PlaySoundWFn play, const std::filesystem::path& file) noexcept
{
    try {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(file, ec);
        if (ec || size == 0u || size > vise::luau::max_opus_file_bytes)
            return false;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        std::ifstream in(file, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return false;
        std::optional<std::vector<std::uint8_t>> wav = vise::luau::decode_ogg_opus_to_wav(bytes);
        if (!wav)
            return false;

        static DecodedSounds& sounds = *new DecodedSounds;
        ::AcquireSRWLockExclusive(&sounds.lock);
        sounds.previous = std::move(sounds.playing);
        sounds.playing = std::move(*wav);
        const BOOL played = play(reinterpret_cast<LPCWSTR>(sounds.playing.data()), nullptr,
                                 kSndMemory | kSndAsync | kSndNoDefault);
        ::ReleaseSRWLockExclusive(&sounds.lock);
        return played != FALSE;
    } catch (...) {
        return false;
    }
}
#endif

void stop_script_audio() noexcept
{
#if defined(_WIN32)
    // Playback lives in WinMM. Stop it before the script goes away so the wav
    // is not left locked. The module stays loaded: freeing it under SND_ASYNC
    // would race the player thread.
    if (const PlaySoundWFn play = play_sound_w())
        play(nullptr, nullptr, 0u);
#endif
}

constexpr std::string_view runtime_platform() noexcept
{
#if defined(_WIN32)
    return "windows";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

// Lightweight mutex using SRWLOCK on Windows so vise-luau.asi keeps strictly
// KERNEL32.dll-only static imports and avoids DLL unload destructor ordering issues.
class LightweightMutex {
public:
    void lock() noexcept
    {
#ifdef _WIN32
        ::AcquireSRWLockExclusive(&lock_);
#else
        lock_.lock();
#endif
    }

    void unlock() noexcept
    {
#ifdef _WIN32
        ::ReleaseSRWLockExclusive(&lock_);
#else
        lock_.unlock();
#endif
    }

private:
#ifdef _WIN32
    SRWLOCK lock_ = SRWLOCK_INIT;
#else
    std::mutex lock_;
#endif
};

class ScopedLock {
public:
    explicit ScopedLock(LightweightMutex& mutex) noexcept : mutex_(mutex) { mutex_.lock(); }
    ~ScopedLock() noexcept { mutex_.unlock(); }
    ScopedLock(const ScopedLock&) = delete;
    ScopedLock& operator=(const ScopedLock&) = delete;

private:
    LightweightMutex& mutex_;
};

// Case-insensitive ASCII Jenkins One-At-A-Time hash (RAGE engine convention).
uint32_t compute_joaat(std::string_view text) noexcept
{
    uint32_t hash = 0;
    for (char ch : text) {
        auto byte = static_cast<unsigned char>(ch);
        if (byte >= 'A' && byte <= 'Z')
            byte = static_cast<unsigned char>(byte - 'A' + 'a');
        hash += static_cast<uint32_t>(byte);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

// Case-sensitive raw-byte Jenkins One-At-A-Time hash (parEnumData / literal keys).
uint32_t compute_joaat_lit(std::string_view text) noexcept
{
    uint32_t hash = 0;
    for (char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        hash += static_cast<uint32_t>(byte);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

constexpr uint8_t mm3_model_lower(char ch) noexcept
{
    if (ch == '\\')
        return static_cast<uint8_t>('/');
    const auto byte = static_cast<uint8_t>(static_cast<unsigned char>(ch));
    if (byte >= static_cast<uint8_t>('A') && byte <= static_cast<uint8_t>('Z'))
        return static_cast<uint8_t>(byte - static_cast<uint8_t>('A') + static_cast<uint8_t>('a'));
    return byte;
}

constexpr uint64_t mm3_rotl64(uint64_t x, unsigned r) noexcept
{
    return (x << r) | (x >> (64u - r));
}

constexpr uint64_t mm3_fmix64(uint64_t k) noexcept
{
    k ^= k >> 33u;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33u;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33u;
    return k;
}

// Case-insensitive MurmurHash3_x64_128 low 64-bit hash (seed = 0, A-Z -> a-z, '\\' -> '/'),
// matching GTA VI 1.0.2.1 CModelInfo / sdk/include/vise_game.hpp model_hash64().
uint64_t compute_mm3_64(std::string_view text) noexcept
{
    constexpr uint64_t c1 = 0x87c37b91114253d5ULL;
    constexpr uint64_t c2 = 0x4cf5ad432745937fULL;

    const std::size_t len = text.size();
    const std::size_t nblocks = len / 16u;
    uint64_t h1 = 0u;
    uint64_t h2 = 0u;

    for (std::size_t i = 0u; i < nblocks; ++i) {
        uint64_t k1 = 0u;
        uint64_t k2 = 0u;
        const std::size_t base = i * 16u;
        for (std::size_t b = 0u; b < 8u; ++b) {
            k1 |= static_cast<uint64_t>(mm3_model_lower(text[base + b])) << (b * 8u);
            k2 |= static_cast<uint64_t>(mm3_model_lower(text[base + 8u + b])) << (b * 8u);
        }

        k1 *= c1;
        k1 = mm3_rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;

        h1 = mm3_rotl64(h1, 27u);
        h1 += h2;
        h1 = h1 * 5u + 0x52dce729ULL;

        k2 *= c2;
        k2 = mm3_rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;

        h2 = mm3_rotl64(h2, 31u);
        h2 += h1;
        h2 = h2 * 5u + 0x38495ab5ULL;
    }

    const std::size_t tail = nblocks * 16u;
    uint64_t k1 = 0u;
    uint64_t k2 = 0u;

    switch (len & 15u) {
    case 15u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 14u])) << 48u; [[fallthrough]];
    case 14u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 13u])) << 40u; [[fallthrough]];
    case 13u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 12u])) << 32u; [[fallthrough]];
    case 12u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 11u])) << 24u; [[fallthrough]];
    case 11u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 10u])) << 16u; [[fallthrough]];
    case 10u: k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 9u])) << 8u; [[fallthrough]];
    case 9u:
        k2 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 8u]));
        k2 *= c2;
        k2 = mm3_rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        [[fallthrough]];
    case 8u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 7u])) << 56u; [[fallthrough]];
    case 7u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 6u])) << 48u; [[fallthrough]];
    case 6u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 5u])) << 40u; [[fallthrough]];
    case 5u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 4u])) << 32u; [[fallthrough]];
    case 4u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 3u])) << 24u; [[fallthrough]];
    case 3u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 2u])) << 16u; [[fallthrough]];
    case 2u: k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 1u])) << 8u; [[fallthrough]];
    case 1u:
        k1 ^= static_cast<uint64_t>(mm3_model_lower(text[tail + 0u]));
        k1 *= c1;
        k1 = mm3_rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        break;
    default:
        break;
    }

    h1 ^= static_cast<uint64_t>(len);
    h2 ^= static_cast<uint64_t>(len);

    h1 += h2;
    h2 += h1;

    h1 = mm3_fmix64(h1);
    h2 = mm3_fmix64(h2);

    h1 += h2;
    return h1;
}

using vise::luau::NativeSlotType;
using vise::luau::ParsedSignature;
using vise::luau::format_hex_u64;
using vise::luau::parse_hex_u64;
using vise::luau::parse_i64_string;
using vise::luau::parse_signature;
using vise::luau::parse_u64_string;

int resolve_lua_vk_arg(lua_State* vm, int idx)
{
    const int arg_type = lua_type(vm, idx);
    if (arg_type == LUA_TNUMBER) {
        const double vk = lua_tonumber(vm, idx);
        if (!std::isfinite(vk) || vk < 0.0 || vk > 255.0 || std::trunc(vk) != vk)
            return -1;
        return static_cast<int>(vk);
    }
    if (arg_type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* name = lua_tolstring(vm, idx, &len);
        return vise::luau::resolve_virtual_key(std::string_view(name, len));
    }
    luaL_typeerror(vm, idx, "number or string");
}

// A gamepad button or axis name. Unknown names are not an error: the caller answers
// false / 0 for them, the same as an unknown key name.
std::string_view check_lua_pad_name(lua_State* vm, int idx)
{
    if (lua_type(vm, idx) != LUA_TSTRING)
        luaL_typeerror(vm, idx, "string");
    std::size_t len = 0;
    const char* name = lua_tolstring(vm, idx, &len);
    return std::string_view(name, len);
}

bool lua_to_data_value(lua_State* vm, int idx, vise::luau::DataValue& out, std::size_t depth,
                       std::size_t& nodes, std::size_t max_string_bytes,
                       const char*& err_msg)
{
    if (depth > vise::luau::max_data_depth) {
        err_msg = "table nesting depth limit exceeded";
        return false;
    }
    if (++nodes > vise::luau::max_data_nodes) {
        err_msg = "value exceeds node limit";
        return false;
    }

    const int abs_idx = lua_absindex(vm, idx);
    const int type = lua_type(vm, abs_idx);
    switch (type) {
    case LUA_TNIL:
        out = vise::luau::DataValue(nullptr);
        return true;
    case LUA_TBOOLEAN:
        out = vise::luau::DataValue(lua_toboolean(vm, abs_idx) != 0);
        return true;
    case LUA_TNUMBER: {
        const double num = lua_tonumber(vm, abs_idx);
        if (!std::isfinite(num)) {
            err_msg = "numbers must be finite";
            return false;
        }
        out = vise::luau::DataValue(num);
        return true;
    }
    case LUA_TSTRING: {
        std::size_t len = 0;
        const char* text = lua_tolstring(vm, abs_idx, &len);
        if (len > max_string_bytes) {
            err_msg = "string exceeds size limit";
            return false;
        }
        out = vise::luau::DataValue(std::string(text, len));
        return true;
    }
    case LUA_TTABLE: {
        if (!lua_checkstack(vm, 4)) {
            err_msg = "Luau stack overflow";
            return false;
        }

        bool saw_string = false;
        bool saw_int = false;
        std::size_t int_count = 0;
        std::size_t max_int_key = 0;

        lua_pushnil(vm);
        while (lua_next(vm, abs_idx) != 0) {
            const int kt = lua_type(vm, -2);
            if (kt == LUA_TSTRING) {
                saw_string = true;
            } else if (kt == LUA_TNUMBER) {
                const double k = lua_tonumber(vm, -2);
                if (!std::isfinite(k) || std::trunc(k) != k || k < 1.0 ||
                    k > static_cast<double>(vise::luau::max_data_nodes)) {
                    lua_pop(vm, 2);
                    err_msg = "table keys must be strings or 1..N array indices";
                    return false;
                }
                const auto idx_val = static_cast<std::size_t>(k);
                saw_int = true;
                ++int_count;
                if (idx_val > max_int_key)
                    max_int_key = idx_val;
            } else {
                lua_pop(vm, 2);
                err_msg = "table keys must be strings or 1..N array indices";
                return false;
            }
            if (saw_string && saw_int) {
                lua_pop(vm, 2);
                err_msg = "table cannot mix string and numeric keys";
                return false;
            }
            lua_pop(vm, 1);
        }

        if (!saw_string && !saw_int) {
            out = vise::luau::DataValue(vise::luau::DataObject{});
            return true;
        }

        if (saw_int) {
            if (max_int_key != int_count) {
                err_msg = "array table indices must be contiguous 1..N";
                return false;
            }
            vise::luau::DataArray arr(int_count);
            for (std::size_t i = 0; i < int_count; ++i) {
                lua_rawgeti(vm, abs_idx, static_cast<int>(i + 1u));
                vise::luau::DataValue elem;
                const bool ok = lua_to_data_value(vm, -1, elem, depth + 1u, nodes,
                                                  max_string_bytes, err_msg);
                lua_pop(vm, 1);
                if (!ok)
                    return false;
                arr[i] = std::move(elem);
            }
            out = vise::luau::DataValue(std::move(arr));
            return true;
        }

        vise::luau::DataObject obj;
        lua_pushnil(vm);
        while (lua_next(vm, abs_idx) != 0) {
            std::size_t klen = 0;
            const char* kstr = lua_tolstring(vm, -2, &klen);
            if (klen > vise::luau::max_storage_key_bytes) {
                lua_pop(vm, 2);
                err_msg = "table key exceeds length limit";
                return false;
            }
            std::string key(kstr, klen);
            vise::luau::DataValue val;
            const bool ok = lua_to_data_value(vm, -1, val, depth + 1u, nodes,
                                              max_string_bytes, err_msg);
            lua_pop(vm, 1);
            if (!ok) {
                lua_pop(vm, 1);
                return false;
            }
            obj.insert_or_assign(std::move(key), std::move(val));
        }
        out = vise::luau::DataValue(std::move(obj));
        return true;
    }
    default:
        err_msg = "unsupported value type (expected nil, boolean, number, string, or table)";
        return false;
    }
}

void push_data_value(lua_State* vm, const vise::luau::DataValue& val)
{
    luaL_checkstack(vm, 4, "data value stack");
    if (val.is_null()) {
        lua_pushnil(vm);
    } else if (val.is_bool()) {
        lua_pushboolean(vm, std::get<bool>(val.value) ? 1 : 0);
    } else if (val.is_number()) {
        lua_pushnumber(vm, std::get<double>(val.value));
    } else if (val.is_string()) {
        const auto& str = std::get<std::string>(val.value);
        lua_pushlstring(vm, str.data(), str.size());
    } else if (val.is_array()) {
        const auto& arr = std::get<vise::luau::DataArray>(val.value);
        lua_createtable(vm, static_cast<int>(arr.size()), 0);
        for (std::size_t i = 0; i < arr.size(); ++i) {
            push_data_value(vm, arr[i]);
            lua_rawseti(vm, -2, static_cast<int>(i + 1u));
        }
    } else if (val.is_object()) {
        const auto& obj = std::get<vise::luau::DataObject>(val.value);
        lua_createtable(vm, 0, static_cast<int>(obj.size()));
        for (const auto& [k, v] : obj) {
            lua_pushlstring(vm, k.data(), k.size());
            push_data_value(vm, v);
            lua_rawset(vm, -3);
        }
    } else {
        lua_pushnil(vm);
    }
}

void open_library(lua_State* vm, const char* name, lua_CFunction loader)
{
    lua_pushcfunction(vm, loader, name);
    lua_pushstring(vm, name);
    lua_call(vm, 1, 0);
}

// Calling a nil `print` only says "attempt to call a nil value"; name the replacement instead.
int removed_print(lua_State* vm)
{
    luaL_errorL(vm, "print is not available in VISE Luau; use vise.log(message)");
}

float check_finite_float(lua_State* vm, int idx, const char* err_msg)
{
    const double val = luaL_checknumber(vm, idx);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        luaL_argerror(vm, idx, err_msg);
    return f;
}

float opt_finite_float(lua_State* vm, int idx, float fallback, const char* err_msg)
{
    if (lua_isnoneornil(vm, idx))
        return fallback;
    return check_finite_float(vm, idx, err_msg);
}

uint32_t parse_ui_color_target(lua_State* vm, int idx)
{
    const int arg_type = lua_type(vm, idx);
    if (arg_type == LUA_TNUMBER) {
        const double num = lua_tonumber(vm, idx);
        if (!std::isfinite(num) || std::trunc(num) != num || num < 0.0 ||
            num > static_cast<double>(VISE_LUAU_UI_COLOR_TITLE_BG)) {
            luaL_argerror(vm, idx, "UI color target id must be 0..5");
        }
        return static_cast<uint32_t>(num);
    }
    if (arg_type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* name = lua_tolstring(vm, idx, &len);
        const std::string_view key(name, len);
        if (key == "window_bg")
            return VISE_LUAU_UI_COLOR_WINDOW_BG;
        if (key == "text")
            return VISE_LUAU_UI_COLOR_TEXT;
        if (key == "button")
            return VISE_LUAU_UI_COLOR_BUTTON;
        if (key == "button_hover")
            return VISE_LUAU_UI_COLOR_BUTTON_HOVER;
        if (key == "border")
            return VISE_LUAU_UI_COLOR_BORDER;
        if (key == "title_bg")
            return VISE_LUAU_UI_COLOR_TITLE_BG;
        luaL_argerror(vm, idx, "unknown UI color target");
    }
    luaL_typeerror(vm, idx, "number or string");
}

float read_opt_table_float(lua_State* vm, int table_idx, const char* field, float fallback)
{
    lua_getfield(vm, table_idx, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return fallback;
    }
    if (!lua_isnumber(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option '%s' must be a finite number", field);
    }
    const double val = lua_tonumber(vm, -1);
    lua_pop(vm, 1);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        luaL_errorL(vm, "window option '%s' must be a finite number", field);
    return f;
}

bool read_opt_table_bool(lua_State* vm, int table_idx, const char* field)
{
    lua_getfield(vm, table_idx, field);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    if (!lua_isboolean(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option '%s' must be a boolean", field);
    }
    const bool result = lua_toboolean(vm, -1) != 0;
    lua_pop(vm, 1);
    return result;
}

bool read_color_channel(lua_State* vm, int table_idx, const char* key, int index,
                        bool optional, float fallback, float& out)
{
    lua_getfield(vm, table_idx, key);
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        lua_rawgeti(vm, table_idx, index);
    }
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        if (optional) {
            out = fallback;
            return true;
        }
        return false;
    }
    if (!lua_isnumber(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    const double val = lua_tonumber(vm, -1);
    lua_pop(vm, 1);
    const float f = static_cast<float>(val);
    if (!std::isfinite(val) || !std::isfinite(f))
        return false;
    out = f;
    return true;
}

bool read_opt_bg_color(lua_State* vm, int table_idx, std::array<float, 4>& rgba)
{
    lua_getfield(vm, table_idx, "bg");
    if (lua_isnil(vm, -1)) {
        lua_pop(vm, 1);
        return false;
    }
    if (!lua_istable(vm, -1)) {
        lua_pop(vm, 1);
        luaL_errorL(vm, "window option 'bg' must be a {r, g, b, a} table");
    }
    const int bg_idx = lua_gettop(vm);
    const bool ok = read_color_channel(vm, bg_idx, "r", 1, false, 0.0f, rgba[0]) &&
                    read_color_channel(vm, bg_idx, "g", 2, false, 0.0f, rgba[1]) &&
                    read_color_channel(vm, bg_idx, "b", 3, false, 0.0f, rgba[2]) &&
                    read_color_channel(vm, bg_idx, "a", 4, true, 1.0f, rgba[3]);
    lua_pop(vm, 1);
    if (!ok)
        luaL_errorL(vm, "window option 'bg' requires finite numeric r, g, b[, a]");
    return true;
}

struct FreeDeleter {
    void operator()(char* ptr) const noexcept
    {
        std::free(ptr);
    }
};

struct LuaStateDeleter {
    void operator()(lua_State* vm) const noexcept
    {
        lua_close(vm);
    }
};

class Script;
struct Runtime;

class EventBus {
public:
    struct Subscription {
        uint64_t token = 0;
        std::string name;
        Script* owner = nullptr;
        int fn_ref = LUA_NOREF;
        bool active = false;
    };

    std::size_t emit_depth() const noexcept { return emit_depth_; }

    std::size_t active_listener_count() const noexcept
    {
        std::size_t count = 0;
        for (const auto& sub : subs_) {
            if (sub.active)
                ++count;
        }
        return count;
    }

    uint64_t subscribe(Script* owner, std::string name, int fn_ref, bool active)
    {
        std::size_t owned = 0;
        for (const auto& sub : subs_) {
            if (sub.owner == owner)
                ++owned;
        }
        if (owned >= max_event_subs_per_script)
            return 0u;
        const uint64_t token = ++next_token_;
        subs_.push_back({token, std::move(name), owner, fn_ref, active});
        return token;
    }

    bool unsubscribe(Script* owner, uint64_t token, lua_State* vm) noexcept
    {
        for (auto it = subs_.begin(); it != subs_.end(); ++it) {
            if (it->token == token && it->owner == owner) {
                const int ref = it->fn_ref;
                subs_.erase(it);
                if (vm && ref != LUA_NOREF)
                    lua_unref(vm, ref);
                return true;
            }
        }
        return false;
    }

    void activate_owner(Script* owner) noexcept
    {
        for (auto& sub : subs_) {
            if (sub.owner == owner)
                sub.active = true;
        }
    }

    void unsubscribe_owner(Script* owner) noexcept
    {
        std::erase_if(subs_, [owner](const Subscription& sub) { return sub.owner == owner; });
    }

    std::size_t emit(Script* emitter, std::string_view name, const vise::luau::DataValue& payload,
                     bool allow_natives, bool self_only, bool peers_only);

private:
    uint64_t next_token_ = 0;
    std::size_t emit_depth_ = 0;
    std::vector<Subscription> subs_;
};

class Script {
public:
    Script(vise::Host host, const Runtime* runtime_owner,
           const std::optional<vise_luau_ui_bridge_v1>* ui_bridge_slot,
           EventBus* event_bus, vise::luau::ScriptStorage* shared_storage,
           std::optional<std::filesystem::path> owned_storage_path,
           bool storage_path_rejected = false,
           std::size_t max_storage_bytes = vise::luau::default_max_storage_bytes,
           bool enable_require = false)
        : host_(host), runtime_(runtime_owner), ui_bridge_slot_(ui_bridge_slot),
          event_bus_(event_bus), storage_path_rejected_(storage_path_rejected),
          enable_require_(enable_require),
          vm_(lua_newstate(allocate, this))
    {
        menu_handlers_.fill(LUA_NOREF);
        hud_handlers_.fill(LUA_NOREF);
        unload_handlers_.fill(LUA_NOREF);
        if (shared_storage) {
            storage_ = shared_storage;
        } else if (owned_storage_path) {
            owned_storage_.emplace(std::move(*owned_storage_path), max_storage_bytes);
            storage_ = &*owned_storage_;
        } else {
            owned_storage_.emplace(std::filesystem::path{}, max_storage_bytes);
            storage_ = &*owned_storage_;
        }
    }

    ~Script() noexcept
    {
        release_owned_canvases();
        if (event_bus_)
            event_bus_->unsubscribe_owner(this);
    }

    Script(const Script&) = delete;
    Script& operator=(const Script&) = delete;

    // Why a running script is being released. `reload` and `removed` happen on the script
    // tick; `shutdown` does not, so natives stay unavailable there.
    enum class UnloadReason { reload, removed, shutdown };

    bool load(const std::string& source, const char* chunk = "=offline Luau");
    void activate();
    void tick(double dt);
    void unload(UnloadReason reason);
    void release_owned_canvases() noexcept;
    void dispatch_ui(bool overlay_open, const vise_luau_ui_bridge_v1& bridge);
    void invoke_event_listener(int fn_ref, const vise::luau::DataValue& payload,
                               bool allow_natives, bool same_script);
    void publish_init_logs() const noexcept;
    bool is_loading() const noexcept { return loading_; }
    const Runtime* owner_runtime() const noexcept { return runtime_; }
    std::size_t storage_key_count() const noexcept { return storage_ ? storage_->size() : 0u; }
    std::size_t active_timer_count() const noexcept
    {
        std::size_t count = 0;
        for (const auto& timer : timers_) {
            if (!timer.cancelled && timer.fn_ref != LUA_NOREF)
                ++count;
        }
        return count;
    }
    const std::filesystem::path* storage_path() const noexcept
    {
        return storage_ ? &storage_->file_path() : nullptr;
    }

private:
    struct Handler {
        int function = LUA_NOREF;
        int thread_ref = LUA_NOREF;
        lua_State* thread = nullptr;
        double remaining = 0;
    };

    struct LogLine {
        std::array<char, log_length> text{};
        std::size_t length = 0;
    };

    struct QueuedEvent {
        std::string name;
        vise::luau::DataValue payload;
    };

    struct EventCallContext {
        int fn_ref = LUA_NOREF;
        const vise::luau::DataValue* payload = nullptr;
    };

    struct UnloadCallContext {
        int fn_ref = LUA_NOREF;
        std::string_view reason;
    };

    struct Timer {
        uint64_t id = 0;
        int fn_ref = LUA_NOREF;
        double remaining_ms = 0.0;
        double interval_ms = 0.0;
        bool repeating = false;
        bool cancelled = false;
    };

    static Script& script(lua_State* vm)
    {
        return *static_cast<Script*>(lua_callbacks(vm)->userdata);
    }

    static void* allocate(void* userdata, void* block, std::size_t old_size,
                          std::size_t new_size) noexcept;
    static void interrupt(lua_State*, int gc);
    static int install_api(lua_State*);
    static int require_module(lua_State*);
    static int log(lua_State*);
    static int register_tick(lua_State*);
    static int register_unload(lua_State*);
    static int wait(lua_State*);
    static int joaat(lua_State*);
    static int joaat_lit(lua_State*);
    static int mm3_64(lua_State*);
    static int version(lua_State*);
    static int platform(lua_State*);
    static int stats(lua_State*);
    static int native_available(lua_State*);
    static int native_resolve(lua_State*);
    static int native_handle_valid(lua_State*);
    static int native_call(lua_State*);
    static int native_interface_call(lua_State*);
    static int memory_read(lua_State*);
    static int memory_read_string(lua_State*);
    static int input_is_key_down(lua_State*);
    static int input_is_down(lua_State*);
    static int input_just_pressed(lua_State*);
    static int input_pad_connected(lua_State*);
    static int input_pad_is_down(lua_State*);
    static int input_pad_just_pressed(lua_State*);
    static int input_pad_axis(lua_State*);
    static int events_on(lua_State*);
    static int events_off(lua_State*);
    static int events_emit(lua_State*);
    static int timer_after(lua_State*);
    static int timer_every(lua_State*);
    static int timer_cancel(lua_State*);
    static int timer_clear(lua_State*);
    static int storage_get(lua_State*);
    static int storage_set(lua_State*);
    static int storage_remove(lua_State*);
    static int storage_clear(lua_State*);
    static int storage_keys(lua_State*);
    static int menu_sync(lua_State*);
    static int menu_poll_cmd(lua_State*);
    static int ui_available(lua_State*);
    static int ui_on_menu(lua_State*);
    static int ui_on_hud(lua_State*);
    static int ui_window(lua_State*);
    static int ui_text(lua_State*);
    static int ui_button(lua_State*);
    static int ui_checkbox(lua_State*);
    static int ui_slider_float(lua_State*);
    static int ui_slider_int(lua_State*);
    static int ui_separator(lua_State*);
    static int ui_same_line(lua_State*);
    static int ui_push_color(lua_State*);
    static int ui_pop_color(lua_State*);
    static int ui_draw_rect(lua_State*);
    static int ui_draw_text(lua_State*);
    static int ui_draw_line(lua_State*);
    static int ui_draw_image(lua_State*);
    static int ui_load_font(lua_State*);
    static int ui_push_font(lua_State*);
    static int ui_pop_font(lua_State*);
    static int ui_measure_text(lua_State*);
    static int ui_canvas_create(lua_State*);
    static int ui_canvas_update(lua_State*);
    static int ui_canvas_draw(lua_State*);
    static int ui_canvas_destroy(lua_State*);
    static int ui_viewport_size(lua_State*);
    static int ui_push_clip_rect(lua_State*);
    static int ui_pop_clip_rect(lua_State*);
    static int ui_draw_rect_outline(lua_State*);
    static int gameui_available(lua_State*);
    static int gameui_status(lua_State*);
    static int gameui_notice(lua_State*);
    static int gameui_cancel(lua_State*);
    static int gameui_hud(lua_State*);
    static int gameui_hud_poll(lua_State*);
    static int gameui_prompt(lua_State*);
    static int gameui_prompt_pressed(lua_State*);
    static int gameui_prompt_hide(lua_State*);
    static int gameui_group(lua_State*);
    static int gameui_group_poll(lua_State*);
    static int gameui_group_close(lua_State*);
    static int gameui_page(lua_State*);
    static int gameui_page_close(lua_State*);
    static int gameui_page_update(lua_State*);
    static int gameui_page_poll(lua_State*);
    static int gameui_phone_app_add(lua_State*);
    static int gameui_phone_app_remove(lua_State*);
    static int gameui_phone_reminder_add(lua_State*);
    static int gameui_phone_message_send(lua_State*);
    static int gameui_phone_feed_post(lua_State*);
    static int gameui_phone_wallpaper_set(lua_State*);
    static int gameui_phone_picture_set(lua_State*);
    static int gameui_phone_is_open(lua_State*);
    static int gameui_phone_screen_rect(lua_State*);
    static int gameui_phone_set_screen_rect(lua_State*);
    static int gameui_pause_row_add(lua_State*);
    static int gameui_pause_row_remove(lua_State*);
    static int gameui_settings_section_add(lua_State*);
    static int gameui_settings_section_remove(lua_State*);
    static int gameui_settings_row_add(lua_State*);
    static int gameui_settings_row_remove(lua_State*);
    static int gameui_radio_station_add(lua_State*);
    static int gameui_radio_station_remove(lua_State*);
    static int gameui_radio_tile_set(lua_State*);
    static int gameui_picture_load(lua_State*);
    static int gameui_picture_release(lua_State*);
    static int gameui_picture_bind(lua_State*);
    static int gameui_game_atlas(lua_State*);
    static int gameui_texture_set(lua_State*);
    static int gameui_texture_set_release(lua_State*);
    static int audio_play(lua_State*);
    static int prepare_thread(lua_State*);
    static int call_event_trampoline(lua_State*);
    static int call_unload_trampoline(lua_State*);
    const vise_luau_ui_bridge_v1& require_ui_bridge(lua_State* vm, const char* fn_name) const;
    const vise_luau_ui_bridge_v1* bound_ui_bridge() const noexcept;
    static const vise_gameui_api_v1* gameui_bridge(lua_State* vm);
    void step(Handler& handler, double dt);
    void tick_timers(double elapsed_ms);
    bool invoke_timer_callback(int fn_ref);
    int schedule_timer(lua_State* vm, double delay_ms, double interval_ms, bool repeating);
    void compact_timers() noexcept;
    void run_ui_handler(int& handler_ref, const vise_luau_ui_bridge_v1& bridge);
    void release_thread(Handler& handler);
    void report(lua_State* vm, std::string_view phase);
    void reset_execution() noexcept;
    void pump_gameui_settings();

    vise::Host host_;
    const Runtime* runtime_ = nullptr;
    const std::optional<vise_luau_ui_bridge_v1>* ui_bridge_slot_ = nullptr;
    const vise_luau_ui_bridge_v1* ui_bridge_active_ = nullptr;
    EventBus* event_bus_ = nullptr;
    std::optional<vise::luau::ScriptStorage> owned_storage_;
    vise::luau::ScriptStorage* storage_ = nullptr;
    bool storage_path_rejected_ = false;
    bool enable_require_ = false;
    std::size_t used_ = 0;
    bool allocation_denied_ = false;
    std::unique_ptr<lua_State, LuaStateDeleter> vm_;
    std::array<Handler, handler_limit> handlers_{};
    std::size_t handler_count_ = 0;
    std::array<int, handler_limit> menu_handlers_{};
    std::size_t menu_handler_count_ = 0;
    std::array<int, handler_limit> hud_handlers_{};
    std::size_t hud_handler_count_ = 0;
    std::array<int, handler_limit> unload_handlers_{};
    std::size_t unload_handler_count_ = 0;
    bool unloading_ = false;
    bool storage_frozen_ = false;
    Handler* current_ = nullptr;
    bool in_tick_event_ = false;
    unsigned interrupts_ = 0;
    int color_stack_depth_ = 0;
    int color_stack_floor_ = 0;
    int font_stack_depth_ = 0;
    int font_stack_floor_ = 0;
    int clip_stack_depth_ = 0;
    int clip_stack_floor_ = 0;
    std::vector<uint32_t> owned_canvases_;
    bool loading_ = true;
    std::string chunk_; // "@<file>.luau" for a watched script.
    std::array<uint8_t, 256> input_watched_{};
    std::array<uint8_t, 256> input_prev_{};
    std::array<uint8_t, 256> input_curr_{};
    bool pad_watched_ = false;
    uint32_t pad_prev_ = 0;
    uint32_t pad_curr_ = 0;
    std::vector<QueuedEvent> init_events_;
    std::vector<Timer> timers_;
    uint64_t next_timer_id_ = 0;
    bool iterating_timers_ = false;
    struct GameUiSettingCallback {
        uint32_t id = 0u;
        int callback = LUA_NOREF;
    };
    std::vector<GameUiSettingCallback> gameui_setting_rows_;
    std::vector<uint64_t> texture_sets_used_; // game texture sets this script asked for
    bool forget_texture_set(uint64_t key); // true when no other script uses it
    void release_texture_sets();
    std::array<LogLine, log_limit> init_logs_{};
    std::size_t init_log_count_ = 0;
    std::size_t tick_log_count_ = 0;
    std::size_t ui_log_count_ = 0;
    std::map<std::string, int> module_cache_;
    std::vector<std::string> module_loading_stack_;
};

std::size_t EventBus::emit(Script* emitter, std::string_view name,
                           const vise::luau::DataValue& payload, bool allow_natives,
                           bool self_only, bool peers_only)
{
    struct DepthGuard {
        std::size_t& depth;
        explicit DepthGuard(std::size_t& d) noexcept : depth(d) { ++depth; }
        ~DepthGuard() noexcept { --depth; }
    };

    DepthGuard guard(emit_depth_);
    std::vector<uint64_t> snapshot;
    snapshot.reserve(subs_.size());
    for (const auto& sub : subs_) {
        if (sub.name != name)
            continue;
        if (self_only) {
            if (sub.owner != emitter)
                continue;
        } else if (peers_only) {
            if (!sub.active || sub.owner == emitter)
                continue;
        } else {
            if (!sub.active)
                continue;
        }
        snapshot.push_back(sub.token);
    }

    std::size_t delivered = 0;
    for (uint64_t token : snapshot) {
        Script* target = nullptr;
        int fn_ref = LUA_NOREF;
        for (const auto& sub : subs_) {
            if (sub.token == token) {
                target = sub.owner;
                fn_ref = sub.fn_ref;
                break;
            }
        }
        if (!target || fn_ref == LUA_NOREF)
            continue;
        target->invoke_event_listener(fn_ref, payload, allow_natives, target == emitter);
        ++delivered;
    }
    return delivered;
}

void* Script::allocate(void* userdata, void* block, std::size_t old_size,
                       std::size_t new_size) noexcept
{
    auto& self = *static_cast<Script*>(userdata);
    const auto retained = self.used_ - (block ? old_size : 0);
    if (new_size == 0) {
        std::free(block);
        self.used_ = retained;
        return nullptr;
    }
    if (new_size > vm_quota - retained) {
        self.allocation_denied_ = true;
        return nullptr;
    }

    void* result = std::realloc(block, new_size);
    if (result)
        self.used_ = retained + new_size;
    return result;
}

void Script::interrupt(lua_State* vm, int gc)
{
    if (gc < 0 && ++script(vm).interrupts_ >= interrupt_limit)
        luaL_errorL(vm, "Luau execution budget exceeded");
}

void Script::reset_execution() noexcept
{
    interrupts_ = 0;
    allocation_denied_ = false;
}

bool Script::load(const std::string& source, const char* chunk)
{
    if (!vm_) {
        host_.log(VISE_LOG_ERROR, "Luau reload rejected: cannot create VM");
        return false;
    }

    if (storage_path_rejected_) {
        host_.log(VISE_LOG_WARN, "Luau storage path unsafe; using isolated in-memory storage");
    } else if (owned_storage_ && owned_storage_->disk_backed() && !owned_storage_->load()) {
        // The first write would replace the whole file with only the new keys: keep it intact.
        host_.log(VISE_LOG_WARN,
                  "Luau storage file unreadable, corrupt or over max_storage_bytes; "
                  "storage is read-only this session so the file is kept");
        storage_frozen_ = true;
    }

    std::size_t length = 0;
    const std::unique_ptr<char, FreeDeleter> bytecode(
        luau_compile(source.data(), source.size(), nullptr, &length));
    if (!bytecode) {
        host_.log(VISE_LOG_ERROR, "Luau reload rejected: cannot allocate bytecode");
        return false;
    }

    chunk_ = chunk;
    auto* vm = vm_.get();
    auto* callbacks = lua_callbacks(vm);
    callbacks->userdata = this;
    callbacks->interrupt = interrupt;
    reset_execution();
    if (lua_cpcall(vm, install_api, nullptr) != LUA_OK ||
        luau_load(vm, chunk, bytecode.get(), length, 0) != LUA_OK ||
        lua_pcall(vm, 0, 0, 0) != LUA_OK) {
        report(vm, "Luau reload rejected");
        return false;
    }
    loading_ = false;
    return true;
}

void Script::activate()
{
    if (!event_bus_)
        return;
    event_bus_->activate_owner(this);
    auto queued = std::move(init_events_);
    init_events_.clear();
    for (const auto& ev : queued) {
        if (event_bus_->emit_depth() < max_event_emit_depth)
            event_bus_->emit(this, ev.name, ev.payload, false, false, true);
    }
}

int Script::install_api(lua_State* vm)
{
    open_library(vm, "", luaopen_base);
    // Keep host log sink as the sole output channel.
    lua_pushcfunction(vm, removed_print, "print");
    lua_setglobal(vm, "print");
    open_library(vm, LUA_MATHLIBNAME, luaopen_math);
    open_library(vm, LUA_STRLIBNAME, luaopen_string);
    open_library(vm, LUA_TABLIBNAME, luaopen_table);
    open_library(vm, LUA_BITLIBNAME, luaopen_bit32);
    open_library(vm, LUA_BUFFERLIBNAME, luaopen_buffer);

    lua_createtable(vm, 0, 16);
    lua_pushcfunction(vm, log, "vise.log");
    lua_setfield(vm, -2, "log");
    lua_pushcfunction(vm, register_tick, "vise.on_tick");
    lua_setfield(vm, -2, "on_tick");
    lua_pushcfunction(vm, register_unload, "vise.on_unload");
    lua_setfield(vm, -2, "on_unload");
    lua_pushcfunction(vm, wait, "WAIT");
    lua_pushvalue(vm, -1);
    lua_setglobal(vm, "WAIT");
    lua_setfield(vm, -2, "wait");
    lua_pushcfunction(vm, joaat, "vise.joaat");
    lua_setfield(vm, -2, "joaat");
    lua_pushcfunction(vm, joaat_lit, "vise.joaat_lit");
    lua_setfield(vm, -2, "joaat_lit");
    lua_pushcfunction(vm, mm3_64, "vise.mm3_64");
    lua_setfield(vm, -2, "mm3_64");
    lua_pushcfunction(vm, version, "vise.version");
    lua_setfield(vm, -2, "version");
    lua_pushcfunction(vm, platform, "vise.platform");
    lua_setfield(vm, -2, "platform");
    lua_pushcfunction(vm, stats, "vise.stats");
    lua_setfield(vm, -2, "stats");

    lua_createtable(vm, 0, 5);
    lua_pushcfunction(vm, native_available, "vise.native.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, native_resolve, "vise.native.resolve");
    lua_setfield(vm, -2, "resolve");
    lua_pushcfunction(vm, native_handle_valid, "vise.native.handle_valid");
    lua_setfield(vm, -2, "handle_valid");
    lua_pushcfunction(vm, native_call, "vise.native.call");
    lua_setfield(vm, -2, "call");
    lua_pushcfunction(vm, native_interface_call, "vise.native.interface_call");
    lua_setfield(vm, -2, "interface_call");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "native");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, memory_read, "vise.memory.read");
    lua_setfield(vm, -2, "read");
    lua_pushcfunction(vm, memory_read_string, "vise.memory.read_string");
    lua_setfield(vm, -2, "read_string");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "memory");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, input_is_key_down, "vise.input.is_key_down");
    lua_setfield(vm, -2, "is_key_down");
    lua_pushcfunction(vm, input_is_down, "vise.input.is_down");
    lua_setfield(vm, -2, "is_down");
    lua_pushcfunction(vm, input_just_pressed, "vise.input.just_pressed");
    lua_setfield(vm, -2, "just_pressed");
    lua_pushcfunction(vm, input_pad_connected, "vise.input.pad_connected");
    lua_setfield(vm, -2, "pad_connected");
    lua_pushcfunction(vm, input_pad_is_down, "vise.input.pad_is_down");
    lua_setfield(vm, -2, "pad_is_down");
    lua_pushcfunction(vm, input_pad_just_pressed, "vise.input.pad_just_pressed");
    lua_setfield(vm, -2, "pad_just_pressed");
    lua_pushcfunction(vm, input_pad_axis, "vise.input.pad_axis");
    lua_setfield(vm, -2, "pad_axis");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "input");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, events_on, "vise.events.on");
    lua_setfield(vm, -2, "on");
    lua_pushcfunction(vm, events_off, "vise.events.off");
    lua_setfield(vm, -2, "off");
    lua_pushcfunction(vm, events_emit, "vise.events.emit");
    lua_setfield(vm, -2, "emit");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "events");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, timer_after, "vise.timer.after");
    lua_setfield(vm, -2, "after");
    lua_pushcfunction(vm, timer_every, "vise.timer.every");
    lua_setfield(vm, -2, "every");
    lua_pushcfunction(vm, timer_cancel, "vise.timer.cancel");
    lua_setfield(vm, -2, "cancel");
    lua_pushcfunction(vm, timer_clear, "vise.timer.clear");
    lua_setfield(vm, -2, "clear");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "timer");

    lua_createtable(vm, 0, 5);
    lua_pushcfunction(vm, storage_get, "vise.storage.get");
    lua_setfield(vm, -2, "get");
    lua_pushcfunction(vm, storage_set, "vise.storage.set");
    lua_setfield(vm, -2, "set");
    lua_pushcfunction(vm, storage_remove, "vise.storage.remove");
    lua_setfield(vm, -2, "remove");
    lua_pushcfunction(vm, storage_clear, "vise.storage.clear");
    lua_setfield(vm, -2, "clear");
    lua_pushcfunction(vm, storage_keys, "vise.storage.keys");
    lua_setfield(vm, -2, "keys");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "storage");

    lua_createtable(vm, 0, 1);
    lua_pushcfunction(vm, audio_play, "vise.audio.play");
    lua_setfield(vm, -2, "play");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "audio");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, menu_sync, "vise.menu.sync");
    lua_setfield(vm, -2, "sync");
    lua_pushcfunction(vm, menu_poll_cmd, "vise.menu.poll_cmd");
    lua_setfield(vm, -2, "poll_cmd");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "menu");

    lua_createtable(vm, 0, 29);
    lua_pushcfunction(vm, ui_available, "vise.ui.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, ui_on_menu, "vise.ui.on_menu");
    lua_setfield(vm, -2, "on_menu");
    lua_pushcfunction(vm, ui_on_hud, "vise.ui.on_hud");
    lua_setfield(vm, -2, "on_hud");
    lua_pushcfunction(vm, ui_window, "vise.ui.window");
    lua_setfield(vm, -2, "window");
    lua_pushcfunction(vm, ui_text, "vise.ui.text");
    lua_setfield(vm, -2, "text");
    lua_pushcfunction(vm, ui_button, "vise.ui.button");
    lua_setfield(vm, -2, "button");
    lua_pushcfunction(vm, ui_checkbox, "vise.ui.checkbox");
    lua_setfield(vm, -2, "checkbox");
    lua_pushcfunction(vm, ui_slider_float, "vise.ui.slider_float");
    lua_setfield(vm, -2, "slider_float");
    lua_pushcfunction(vm, ui_slider_int, "vise.ui.slider_int");
    lua_setfield(vm, -2, "slider_int");
    lua_pushcfunction(vm, ui_separator, "vise.ui.separator");
    lua_setfield(vm, -2, "separator");
    lua_pushcfunction(vm, ui_same_line, "vise.ui.same_line");
    lua_setfield(vm, -2, "same_line");
    lua_pushcfunction(vm, ui_push_color, "vise.ui.push_color");
    lua_setfield(vm, -2, "push_color");
    lua_pushcfunction(vm, ui_pop_color, "vise.ui.pop_color");
    lua_setfield(vm, -2, "pop_color");
    lua_pushcfunction(vm, ui_draw_rect, "vise.ui.draw_rect");
    lua_setfield(vm, -2, "draw_rect");
    lua_pushcfunction(vm, ui_draw_text, "vise.ui.draw_text");
    lua_setfield(vm, -2, "draw_text");
    lua_pushcfunction(vm, ui_draw_line, "vise.ui.draw_line");
    lua_setfield(vm, -2, "draw_line");
    lua_pushcfunction(vm, ui_draw_image, "vise.ui.draw_image");
    lua_setfield(vm, -2, "draw_image");
    lua_pushcfunction(vm, ui_load_font, "vise.ui.load_font");
    lua_setfield(vm, -2, "load_font");
    lua_pushcfunction(vm, ui_push_font, "vise.ui.push_font");
    lua_setfield(vm, -2, "push_font");
    lua_pushcfunction(vm, ui_pop_font, "vise.ui.pop_font");
    lua_setfield(vm, -2, "pop_font");
    lua_pushcfunction(vm, ui_measure_text, "vise.ui.measure_text");
    lua_setfield(vm, -2, "measure_text");
    lua_pushcfunction(vm, ui_canvas_create, "vise.ui.canvas_create");
    lua_setfield(vm, -2, "canvas_create");
    lua_pushcfunction(vm, ui_canvas_update, "vise.ui.canvas_update");
    lua_setfield(vm, -2, "canvas_update");
    lua_pushcfunction(vm, ui_canvas_draw, "vise.ui.canvas_draw");
    lua_setfield(vm, -2, "canvas_draw");
    lua_pushcfunction(vm, ui_canvas_destroy, "vise.ui.canvas_destroy");
    lua_setfield(vm, -2, "canvas_destroy");
    lua_pushcfunction(vm, ui_viewport_size, "vise.ui.viewport_size");
    lua_setfield(vm, -2, "viewport_size");
    lua_pushcfunction(vm, ui_push_clip_rect, "vise.ui.push_clip_rect");
    lua_setfield(vm, -2, "push_clip_rect");
    lua_pushcfunction(vm, ui_pop_clip_rect, "vise.ui.pop_clip_rect");
    lua_setfield(vm, -2, "pop_clip_rect");
    lua_pushcfunction(vm, ui_draw_rect_outline, "vise.ui.draw_rect_outline");
    lua_setfield(vm, -2, "draw_rect_outline");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "ui");

    lua_createtable(vm, 0, 9);
    lua_pushcfunction(vm, gameui_available, "vise.gameui.available");
    lua_setfield(vm, -2, "available");
    lua_pushcfunction(vm, gameui_status, "vise.gameui.status");
    lua_setfield(vm, -2, "status");
    lua_pushcfunction(vm, gameui_notice, "vise.gameui.notice");
    lua_setfield(vm, -2, "notice");
    lua_pushcfunction(vm, gameui_cancel, "vise.gameui.cancel");
    lua_setfield(vm, -2, "cancel");
    lua_pushcfunction(vm, gameui_hud, "vise.gameui.hud");
    lua_setfield(vm, -2, "hud");
    lua_pushcfunction(vm, gameui_hud_poll, "vise.gameui.hud_poll");
    lua_setfield(vm, -2, "hud_poll");
    lua_pushcfunction(vm, gameui_prompt, "vise.gameui.prompt");
    lua_setfield(vm, -2, "prompt");
    lua_pushcfunction(vm, gameui_prompt_pressed, "vise.gameui.prompt_pressed");
    lua_setfield(vm, -2, "prompt_pressed");
    lua_pushcfunction(vm, gameui_prompt_hide, "vise.gameui.prompt_hide");
    lua_setfield(vm, -2, "prompt_hide");
    lua_pushcfunction(vm, gameui_group, "vise.gameui.group");
    lua_setfield(vm, -2, "group");
    lua_pushcfunction(vm, gameui_group_poll, "vise.gameui.group_poll");
    lua_setfield(vm, -2, "group_poll");
    lua_pushcfunction(vm, gameui_group_close, "vise.gameui.group_close");
    lua_setfield(vm, -2, "group_close");
    lua_pushcfunction(vm, gameui_page, "vise.gameui.page");
    lua_setfield(vm, -2, "page");
    lua_pushcfunction(vm, gameui_page_close, "vise.gameui.page_close");
    lua_setfield(vm, -2, "page_close");
    lua_pushcfunction(vm, gameui_page_update, "vise.gameui.page_update");
    lua_setfield(vm, -2, "page_update");
    lua_pushcfunction(vm, gameui_page_poll, "vise.gameui.page_poll");
    lua_setfield(vm, -2, "page_poll");

    lua_createtable(vm, 0, 10);
    lua_pushcfunction(vm, gameui_phone_app_add, "vise.gameui.phone.app_add");
    lua_setfield(vm, -2, "app_add");
    lua_pushcfunction(vm, gameui_phone_app_remove, "vise.gameui.phone.app_remove");
    lua_setfield(vm, -2, "app_remove");
    lua_pushcfunction(vm, gameui_phone_reminder_add, "vise.gameui.phone.reminder_add");
    lua_setfield(vm, -2, "reminder_add");
    lua_pushcfunction(vm, gameui_phone_message_send, "vise.gameui.phone.message_send");
    lua_setfield(vm, -2, "message_send");
    lua_pushcfunction(vm, gameui_phone_feed_post, "vise.gameui.phone.feed_post");
    lua_setfield(vm, -2, "feed_post");
    lua_pushcfunction(vm, gameui_phone_wallpaper_set, "vise.gameui.phone.wallpaper_set");
    lua_setfield(vm, -2, "wallpaper_set");
    lua_pushcfunction(vm, gameui_phone_picture_set, "vise.gameui.phone.picture_set");
    lua_setfield(vm, -2, "picture_set");
    lua_pushcfunction(vm, gameui_phone_is_open, "vise.gameui.phone.is_open");
    lua_setfield(vm, -2, "is_open");
    lua_pushcfunction(vm, gameui_phone_screen_rect, "vise.gameui.phone.screen_rect");
    lua_setfield(vm, -2, "screen_rect");
    lua_pushcfunction(vm, gameui_phone_set_screen_rect, "vise.gameui.phone.set_screen_rect");
    lua_setfield(vm, -2, "set_screen_rect");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "phone");

    lua_createtable(vm, 0, 2);
    lua_pushcfunction(vm, gameui_pause_row_add, "vise.gameui.pause.row_add");
    lua_setfield(vm, -2, "row_add");
    lua_pushcfunction(vm, gameui_pause_row_remove, "vise.gameui.pause.row_remove");
    lua_setfield(vm, -2, "row_remove");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "pause");

    lua_createtable(vm, 0, 4);
    lua_pushcfunction(vm, gameui_settings_section_add, "vise.gameui.settings.section_add");
    lua_setfield(vm, -2, "section_add");
    lua_pushcfunction(vm, gameui_settings_section_remove, "vise.gameui.settings.section_remove");
    lua_setfield(vm, -2, "section_remove");
    lua_pushcfunction(vm, gameui_settings_row_add, "vise.gameui.settings.row_add");
    lua_setfield(vm, -2, "row_add");
    lua_pushcfunction(vm, gameui_settings_row_remove, "vise.gameui.settings.row_remove");
    lua_setfield(vm, -2, "row_remove");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "settings");

    lua_createtable(vm, 0, 3);
    lua_pushcfunction(vm, gameui_radio_station_add, "vise.gameui.radio.station_add");
    lua_setfield(vm, -2, "station_add");
    lua_pushcfunction(vm, gameui_radio_station_remove, "vise.gameui.radio.station_remove");
    lua_setfield(vm, -2, "station_remove");
    lua_pushcfunction(vm, gameui_radio_tile_set, "vise.gameui.radio.tile_set");
    lua_setfield(vm, -2, "tile_set");
    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "radio");

    lua_pushcfunction(vm, gameui_picture_load, "vise.gameui.picture_load");
    lua_setfield(vm, -2, "picture_load");
    lua_pushcfunction(vm, gameui_picture_release, "vise.gameui.picture_release");
    lua_setfield(vm, -2, "picture_release");
    lua_pushcfunction(vm, gameui_picture_bind, "vise.gameui.picture_bind");
    lua_setfield(vm, -2, "picture_bind");
    lua_pushcfunction(vm, gameui_game_atlas, "vise.gameui.game_atlas");
    lua_setfield(vm, -2, "game_atlas");
    lua_pushcfunction(vm, gameui_texture_set, "vise.gameui.texture_set");
    lua_setfield(vm, -2, "texture_set");
    lua_pushcfunction(vm, gameui_texture_set_release, "vise.gameui.texture_set_release");
    lua_setfield(vm, -2, "texture_set_release");

    lua_setreadonly(vm, -1, true);
    lua_setfield(vm, -2, "gameui");

    lua_setreadonly(vm, -1, true);
    lua_setglobal(vm, "vise");
    if (script(vm).enable_require_) {
        lua_pushcfunction(vm, require_module, "require");
        lua_setglobal(vm, "require");
    }
    luaL_sandbox(vm);
    return 0;
}

int Script::log(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    length = std::min(length, log_length);

    if (self.loading_) {
        if (self.init_log_count_ < self.init_logs_.size()) {
            auto& line = self.init_logs_[self.init_log_count_++];
            std::copy_n(text, length, line.text.data());
            line.length = length;
        }
    } else if (self.ui_bridge_active_ != nullptr) {
        if (self.ui_log_count_ < log_limit) {
            ++self.ui_log_count_;
            self.host_.log(VISE_LOG_INFO, std::string_view(text, length));
        }
    } else if (self.tick_log_count_ < log_limit) {
        ++self.tick_log_count_;
        self.host_.log(VISE_LOG_INFO, std::string_view(text, length));
    }
    return 0;
}

int Script::register_tick(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register tick handlers during initialization");
    if (self.handler_count_ == self.handlers_.size())
        luaL_errorL(vm, "Luau tick handler limit exceeded");

    self.handlers_[self.handler_count_].function = lua_ref(vm, 1);
    ++self.handler_count_;
    return 0;
}

int Script::register_unload(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (self.unloading_)
        luaL_errorL(vm, "unload handlers cannot be registered while unloading");
    if (self.unload_handler_count_ == self.unload_handlers_.size())
        luaL_errorL(vm, "Luau unload handler limit exceeded");

    self.unload_handlers_[self.unload_handler_count_] = lua_ref(vm, 1);
    ++self.unload_handler_count_;
    return 0;
}

int Script::wait(lua_State* vm)
{
    auto* handler = script(vm).current_;
    if (!handler || handler->thread != vm)
        luaL_errorL(vm, "WAIT requires a running tick handler");
    const auto milliseconds = luaL_checknumber(vm, 1);
    if (!std::isfinite(milliseconds) || milliseconds < 0 || milliseconds > 60000)
        luaL_errorL(vm, "WAIT expects 0 to 60000 milliseconds");

    handler->remaining = milliseconds / 1000.0;
    return lua_yield(vm, 0);
}

int Script::joaat(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint32_t hash = compute_joaat(std::string_view(text, length));
    lua_pushnumber(vm, static_cast<double>(hash));
    return 1;
}

int Script::joaat_lit(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint32_t hash = compute_joaat_lit(std::string_view(text, length));
    lua_pushnumber(vm, static_cast<double>(hash));
    return 1;
}

int Script::mm3_64(lua_State* vm)
{
    std::size_t length = 0;
    const char* text = luaL_checklstring(vm, 1, &length);
    const uint64_t hash = compute_mm3_64(std::string_view(text, length));
    std::array<char, 18> hex{};
    format_hex_u64(hash, hex);
    lua_pushlstring(vm, hex.data(), hex.size());
    return 1;
}

int Script::version(lua_State* vm)
{
    lua_createtable(vm, 0, 4);
    lua_pushlstring(vm, runtime_version.data(), runtime_version.size());
    lua_setfield(vm, -2, "version");
    lua_pushnumber(vm, static_cast<double>(VISE_ABI_MAJOR));
    lua_setfield(vm, -2, "abi_major");
    lua_pushnumber(vm, static_cast<double>(VISE_ABI_MINOR));
    lua_setfield(vm, -2, "abi_minor");
    lua_pushlstring(vm, runtime_engine.data(), runtime_engine.size());
    lua_setfield(vm, -2, "engine");
    return 1;
}

int Script::platform(lua_State* vm)
{
    constexpr std::string_view name = runtime_platform();
    lua_pushlstring(vm, name.data(), name.size());
    return 1;
}

int Script::native_available(lua_State* vm)
{
    lua_pushboolean(vm, script(vm).host_.has_natives() ? 1 : 0);
    return 1;
}

int Script::native_resolve(lua_State* vm)
{
    std::size_t length = 0;
    const char* name = luaL_checklstring(vm, 1, &length);
    uint64_t hash = 0;
    if (script(vm).host_.resolve_native_name(std::string_view(name, length), &hash) != VISE_OK) {
        lua_pushnil(vm);
        return 1;
    }
    std::array<char, 18> hex{};
    format_hex_u64(hash, hex);
    lua_pushlstring(vm, hex.data(), hex.size());
    return 1;
}

int Script::native_handle_valid(lua_State* vm)
{
    if (lua_type(vm, 1) != LUA_TSTRING) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    std::size_t length = 0;
    const char* bytes = lua_tolstring(vm, 1, &length);
    if (length != 16u || !bytes) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    bool non_zero = false;
    for (std::size_t i = 0; i < 16u; ++i) {
        if (bytes[i] != 0) {
            non_zero = true;
            break;
        }
    }
    lua_pushboolean(vm, non_zero ? 1 : 0);
    return 1;
}

// Game code reads and writes vector arguments with aligned 16-byte moves (movaps), which
// fault on anything less, and a Luau buffer's bytes are only 8-byte aligned. A buf argument
// that is not 16-byte aligned therefore reaches the native as an aligned copy, which goes
// back into the Luau buffer after the call.
constexpr std::uintptr_t native_buffer_alignment = 16u;

struct BufferCopies {
    struct Copy {
        void* luau = nullptr;
        const void* passed = nullptr;
        std::size_t len = 0;
    };
    std::array<Copy, VISE_NATIVE_MAX_ARGS> items{};
    std::size_t count = 0;

    // The copy already made for this buffer, if it came before in the same call: one buffer
    // passed twice must stay one address, or the second copy would undo writes to the first.
    [[nodiscard]] const void* find(const void* luau) const noexcept
    {
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].luau == luau)
                return items[i].passed;
        }
        return nullptr;
    }

    void copy_back() const noexcept
    {
        for (std::size_t i = 0; i < count; ++i)
            std::memcpy(items[i].luau, items[i].passed, items[i].len);
    }
};

void pack_native_args(lua_State* vm, const ParsedSignature& sig, int first_arg,
                      vise::NativeCall& call, BufferCopies& copies)
{
    const int provided = lua_gettop(vm) - (first_arg - 1);
    if (provided != static_cast<int>(sig.arg_lua_count)) {
        luaL_errorL(vm, "native signature expects %d arguments, got %d",
                   static_cast<int>(sig.arg_lua_count), provided);
    }

    int arg_idx = first_arg;
    for (std::size_t i = 0; i < sig.arg_type_count; ++i) {
        switch (sig.args[i]) {
        case NativeSlotType::i32: {
            const double val = luaL_checknumber(vm, arg_idx);
            if (!std::isfinite(val) || val < -2147483648.0 || val > 2147483647.0)
                luaL_argerror(vm, arg_idx, "i32 argument out of range");
            call.push_i32(static_cast<int32_t>(val));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::u32: {
            const double val = luaL_checknumber(vm, arg_idx);
            if (!std::isfinite(val) || val < 0.0 || val > 4294967295.0)
                luaL_argerror(vm, arg_idx, "u32 argument out of range");
            call.push_u32(static_cast<uint32_t>(val));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::boolean: {
            call.push_bool(luaL_checkboolean(vm, arg_idx) != 0);
            arg_idx += 1;
            break;
        }
        case NativeSlotType::f32: {
            const double val = luaL_checknumber(vm, arg_idx);
            const float f = static_cast<float>(val);
            if (!std::isfinite(val) || !std::isfinite(f))
                luaL_argerror(vm, arg_idx, "f32 argument must be finite");
            call.push_f32(f);
            arg_idx += 1;
            break;
        }
        case NativeSlotType::i64: {
            const int arg_type = lua_type(vm, arg_idx);
            if (arg_type == LUA_TSTRING) {
                std::size_t len = 0;
                const char* text = lua_tolstring(vm, arg_idx, &len);
                int64_t parsed = 0;
                if (!parse_i64_string(std::string_view(text, len), parsed))
                    luaL_argerror(vm, arg_idx, "invalid i64 string");
                call.push_i64(parsed);
            } else if (arg_type == LUA_TNUMBER) {
                const double val = lua_tonumber(vm, arg_idx);
                if (!std::isfinite(val) || val < -9223372036854775808.0 ||
                    val >= 9223372036854775808.0) {
                    luaL_argerror(vm, arg_idx, "i64 argument out of range");
                }
                call.push_i64(static_cast<int64_t>(val));
            } else {
                luaL_typeerror(vm, arg_idx, "number or string");
            }
            arg_idx += 1;
            break;
        }
        case NativeSlotType::u64: {
            const int arg_type = lua_type(vm, arg_idx);
            if (arg_type == LUA_TSTRING) {
                std::size_t len = 0;
                const char* text = lua_tolstring(vm, arg_idx, &len);
                uint64_t parsed = 0;
                if (!parse_u64_string(std::string_view(text, len), parsed))
                    luaL_argerror(vm, arg_idx, "invalid u64 string");
                call.push_u64(parsed);
            } else if (arg_type == LUA_TNUMBER) {
                const double val = lua_tonumber(vm, arg_idx);
                if (!std::isfinite(val) || val < 0.0 || val >= 18446744073709551616.0)
                    luaL_argerror(vm, arg_idx, "u64 argument out of range");
                call.push_u64(static_cast<uint64_t>(val));
            } else {
                luaL_typeerror(vm, arg_idx, "number or string");
            }
            arg_idx += 1;
            break;
        }
        case NativeSlotType::handle: {
            std::size_t len = 0;
            const char* bytes = luaL_checklstring(vm, arg_idx, &len);
            if (len != 16u)
                luaL_argerror(vm, arg_idx, "handle must be a 16-byte string");
            uint64_t lo = 0;
            uint64_t hi = 0;
            std::memcpy(&lo, bytes, sizeof(lo));
            std::memcpy(&hi, bytes + sizeof(lo), sizeof(hi));
            call.push_handle({lo, hi});
            arg_idx += 1;
            break;
        }
        case NativeSlotType::vec3: {
            const double dx = luaL_checknumber(vm, arg_idx);
            const double dy = luaL_checknumber(vm, arg_idx + 1);
            const double dz = luaL_checknumber(vm, arg_idx + 2);
            const float x = static_cast<float>(dx);
            const float y = static_cast<float>(dy);
            const float z = static_cast<float>(dz);
            if (!std::isfinite(dx) || !std::isfinite(x))
                luaL_argerror(vm, arg_idx, "vec3 x argument must be finite");
            if (!std::isfinite(dy) || !std::isfinite(y))
                luaL_argerror(vm, arg_idx + 1, "vec3 y argument must be finite");
            if (!std::isfinite(dz) || !std::isfinite(z))
                luaL_argerror(vm, arg_idx + 2, "vec3 z argument must be finite");
            call.push_vec3({x, y, z});
            arg_idx += 3;
            break;
        }
        case NativeSlotType::buffer: {
            // The buffer is an argument on the Luau stack, so it stays alive (and Luau's
            // collector never moves it) until the native returns.
            std::size_t len = 0;
            void* bytes = luaL_checkbuffer(vm, arg_idx, &len);
            if (len == 0u || !bytes)
                luaL_argerror(vm, arg_idx, "buf argument must not be empty");
            auto address = reinterpret_cast<std::uintptr_t>(bytes);
            if (const void* copied = copies.find(bytes)) {
                address = reinterpret_cast<std::uintptr_t>(copied);
            } else if (address % native_buffer_alignment != 0u) {
                // The copy is a Luau buffer left on the stack, like a str argument's copy: it
                // stays alive and in place until the native returns, and it counts against
                // the script's memory limit.
                luaL_checkstack(vm, 1, "native buf argument");
                auto* room = static_cast<char*>(
                    lua_newbuffer(vm, len + native_buffer_alignment - 1u));
                address = (reinterpret_cast<std::uintptr_t>(room) + native_buffer_alignment - 1u) &
                          ~(native_buffer_alignment - 1u);
                auto* aligned = reinterpret_cast<void*>(address);
                std::memcpy(aligned, bytes, len);
                copies.items[copies.count] = {bytes, aligned, len};
                copies.count += 1u;
            }
            call.push_u64(static_cast<uint64_t>(address));
            arg_idx += 1;
            break;
        }
        case NativeSlotType::string: {
            // Numbers are not coerced: a count passed where text belongs is a mistake.
            if (lua_type(vm, arg_idx) != LUA_TSTRING)
                luaL_typeerror(vm, arg_idx, "string");
            std::size_t len = 0;
            const char* text = lua_tolstring(vm, arg_idx, &len);
            if (std::memchr(text, 0, len) != nullptr)
                luaL_argerror(vm, arg_idx, "str argument must not contain a NUL byte");
            // The native gets its own copy, in a Luau buffer left on the stack: it stays
            // alive and in place until the native returns, it counts against the script's
            // memory limit, and a native that writes to it cannot reach the Luau string.
            luaL_checkstack(vm, 1, "native string argument");
            auto* copy = static_cast<char*>(lua_newbuffer(vm, len + 1u));
            std::memcpy(copy, text, len);
            copy[len] = '\0';
            call.push_u64(static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(copy)));
            arg_idx += 1;
            break;
        }
        }
    }
}

int push_native_returns(lua_State* vm, const ParsedSignature& sig, const vise::NativeCall& call)
{
    if (sig.ret_lua_count > 0u)
        luaL_checkstack(vm, static_cast<int>(sig.ret_lua_count), "native return stack");

    uint32_t slot = 0;
    for (std::size_t i = 0; i < sig.ret_type_count; ++i) {
        switch (sig.rets[i]) {
        case NativeSlotType::i32:
            lua_pushnumber(vm, static_cast<double>(call.return_i32(slot)));
            slot += 1u;
            break;
        case NativeSlotType::u32:
            lua_pushnumber(vm, static_cast<double>(static_cast<uint32_t>(call.return_u64(slot))));
            slot += 1u;
            break;
        case NativeSlotType::boolean:
            lua_pushboolean(vm, call.return_bool(slot) ? 1 : 0);
            slot += 1u;
            break;
        case NativeSlotType::f32:
            lua_pushnumber(vm, static_cast<double>(call.return_f32(slot)));
            slot += 1u;
            break;
        case NativeSlotType::i64:
            lua_pushnumber(vm, static_cast<double>(static_cast<int64_t>(call.return_u64(slot))));
            slot += 1u;
            break;
        case NativeSlotType::u64: {
            std::array<char, 18> hex{};
            format_hex_u64(call.return_u64(slot), hex);
            lua_pushlstring(vm, hex.data(), hex.size());
            slot += 1u;
            break;
        }
        case NativeSlotType::handle: {
            const vise::NativeHandle handle = call.return_handle(slot);
            char bytes[16]{};
            std::memcpy(bytes, &handle.lo, sizeof(handle.lo));
            std::memcpy(bytes + sizeof(handle.lo), &handle.hi, sizeof(handle.hi));
            lua_pushlstring(vm, bytes, sizeof(bytes));
            slot += 2u;
            break;
        }
        case NativeSlotType::vec3: {
            const vise::Vec3 v = call.return_vec3(slot);
            lua_pushnumber(vm, static_cast<double>(v.x));
            lua_pushnumber(vm, static_cast<double>(v.y));
            lua_pushnumber(vm, static_cast<double>(v.z));
            slot += 2u;
            break;
        }
        case NativeSlotType::buffer:
            // parse_signature() rejects buf returns.
            slot += 1u;
            break;
        case NativeSlotType::string: {
            // The cell is whatever the native left there; read it without trusting it.
            std::array<char, vise::luau::max_native_string_bytes> text;
            const vise::luau::CStringRead read =
                vise::luau::read_c_string(call.return_u64(slot), text.data(), text.size());
            if (read.ok)
                lua_pushlstring(vm, text.data(), read.length);
            else
                lua_pushnil(vm);
            slot += 1u;
            break;
        }
        }
    }
    return static_cast<int>(sig.ret_lua_count);
}

int Script::native_call(lua_State* vm)
{
    auto& self = script(vm);

    std::size_t target_len = 0;
    const char* target_str = luaL_checklstring(vm, 1, &target_len);
    const std::string_view target(target_str, target_len);
    if (target.empty())
        luaL_argerror(vm, 1, "native target must not be empty");

    std::size_t sig_len = 0;
    const char* sig_str = luaL_checklstring(vm, 2, &sig_len);

    ParsedSignature sig{};
    const char* parse_err = nullptr;
    if (!parse_signature(std::string_view(sig_str, sig_len), sig, parse_err))
        luaL_argerror(vm, 2, parse_err);

    vise::NativeCall call{};
    BufferCopies copies{};
    pack_native_args(vm, sig, 3, call, copies);

    uint64_t hash = 0;
    if (target.size() >= 2u && target[0] == '0' && (target[1] == 'x' || target[1] == 'X')) {
        if (!parse_hex_u64(target, hash) || hash == 0u)
            luaL_argerror(vm, 1, "invalid 64-bit hex native hash");
    } else {
        const vise_status_t resolve_status = self.host_.resolve_native_name(target, &hash);
        if (resolve_status != VISE_OK) {
            luaL_errorL(vm, "vise.native.call resolve failed for '%.*s': %s",
                        static_cast<int>(std::min(target.size(), max_native_name_in_error)),
                        target.data(), vise_status_name(resolve_status));
        }
    }

    if (self.loading_ || (!self.current_ && !self.in_tick_event_))
        luaL_errorL(vm, "vise.native.call failed: %s", vise_status_name(VISE_ERR_UNAVAILABLE));

    const vise_status_t status = self.host_.invoke_native(hash, call);
    copies.copy_back();
    if (status != VISE_OK)
        luaL_errorL(vm, "vise.native.call failed: %s", vise_status_name(status));

    return push_native_returns(vm, sig, call);
}

int Script::native_interface_call(lua_State* vm)
{
    auto& self = script(vm);

    const double type_id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(type_id_num) || type_id_num < 0.0 || type_id_num > 4294967295.0 ||
        std::trunc(type_id_num) != type_id_num) {
        luaL_argerror(vm, 1, "type_id must be a uint32");
    }
    const double slot_num = luaL_checknumber(vm, 2);
    if (!std::isfinite(slot_num) || slot_num < 0.0 || slot_num > 4294967295.0 ||
        std::trunc(slot_num) != slot_num) {
        luaL_argerror(vm, 2, "method_slot must be a uint32");
    }

    std::size_t sig_len = 0;
    const char* sig_str = luaL_checklstring(vm, 3, &sig_len);

    ParsedSignature sig{};
    const char* parse_err = nullptr;
    if (!parse_signature(std::string_view(sig_str, sig_len), sig, parse_err))
        luaL_argerror(vm, 3, parse_err);

    vise::NativeCall call{};
    BufferCopies copies{};
    pack_native_args(vm, sig, 4, call, copies);

    if (self.loading_ || (!self.current_ && !self.in_tick_event_)) {
        luaL_errorL(vm, "vise.native.interface_call failed: %s",
                   vise_status_name(VISE_ERR_UNAVAILABLE));
    }

    const vise_status_t status = self.host_.invoke_interface(
        static_cast<uint32_t>(type_id_num), static_cast<uint32_t>(slot_num), call);
    copies.copy_back();
    if (status != VISE_OK)
        luaL_errorL(vm, "vise.native.interface_call failed: %s", vise_status_name(status));

    return push_native_returns(vm, sig, call);
}

namespace {

// An address as scripts hold it: the hex string a `u64` return gives, or a number.
uint64_t check_address_arg(lua_State* vm, int idx)
{
    const int type = lua_type(vm, idx);
    if (type == LUA_TSTRING) {
        std::size_t len = 0;
        const char* text = lua_tolstring(vm, idx, &len);
        uint64_t parsed = 0;
        if (!parse_u64_string(std::string_view(text, len), parsed))
            luaL_argerror(vm, idx, "invalid address string");
        return parsed;
    }
    if (type == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, idx);
        if (!std::isfinite(value) || value < 0.0 || value >= 18446744073709551616.0 ||
            value != std::floor(value)) {
            luaL_argerror(vm, idx, "address out of range");
        }
        return static_cast<uint64_t>(value);
    }
    luaL_typeerror(vm, idx, "number or string");
}

} // namespace

int Script::memory_read(lua_State* vm)
{
    const uint64_t address = check_address_arg(vm, 1);
    // A number and nothing else: the address may be a string, so a string here is far more
    // likely the two arguments swapped than a size.
    luaL_checktype(vm, 2, LUA_TNUMBER);
    const double size = lua_tonumber(vm, 2);
    if (!(size >= 1.0) || size > static_cast<double>(vise::luau::max_memory_read_bytes) ||
        size != std::floor(size)) {
        luaL_argerror(vm, 2, "size must be a whole number from 1 to 4096");
    }
    // Read into scratch first, so an unreadable address leaves no buffer behind.
    std::array<char, vise::luau::max_memory_read_bytes> bytes;
    const auto count = static_cast<std::size_t>(size);
    if (!vise::luau::read_bytes(address, bytes.data(), count)) {
        lua_pushnil(vm);
        return 1;
    }
    std::memcpy(lua_newbuffer(vm, count), bytes.data(), count);
    return 1;
}

int Script::memory_read_string(lua_State* vm)
{
    const uint64_t address = check_address_arg(vm, 1);
    std::array<char, vise::luau::max_native_string_bytes> text;
    const vise::luau::CStringRead read = vise::luau::read_c_string(address, text.data(), text.size());
    if (read.ok)
        lua_pushlstring(vm, text.data(), read.length);
    else
        lua_pushnil(vm);
    return 1;
}

int Script::input_is_key_down(lua_State* vm)
{
    const double vk = luaL_checknumber(vm, 1);
    if (!std::isfinite(vk) || vk < 0.0 || vk > 255.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    lua_pushboolean(vm, vise::luau::is_virtual_key_down_foreground(static_cast<int>(vk)) ? 1 : 0);
    return 1;
}

int Script::input_is_down(lua_State* vm)
{
    const int vk = resolve_lua_vk_arg(vm, 1);
    if (vk < 0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    lua_pushboolean(vm, vise::luau::is_virtual_key_down_foreground(vk) ? 1 : 0);
    return 1;
}

int Script::input_just_pressed(lua_State* vm)
{
    auto& self = script(vm);
    const int vk = resolve_lua_vk_arg(vm, 1);
    if (vk < 0 || self.loading_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto idx = static_cast<std::size_t>(vk);
    if (self.input_watched_[idx] == 0u) {
        self.input_watched_[idx] = 1u;
        self.input_prev_[idx] = 0u;
        self.input_curr_[idx] = vise::luau::is_virtual_key_down_foreground(vk) ? 1u : 0u;
    }
    const bool pressed = (self.input_curr_[idx] != 0u) && (self.input_prev_[idx] == 0u);
    lua_pushboolean(vm, pressed ? 1 : 0);
    return 1;
}

int Script::input_pad_connected(lua_State* vm)
{
    vise::luau::request_pad_polling();
    lua_pushboolean(vm, vise::luau::current_pad_state().connected ? 1 : 0);
    return 1;
}

int Script::input_pad_is_down(lua_State* vm)
{
    const uint32_t mask = vise::luau::resolve_pad_button(check_lua_pad_name(vm, 1));
    vise::luau::request_pad_polling();
    lua_pushboolean(vm, (vise::luau::current_pad_state().buttons & mask) != 0u ? 1 : 0);
    return 1;
}

int Script::input_pad_just_pressed(lua_State* vm)
{
    auto& self = script(vm);
    const uint32_t mask = vise::luau::resolve_pad_button(check_lua_pad_name(vm, 1));
    vise::luau::request_pad_polling();
    if (mask == 0u || self.loading_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    // Buttons are sampled once per tick for each script that asks, so a press is seen by
    // every script and stays "just pressed" for the whole tick.
    if (!self.pad_watched_) {
        self.pad_watched_ = true;
        self.pad_prev_ = 0u;
        self.pad_curr_ = vise::luau::current_pad_state().buttons;
    }
    const bool pressed = (self.pad_curr_ & mask) != 0u && (self.pad_prev_ & mask) == 0u;
    lua_pushboolean(vm, pressed ? 1 : 0);
    return 1;
}

int Script::input_pad_axis(lua_State* vm)
{
    const int axis = vise::luau::resolve_pad_axis(check_lua_pad_name(vm, 1));
    vise::luau::request_pad_polling();
    const double value =
        axis < 0 ? 0.0
                 : static_cast<double>(
                       vise::luau::current_pad_state().axes[static_cast<std::size_t>(axis)]);
    lua_pushnumber(vm, value);
    return 1;
}

int Script::events_on(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name(name_ptr, name_len);
    if (name.empty() || name.size() > max_event_name_bytes ||
        name.find('\0') != std::string_view::npos) {
        luaL_argerror(vm, 1, "event name must be 1..128 bytes without NUL");
    }
    luaL_checktype(vm, 2, LUA_TFUNCTION);

    if (!self.event_bus_)
        luaL_errorL(vm, "vise.events unavailable");

    const int fn_ref = lua_ref(vm, 2);
    const uint64_t token =
        self.event_bus_->subscribe(&self, std::string(name), fn_ref, !self.loading_);
    if (token == 0u) {
        lua_unref(vm, fn_ref);
        luaL_errorL(vm, "Luau event subscription limit exceeded");
    }
    lua_pushnumber(vm, static_cast<double>(token));
    return 1;
}

int Script::events_off(lua_State* vm)
{
    auto& self = script(vm);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || std::trunc(raw) != raw ||
        raw > 9007199254740992.0 || !self.event_bus_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const bool removed =
        self.event_bus_->unsubscribe(&self, static_cast<uint64_t>(raw), self.vm_.get());
    lua_pushboolean(vm, removed ? 1 : 0);
    return 1;
}

int Script::events_emit(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name(name_ptr, name_len);
    if (name.empty() || name.size() > max_event_name_bytes ||
        name.find('\0') != std::string_view::npos) {
        luaL_argerror(vm, 1, "event name must be 1..128 bytes without NUL");
    }
    if (!self.event_bus_)
        luaL_errorL(vm, "vise.events unavailable");
    if (self.event_bus_->emit_depth() >= max_event_emit_depth)
        luaL_errorL(vm, "vise.events.emit recursion limit exceeded");

    vise::luau::DataValue payload(nullptr);
    if (!lua_isnoneornil(vm, 2)) {
        std::size_t nodes = 0;
        const char* err_msg = nullptr;
        if (!lua_to_data_value(vm, 2, payload, 0u, nodes, vise::luau::max_event_string_bytes,
                               err_msg)) {
            luaL_argerror(vm, 2, err_msg ? err_msg : "invalid event payload");
        }
    }

    if (self.loading_) {
        const std::size_t self_delivered =
            self.event_bus_->emit(&self, name, payload, false, true, false);
        if (self.init_events_.size() < max_init_queued_events)
            self.init_events_.push_back({std::string(name), std::move(payload)});
        lua_pushnumber(vm, static_cast<double>(self_delivered));
        return 1;
    }

    const bool allow_natives =
        (self.ui_bridge_active_ == nullptr) && (self.current_ != nullptr || self.in_tick_event_);
    const std::size_t delivered =
        self.event_bus_->emit(&self, name, payload, allow_natives, false, false);
    lua_pushnumber(vm, static_cast<double>(delivered));
    return 1;
}

int Script::schedule_timer(lua_State* vm, double delay_ms, double interval_ms, bool repeating)
{
    if (active_timer_count() >= max_timers_per_script)
        luaL_errorL(vm, "Luau timer limit exceeded");

    const int fn_ref = lua_ref(vm, 2);
    const uint64_t id = ++next_timer_id_;
    timers_.push_back({id, fn_ref, delay_ms, interval_ms, repeating, false});
    lua_pushnumber(vm, static_cast<double>(id));
    return 1;
}

void Script::compact_timers() noexcept
{
    std::erase_if(timers_, [](const Timer& timer) {
        return timer.cancelled || timer.fn_ref == LUA_NOREF;
    });
}

int Script::timer_after(lua_State* vm)
{
    auto& self = script(vm);
    const double delay_ms = luaL_checknumber(vm, 1);
    if (!std::isfinite(delay_ms) || delay_ms < 0.0 || delay_ms > max_timer_delay_ms)
        luaL_argerror(vm, 1, "delay_ms must be a finite number between 0 and 86400000");
    luaL_checktype(vm, 2, LUA_TFUNCTION);
    return self.schedule_timer(vm, delay_ms, 0.0, false);
}

int Script::timer_every(lua_State* vm)
{
    auto& self = script(vm);
    double interval_ms = luaL_checknumber(vm, 1);
    if (!std::isfinite(interval_ms) || interval_ms < 0.0 || interval_ms > max_timer_delay_ms)
        luaL_argerror(vm, 1, "interval_ms must be a finite number between 0 and 86400000");
    luaL_checktype(vm, 2, LUA_TFUNCTION);
    if (interval_ms < min_timer_interval_ms)
        interval_ms = min_timer_interval_ms;
    return self.schedule_timer(vm, interval_ms, interval_ms, true);
}

int Script::timer_cancel(lua_State* vm)
{
    auto& self = script(vm);
    const double raw = luaL_checknumber(vm, 1);
    if (!std::isfinite(raw) || raw < 1.0 || std::trunc(raw) != raw ||
        raw > 9007199254740992.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto target_id = static_cast<uint64_t>(raw);
    for (auto& timer : self.timers_) {
        if (timer.id == target_id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
            const int ref = timer.fn_ref;
            timer.fn_ref = LUA_NOREF;
            timer.cancelled = true;
            if (self.vm_)
                lua_unref(self.vm_.get(), ref);
            if (!self.iterating_timers_)
                self.compact_timers();
            lua_pushboolean(vm, 1);
            return 1;
        }
    }
    lua_pushboolean(vm, 0);
    return 1;
}

int Script::timer_clear(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t cancelled_count = 0;
    for (auto& timer : self.timers_) {
        if (!timer.cancelled && timer.fn_ref != LUA_NOREF) {
            const int ref = timer.fn_ref;
            timer.fn_ref = LUA_NOREF;
            timer.cancelled = true;
            if (self.vm_)
                lua_unref(self.vm_.get(), ref);
            ++cancelled_count;
        }
    }
    if (!self.iterating_timers_)
        self.timers_.clear();
    lua_pushnumber(vm, static_cast<double>(cancelled_count));
    return 1;
}

int Script::storage_get(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    if (!self.storage_) {
        lua_pushnil(vm);
        return 1;
    }
    const vise::luau::DataValue* value = self.storage_->get(key);
    if (!value) {
        lua_pushnil(vm);
        return 1;
    }
    push_data_value(vm, *value);
    return 1;
}

int Script::storage_set(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    if (!self.storage_ || self.storage_frozen_) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    if (lua_isnoneornil(vm, 2)) {
        const bool ok = (self.storage_->get(key) == nullptr) || self.storage_->remove(key);
        lua_pushboolean(vm, ok ? 1 : 0);
        return 1;
    }
    vise::luau::DataValue value;
    std::size_t nodes = 0;
    const char* err_msg = nullptr;
    if (!lua_to_data_value(vm, 2, value, 0u, nodes, vise::luau::max_data_string_bytes, err_msg))
        luaL_argerror(vm, 2, err_msg ? err_msg : "invalid storage value");

    const bool ok = self.storage_->set(key, std::move(value));
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::storage_remove(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t key_len = 0;
    const char* key_ptr = luaL_checklstring(vm, 1, &key_len);
    const std::string_view key(key_ptr, key_len);
    if (!vise::luau::is_valid_storage_key(key))
        luaL_argerror(vm, 1, "storage key must be 1..128 bytes without NUL");
    const bool removed =
        (self.storage_ && !self.storage_frozen_) ? self.storage_->remove(key) : false;
    lua_pushboolean(vm, removed ? 1 : 0);
    return 1;
}

int Script::storage_clear(lua_State* vm)
{
    auto& self = script(vm);
    const bool ok = (self.storage_ && !self.storage_frozen_) ? self.storage_->clear() : false;
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::storage_keys(lua_State* vm)
{
    auto& self = script(vm);
    if (!self.storage_) {
        lua_createtable(vm, 0, 0);
        return 1;
    }
    const auto keys = self.storage_->keys();
    lua_createtable(vm, static_cast<int>(keys.size()), 0);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        lua_pushlstring(vm, keys[i].data(), keys[i].size());
        lua_rawseti(vm, -2, static_cast<int>(i + 1u));
    }
    return 1;
}

int Script::menu_sync(lua_State* vm)
{
    std::size_t len = 0;
    const char* text = luaL_checklstring(vm, 1, &len);
    const bool ok = vise::luau::write_menu_bridge_json(std::string_view(text, len));
    lua_pushboolean(vm, ok ? 1 : 0);
    return 1;
}

int Script::menu_poll_cmd(lua_State* vm)
{
    const auto cmd = vise::luau::read_menu_bridge_cmd_json();
    if (!cmd) {
        lua_pushnil(vm);
        return 1;
    }
    lua_pushlstring(vm, cmd->data(), cmd->size());
    return 1;
}

const vise_luau_ui_bridge_v1& Script::require_ui_bridge(lua_State* vm, const char* fn_name) const
{
    if (!ui_bridge_active_)
        luaL_errorL(vm, "vise.ui.%s requires an active UI callback", fn_name);
    return *ui_bridge_active_;
}

const vise_luau_ui_bridge_v1* Script::bound_ui_bridge() const noexcept
{
    if (ui_bridge_slot_ == nullptr || !ui_bridge_slot_->has_value())
        return nullptr;
    return &ui_bridge_slot_->value();
}

bool ui_bridge_has(const vise_luau_ui_bridge_v1& bridge, std::size_t offset, std::size_t width)
{
    return static_cast<std::size_t>(bridge.size) >= offset + width;
}

int Script::ui_available(lua_State* vm)
{
    const auto& self = script(vm);
    const bool available = self.ui_bridge_slot_ != nullptr && self.ui_bridge_slot_->has_value();
    lua_pushboolean(vm, available ? 1 : 0);
    return 1;
}

int Script::ui_on_menu(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register UI menu handlers during initialization");
    if (self.menu_handler_count_ == self.menu_handlers_.size())
        luaL_errorL(vm, "Luau UI handler limit exceeded");

    self.menu_handlers_[self.menu_handler_count_++] = lua_ref(vm, 1);
    return 0;
}

int Script::ui_on_hud(lua_State* vm)
{
    auto& self = script(vm);
    luaL_checktype(vm, 1, LUA_TFUNCTION);
    if (!self.loading_)
        luaL_errorL(vm, "register UI HUD handlers during initialization");
    if (self.hud_handler_count_ == self.hud_handlers_.size())
        luaL_errorL(vm, "Luau UI handler limit exceeded");

    self.hud_handlers_[self.hud_handler_count_++] = lua_ref(vm, 1);
    return 0;
}

int Script::ui_window(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "window");
    const char* title = luaL_checkstring(vm, 1);
    luaL_checktype(vm, 2, LUA_TFUNCTION);

    float x = -1.0f;
    float y = -1.0f;
    float w = -1.0f;
    float h = -1.0f;
    uint32_t flags = VISE_LUAU_UI_WINDOW_NONE;
    bool has_bg = false;
    std::array<float, 4> bg{0.0f, 0.0f, 0.0f, 1.0f};

    if (!lua_isnoneornil(vm, 3)) {
        luaL_checktype(vm, 3, LUA_TTABLE);
        x = read_opt_table_float(vm, 3, "x", x);
        y = read_opt_table_float(vm, 3, "y", y);
        w = read_opt_table_float(vm, 3, "w", w);
        h = read_opt_table_float(vm, 3, "h", h);
        if (read_opt_table_bool(vm, 3, "no_title"))
            flags |= VISE_LUAU_UI_WINDOW_NO_TITLE;
        if (read_opt_table_bool(vm, 3, "no_resize"))
            flags |= VISE_LUAU_UI_WINDOW_NO_RESIZE;
        if (read_opt_table_bool(vm, 3, "no_move"))
            flags |= VISE_LUAU_UI_WINDOW_NO_MOVE;
        if (read_opt_table_bool(vm, 3, "no_bg"))
            flags |= VISE_LUAU_UI_WINDOW_NO_BG;
        if (read_opt_table_bool(vm, 3, "auto_resize"))
            flags |= VISE_LUAU_UI_WINDOW_AUTO_RESIZE;
        has_bg = read_opt_bg_color(vm, 3, bg);
    }

    const int depth_before_bg = self.color_stack_depth_;
    bool pushed_bg = false;
    if (has_bg && bridge.push_color) {
        if (self.color_stack_depth_ >= color_stack_limit)
            luaL_errorL(vm, "UI color stack overflow");
        bridge.push_color(bridge.ctx, VISE_LUAU_UI_COLOR_WINDOW_BG, bg[0], bg[1], bg[2], bg[3]);
        ++self.color_stack_depth_;
        pushed_bg = true;
    }

    const int depth_after_bg = self.color_stack_depth_;
    const int font_depth_before_window = self.font_stack_depth_;
    const int clip_depth_before_window = self.clip_stack_depth_;
    const int open =
        bridge.begin_window ? bridge.begin_window(bridge.ctx, title, x, y, w, h, flags) : 0;

    int status = LUA_OK;
    if (open != 0) {
        const int saved_floor = self.color_stack_floor_;
        const int saved_font_floor = self.font_stack_floor_;
        const int saved_clip_floor = self.clip_stack_floor_;
        self.color_stack_floor_ = depth_after_bg;
        self.font_stack_floor_ = font_depth_before_window;
        self.clip_stack_floor_ = clip_depth_before_window;
        lua_pushvalue(vm, 2);
        status = lua_pcall(vm, 0, 0, 0);
        self.color_stack_floor_ = saved_floor;
        self.font_stack_floor_ = saved_font_floor;
        self.clip_stack_floor_ = saved_clip_floor;
    }

    if (self.clip_stack_depth_ > clip_depth_before_window) {
        const int leaked_clips = self.clip_stack_depth_ - clip_depth_before_window;
        if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                          sizeof(bridge.pop_clip_rect)) &&
            bridge.pop_clip_rect != nullptr) {
            for (int i = 0; i < leaked_clips; ++i)
                bridge.pop_clip_rect(bridge.ctx);
        }
        self.clip_stack_depth_ = clip_depth_before_window;
    }

    if (self.font_stack_depth_ > font_depth_before_window) {
        const int leaked_fonts = self.font_stack_depth_ - font_depth_before_window;
        if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font),
                          sizeof(bridge.pop_font)) &&
            bridge.pop_font != nullptr) {
            for (int i = 0; i < leaked_fonts; ++i)
                bridge.pop_font(bridge.ctx);
        }
        self.font_stack_depth_ = font_depth_before_window;
    }

    if (self.color_stack_depth_ > depth_after_bg) {
        const int leaked = self.color_stack_depth_ - depth_after_bg;
        if (bridge.pop_color)
            bridge.pop_color(bridge.ctx, leaked);
        self.color_stack_depth_ = depth_after_bg;
    }

    if (bridge.begin_window && bridge.end_window)
        bridge.end_window(bridge.ctx);

    if (pushed_bg && self.color_stack_depth_ > depth_before_bg) {
        if (bridge.pop_color)
            bridge.pop_color(bridge.ctx, 1);
        --self.color_stack_depth_;
    }

    if (status != LUA_OK)
        lua_error(vm);
    return 0;
}

int Script::ui_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "text");
    const char* text = luaL_checkstring(vm, 1);
    if (bridge.text)
        bridge.text(bridge.ctx, text);
    return 0;
}

int Script::ui_button(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "button");
    const char* label = luaL_checkstring(vm, 1);
    const int clicked = bridge.button ? bridge.button(bridge.ctx, label) : 0;
    lua_pushboolean(vm, clicked != 0 ? 1 : 0);
    return 1;
}

int Script::ui_checkbox(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "checkbox");
    const char* label = luaL_checkstring(vm, 1);
    int checked = luaL_checkboolean(vm, 2) != 0 ? 1 : 0;
    const int changed = bridge.checkbox ? bridge.checkbox(bridge.ctx, label, &checked) : 0;
    lua_pushboolean(vm, checked != 0 ? 1 : 0);
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_slider_float(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "slider_float");
    const char* label = luaL_checkstring(vm, 1);
    float value = check_finite_float(vm, 2, "slider_float value must be finite");
    const float min_v = check_finite_float(vm, 3, "slider_float min must be finite");
    const float max_v = check_finite_float(vm, 4, "slider_float max must be finite");
    const int changed =
        bridge.slider_float ? bridge.slider_float(bridge.ctx, label, &value, min_v, max_v) : 0;
    lua_pushnumber(vm, static_cast<double>(value));
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_slider_int(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "slider_int");
    const char* label = luaL_checkstring(vm, 1);
    const double val_d = luaL_checknumber(vm, 2);
    const double min_d = luaL_checknumber(vm, 3);
    const double max_d = luaL_checknumber(vm, 4);
    constexpr double kMinInt = static_cast<double>(std::numeric_limits<int>::min());
    constexpr double kMaxInt = static_cast<double>(std::numeric_limits<int>::max());
    if (!std::isfinite(val_d) || val_d < kMinInt || val_d > kMaxInt)
        luaL_argerror(vm, 2, "slider_int value out of range");
    if (!std::isfinite(min_d) || min_d < kMinInt || min_d > kMaxInt)
        luaL_argerror(vm, 3, "slider_int min out of range");
    if (!std::isfinite(max_d) || max_d < kMinInt || max_d > kMaxInt)
        luaL_argerror(vm, 4, "slider_int max out of range");

    int value = static_cast<int>(val_d);
    const int min_v = static_cast<int>(min_d);
    const int max_v = static_cast<int>(max_d);
    const int changed =
        bridge.slider_int ? bridge.slider_int(bridge.ctx, label, &value, min_v, max_v) : 0;
    lua_pushnumber(vm, static_cast<double>(value));
    lua_pushboolean(vm, changed != 0 ? 1 : 0);
    return 2;
}

int Script::ui_separator(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "separator");
    if (bridge.separator)
        bridge.separator(bridge.ctx);
    return 0;
}

int Script::ui_same_line(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "same_line");
    if (bridge.same_line)
        bridge.same_line(bridge.ctx);
    return 0;
}

int Script::ui_push_color(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_color");
    const uint32_t target = parse_ui_color_target(vm, 1);
    const float r = check_finite_float(vm, 2, "color r must be finite");
    const float g = check_finite_float(vm, 3, "color g must be finite");
    const float b = check_finite_float(vm, 4, "color b must be finite");
    const float a = check_finite_float(vm, 5, "color a must be finite");
    if (self.color_stack_depth_ >= color_stack_limit)
        luaL_errorL(vm, "UI color stack overflow");
    if (bridge.push_color) {
        bridge.push_color(bridge.ctx, target, r, g, b, a);
        ++self.color_stack_depth_;
    }
    return 0;
}

int Script::ui_pop_color(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_color");
    int count = 1;
    if (!lua_isnoneornil(vm, 1)) {
        const double num = luaL_checknumber(vm, 1);
        if (!std::isfinite(num) || std::trunc(num) != num || num < 0.0 ||
            num > static_cast<double>(color_stack_limit)) {
            luaL_argerror(vm, 1, "pop_color count must be a non-negative integer");
        }
        count = static_cast<int>(num);
    }
    const int available = std::max(0, self.color_stack_depth_ - self.color_stack_floor_);
    const int to_pop = std::min(count, available);
    if (to_pop > 0 && bridge.pop_color) {
        bridge.pop_color(bridge.ctx, to_pop);
        self.color_stack_depth_ -= to_pop;
    }
    return 0;
}

int Script::ui_draw_rect(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_rect");
    const float x = check_finite_float(vm, 1, "draw_rect x must be finite");
    const float y = check_finite_float(vm, 2, "draw_rect y must be finite");
    const float w = check_finite_float(vm, 3, "draw_rect w must be finite");
    const float h = check_finite_float(vm, 4, "draw_rect h must be finite");
    const float r = check_finite_float(vm, 5, "draw_rect r must be finite");
    const float g = check_finite_float(vm, 6, "draw_rect g must be finite");
    const float b = check_finite_float(vm, 7, "draw_rect b must be finite");
    const float a = check_finite_float(vm, 8, "draw_rect a must be finite");
    const float rounding = opt_finite_float(vm, 9, 0.0f, "draw_rect rounding must be finite");
    if (bridge.draw_rect)
        bridge.draw_rect(bridge.ctx, x, y, w, h, r, g, b, a, rounding);
    return 0;
}

int Script::ui_draw_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_text");
    const float x = check_finite_float(vm, 1, "draw_text x must be finite");
    const float y = check_finite_float(vm, 2, "draw_text y must be finite");
    const char* text = luaL_checkstring(vm, 3);
    const float r = check_finite_float(vm, 4, "draw_text r must be finite");
    const float g = check_finite_float(vm, 5, "draw_text g must be finite");
    const float b = check_finite_float(vm, 6, "draw_text b must be finite");
    const float a = check_finite_float(vm, 7, "draw_text a must be finite");
    uint32_t font_id = 0u;
    if (!lua_isnoneornil(vm, 8)) {
        const double id = luaL_checknumber(vm, 8);
        if (!std::isfinite(id) || std::trunc(id) != id || id < 0.0 || id > 4294967295.0)
            luaL_argerror(vm, 8, "draw_text font_id must be a non-negative integer");
        font_id = static_cast<uint32_t>(id);
    }
    if (font_id != 0u &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_text_ex),
                      sizeof(bridge.draw_text_ex)) &&
        bridge.draw_text_ex != nullptr) {
        bridge.draw_text_ex(bridge.ctx, x, y, text, r, g, b, a, font_id);
    } else if (bridge.draw_text) {
        bridge.draw_text(bridge.ctx, x, y, text, r, g, b, a);
    }
    return 0;
}

int Script::ui_draw_line(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_line");
    const float x1 = check_finite_float(vm, 1, "draw_line x1 must be finite");
    const float y1 = check_finite_float(vm, 2, "draw_line y1 must be finite");
    const float x2 = check_finite_float(vm, 3, "draw_line x2 must be finite");
    const float y2 = check_finite_float(vm, 4, "draw_line y2 must be finite");
    const float r = check_finite_float(vm, 5, "draw_line r must be finite");
    const float g = check_finite_float(vm, 6, "draw_line g must be finite");
    const float b = check_finite_float(vm, 7, "draw_line b must be finite");
    const float a = check_finite_float(vm, 8, "draw_line a must be finite");
    const float thickness = opt_finite_float(vm, 9, 1.0f, "draw_line thickness must be finite");
    if (bridge.draw_line)
        bridge.draw_line(bridge.ctx, x1, y1, x2, y2, r, g, b, a, thickness);
    return 0;
}

int Script::ui_draw_image(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_image");
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024)
        luaL_errorL(vm, "draw_image path must be 1 to 1024 bytes");
    if (std::memchr(path, '\0', length) != nullptr)
        luaL_errorL(vm, "draw_image path must not contain NUL bytes");
    const float x = check_finite_float(vm, 2, "draw_image x must be finite");
    const float y = check_finite_float(vm, 3, "draw_image y must be finite");
    const float w = check_finite_float(vm, 4, "draw_image w must be finite");
    const float h = check_finite_float(vm, 5, "draw_image h must be finite");
    const float r = check_finite_float(vm, 6, "draw_image r must be finite");
    const float g = check_finite_float(vm, 7, "draw_image g must be finite");
    const float b = check_finite_float(vm, 8, "draw_image b must be finite");
    const float a = check_finite_float(vm, 9, "draw_image a must be finite");
    const bool drawn = (bridge.draw_image != nullptr) &&
        bridge.draw_image(bridge.ctx, path, x, y, w, h, r, g, b, a) != 0;
    lua_pushboolean(vm, drawn ? 1 : 0);
    return 1;
}

void Script::report(lua_State* vm, std::string_view phase)
{
    host_.log(VISE_LOG_ERROR, phase);
    if (allocation_denied_) {
        host_.log(VISE_LOG_ERROR, "Luau VM memory budget exceeded");
    } else if (lua_type(vm, -1) == LUA_TSTRING) {
        std::size_t length = 0;
        const char* text = lua_tolstring(vm, -1, &length);
        host_.log(VISE_LOG_ERROR, std::string_view(text, std::min(length, log_length)));
    }
}

void Script::publish_init_logs() const noexcept
{
    for (std::size_t i = 0; i < init_log_count_; ++i) {
        const auto& line = init_logs_[i];
        host_.log(VISE_LOG_INFO, std::string_view(line.text.data(), line.length));
    }
}

int Script::prepare_thread(lua_State* parent)
{
    auto& handler = *static_cast<Handler*>(lua_touserdata(parent, 1));
    auto* thread = lua_newthread(parent);
    handler.thread_ref = lua_ref(parent, -1);
    handler.thread = thread;
    lua_getref(thread, handler.function);
    return 0;
}

void Script::release_thread(Handler& handler)
{
    if (handler.thread_ref != LUA_NOREF)
        lua_unref(vm_.get(), handler.thread_ref);
    handler.thread_ref = LUA_NOREF;
    handler.thread = nullptr;
    handler.remaining = 0;
}

void Script::step(Handler& handler, double dt)
{
    if (handler.function == LUA_NOREF)
        return;
    if (handler.remaining > dt) {
        handler.remaining -= dt;
        return;
    }
    handler.remaining = 0;

    reset_execution();
    auto* parent = vm_.get();
    const bool starting = handler.thread == nullptr;
    if (starting && lua_cpcall(parent, prepare_thread, &handler) != LUA_OK) {
        report(parent, "Luau tick failed");
        lua_pop(parent, 1);
    } else {
        if (starting)
            lua_pushnumber(handler.thread, dt);

        current_ = &handler;
        const int status = lua_resume(handler.thread, parent, starting ? 1 : 0);
        current_ = nullptr;
        if (status == LUA_YIELD)
            return;
        if (status == LUA_OK) {
            release_thread(handler);
            return;
        }
        report(handler.thread, "Luau tick failed");
        // A failed resume keeps the coroutine's frames, so the trace shows where it failed.
        std::string_view trace = lua_debugtrace(handler.thread);
        while (!trace.empty()) {
            const std::size_t end = std::min(trace.find('\n'), trace.size());
            if (end > 0)
                host_.log(VISE_LOG_ERROR, "  at " + std::string(trace.substr(0, end)));
            trace.remove_prefix(std::min(end + 1, trace.size()));
        }
        if (chunk_.starts_with('@'))
            host_.log(VISE_LOG_ERROR, "on_tick handler stopped; edit and save " +
                                          chunk_.substr(1) + " to reload it");
        else
            host_.log(VISE_LOG_ERROR, "on_tick handler stopped until the script is reloaded");
    }

    release_thread(handler);
    lua_unref(parent, handler.function);
    handler.function = LUA_NOREF;
}

int Script::call_event_trampoline(lua_State* vm)
{
    const auto& ctx = *static_cast<const EventCallContext*>(lua_touserdata(vm, 1));
    lua_getref(vm, ctx.fn_ref);
    push_data_value(vm, *ctx.payload);
    lua_call(vm, 1, 0);
    return 0;
}

void Script::invoke_event_listener(int fn_ref, const vise::luau::DataValue& payload,
                                   bool allow_natives, bool same_script)
{
    if (!vm_ || fn_ref == LUA_NOREF)
        return;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    const unsigned prev_interrupts = interrupts_;
    const bool prev_alloc_denied = allocation_denied_;

    if (!same_script)
        reset_execution();
    in_tick_event_ = allow_natives;

    EventCallContext ctx{fn_ref, &payload};
    const int status = lua_cpcall(vm, call_event_trampoline, &ctx);

    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK)
        report(vm, "Luau event handler failed");
    lua_settop(vm, saved_top);
    if (!same_script) {
        interrupts_ = prev_interrupts;
        allocation_denied_ = prev_alloc_denied;
    }
}

bool Script::invoke_timer_callback(int fn_ref)
{
    if (!vm_ || fn_ref == LUA_NOREF)
        return false;
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    const bool prev_in_tick_event = in_tick_event_;
    reset_execution();
    in_tick_event_ = true;

    lua_getref(vm, fn_ref);
    const int status = lua_pcall(vm, 0, 0, 0);

    in_tick_event_ = prev_in_tick_event;
    if (status != LUA_OK)
        report(vm, "Luau timer failed");
    lua_settop(vm, saved_top);
    return status == LUA_OK;
}

void Script::tick_timers(double elapsed_ms)
{
    if (timers_.empty())
        return;

    struct IterateGuard {
        bool& flag;
        explicit IterateGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~IterateGuard() noexcept { flag = false; }
    };

    IterateGuard guard(iterating_timers_);
    const std::size_t initial_count = timers_.size();
    std::array<uint64_t, max_timers_per_script> due_ids{};
    std::size_t due_count = 0;

    for (std::size_t i = 0; i < initial_count; ++i) {
        auto& timer = timers_[i];
        if (timer.cancelled || timer.fn_ref == LUA_NOREF)
            continue;
        timer.remaining_ms -= elapsed_ms;
        if (timer.remaining_ms <= 0.0 && due_count < due_ids.size())
            due_ids[due_count++] = timer.id;
    }

    for (std::size_t idx = 0; idx < due_count; ++idx) {
        const uint64_t id = due_ids[idx];
        int fn_ref = LUA_NOREF;
        bool repeating = false;
        for (auto& timer : timers_) {
            if (timer.id == id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
                fn_ref = timer.fn_ref;
                repeating = timer.repeating;
                if (repeating) {
                    timer.remaining_ms += timer.interval_ms;
                    if (timer.remaining_ms <= 0.0)
                        timer.remaining_ms = timer.interval_ms;
                } else {
                    timer.fn_ref = LUA_NOREF;
                    timer.cancelled = true;
                }
                break;
            }
        }
        if (fn_ref == LUA_NOREF)
            continue;

        const bool ok = invoke_timer_callback(fn_ref);
        if (!repeating) {
            if (vm_)
                lua_unref(vm_.get(), fn_ref);
        } else if (!ok) {
            for (auto& timer : timers_) {
                if (timer.id == id && !timer.cancelled && timer.fn_ref != LUA_NOREF) {
                    const int ref = timer.fn_ref;
                    timer.fn_ref = LUA_NOREF;
                    timer.cancelled = true;
                    if (vm_)
                        lua_unref(vm_.get(), ref);
                    break;
                }
            }
        }
    }

    compact_timers();
}

int Script::call_unload_trampoline(lua_State* vm)
{
    const auto& ctx = *static_cast<const UnloadCallContext*>(lua_touserdata(vm, 1));
    lua_getref(vm, ctx.fn_ref);
    lua_pushlstring(vm, ctx.reason.data(), ctx.reason.size());
    lua_call(vm, 1, 0);
    return 0;
}

void Script::unload(UnloadReason reason)
{
    // A script that never finished initializing was never running: nothing to clean up.
    if (!vm_ || loading_ || unloading_)
        return;
    unloading_ = true;

    std::string_view reason_name = "shutdown";
    if (reason == UnloadReason::reload)
        reason_name = "reload";
    else if (reason == UnloadReason::removed)
        reason_name = "removed";

    // On a reload in a watched folder the next version has already loaded the storage file
    // into its own copy. A write from here would be overwritten by that copy's next write,
    // so refuse it instead of losing it silently. A file that failed to load stays frozen.
    storage_frozen_ = storage_frozen_ ||
                      (reason == UnloadReason::reload && owned_storage_ &&
                       storage_ == &*owned_storage_ && owned_storage_->disk_backed());

    auto* vm = vm_.get();
    const bool prev_in_tick_event = in_tick_event_;
    in_tick_event_ = reason != UnloadReason::shutdown;
    tick_log_count_ = 0;

    // Newest first, like deferred cleanup: later registrations may depend on earlier ones.
    for (std::size_t i = unload_handler_count_; i-- > 0;) {
        const int fn_ref = std::exchange(unload_handlers_[i], LUA_NOREF);
        if (fn_ref == LUA_NOREF)
            continue;
        reset_execution();
        const int saved_top = lua_gettop(vm);
        UnloadCallContext ctx{fn_ref, reason_name};
        if (lua_cpcall(vm, call_unload_trampoline, &ctx) != LUA_OK)
            report(vm, "Luau unload failed");
        lua_settop(vm, saved_top);
        lua_unref(vm, fn_ref);
    }
    unload_handler_count_ = 0;
    release_texture_sets();

    // The cleanup is done, but the VM lives until every script leaving in this pass has
    // unloaded. Stop listening now, so an event a later script emits from its own handler
    // cannot restart work here that nothing would clean up.
    if (event_bus_)
        event_bus_->unsubscribe_owner(this);

    in_tick_event_ = prev_in_tick_event;
    storage_frozen_ = false;
    release_owned_canvases();
    stop_script_audio();
}

void Script::tick(double dt)
{
    tick_log_count_ = 0;
    for (std::size_t vk = 0; vk < input_watched_.size(); ++vk) {
        if (input_watched_[vk] != 0u) {
            input_prev_[vk] = input_curr_[vk];
            input_curr_[vk] =
                vise::luau::is_virtual_key_down_foreground(static_cast<int>(vk)) ? 1u : 0u;
        }
    }
    if (pad_watched_) {
        pad_prev_ = pad_curr_;
        pad_curr_ = vise::luau::current_pad_state().buttons;
    }
    const double elapsed = std::isfinite(dt) && dt > 0 ? dt : 0;
    tick_timers(elapsed * 1000.0);
    pump_gameui_settings();
    for (std::size_t i = 0; i < handler_count_; ++i)
        step(handlers_[i], elapsed);
}

void Script::pump_gameui_settings()
{
    if (gameui_setting_rows_.empty())
        return;
    auto* vm = vm_.get();
    const auto* bridge = gameui_bridge(vm);
    if (!bridge || !bridge->settings_row_poll)
        return;
    for (auto& entry : gameui_setting_rows_) {
        int32_t value = 0;
        int32_t changed = 0;
        if (bridge->settings_row_poll(bridge->ctx, entry.id, &value, &changed) != VISE_OK)
            continue;
        if (!changed || entry.callback == LUA_NOREF)
            continue;
        const int saved_top = lua_gettop(vm);
        lua_getref(vm, entry.callback);
        lua_pushinteger(vm, value);
        if (lua_pcall(vm, 1, 0, 0) != LUA_OK) {
            report(vm, "settings row callback failed");
            lua_unref(vm, entry.callback);
            entry.callback = LUA_NOREF;
        }
        lua_settop(vm, saved_top);
    }
}

void Script::release_owned_canvases() noexcept
{
    if (owned_canvases_.empty())
        return;
    const vise_luau_ui_bridge_v1* bridge = bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, destroy_canvas),
                      sizeof(bridge->destroy_canvas)) &&
        bridge->destroy_canvas != nullptr) {
        for (uint32_t id : owned_canvases_)
            bridge->destroy_canvas(bridge->ctx, id);
    }
    owned_canvases_.clear();
}

void Script::run_ui_handler(int& handler_ref, const vise_luau_ui_bridge_v1& bridge)
{
    if (handler_ref == LUA_NOREF)
        return;

    reset_execution();
    auto* vm = vm_.get();
    const int saved_top = lua_gettop(vm);
    ui_bridge_active_ = &bridge;
    color_stack_depth_ = 0;
    color_stack_floor_ = 0;
    font_stack_depth_ = 0;
    font_stack_floor_ = 0;
    clip_stack_depth_ = 0;
    clip_stack_floor_ = 0;

    lua_getref(vm, handler_ref);
    const int status = lua_pcall(vm, 0, 0, 0);

    if (color_stack_depth_ > 0 && bridge.pop_color)
        bridge.pop_color(bridge.ctx, color_stack_depth_);
    color_stack_depth_ = 0;
    color_stack_floor_ = 0;
    if (font_stack_depth_ > 0 &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font), sizeof(bridge.pop_font)) &&
        bridge.pop_font != nullptr) {
        for (int i = 0; i < font_stack_depth_; ++i)
            bridge.pop_font(bridge.ctx);
    }
    font_stack_depth_ = 0;
    font_stack_floor_ = 0;
    if (clip_stack_depth_ > 0 &&
        ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                      sizeof(bridge.pop_clip_rect)) &&
        bridge.pop_clip_rect != nullptr) {
        for (int i = 0; i < clip_stack_depth_; ++i)
            bridge.pop_clip_rect(bridge.ctx);
    }
    clip_stack_depth_ = 0;
    clip_stack_floor_ = 0;
    ui_bridge_active_ = nullptr;

    if (status != LUA_OK) {
        report(vm, "Luau UI failed");
        lua_unref(vm, handler_ref);
        handler_ref = LUA_NOREF;
    }
    lua_settop(vm, saved_top);
}

void Script::dispatch_ui(bool overlay_open, const vise_luau_ui_bridge_v1& bridge)
{
    ui_log_count_ = 0;
    if (overlay_open) {
        for (std::size_t i = 0; i < menu_handler_count_; ++i)
            run_ui_handler(menu_handlers_[i], bridge);
    }
    for (std::size_t i = 0; i < hud_handler_count_; ++i)
        run_ui_handler(hud_handlers_[i], bridge);
}

struct Runtime {
    struct StatsSnapshot {
        double uptime_ms = 0.0;
        uint64_t ticks = 0;
        std::size_t scripts_loaded = 0;
        std::size_t active_listeners = 0;
        std::size_t active_timers = 0;
        std::size_t storage_keys = 0;
        double last_tick_us = 0.0;
        double max_tick_us = 0.0;
    };

    explicit Runtime(const vise_host_api_v1* api) : host(api) {}

    static void VISE_CALL tick(void* userdata, double dt) noexcept;

    StatsSnapshot snapshot_stats(const Script* caller) const noexcept
    {
        StatsSnapshot out{};
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(now - start_time).count();
        out.uptime_ms = (std::isfinite(elapsed_ms) && elapsed_ms > 0.0) ? elapsed_ms : 0.0;
        out.ticks = ticks;

        if (active) {
            ++out.scripts_loaded;
            out.active_timers += active->active_timer_count();
        }
        for (const auto& entry : watched) {
            if (entry.second.active) {
                ++out.scripts_loaded;
                out.active_timers += entry.second.active->active_timer_count();
            }
        }

        out.active_listeners = event_bus.active_listener_count();

        if (!directory) {
            out.storage_keys = queued_storage.size();
        } else {
            const std::filesystem::path* caller_path =
                (caller && caller->is_loading()) ? caller->storage_path() : nullptr;
            bool caller_accounted = false;
            for (const auto& entry : watched) {
                if (!entry.second.active)
                    continue;
                const std::filesystem::path* entry_path = entry.second.active->storage_path();
                if (caller_path && !caller_path->empty() && entry_path &&
                    *caller_path == *entry_path) {
                    out.storage_keys += caller->storage_key_count();
                    caller_accounted = true;
                } else {
                    out.storage_keys += entry.second.active->storage_key_count();
                }
            }
            if (caller && caller->is_loading() && !caller_accounted)
                out.storage_keys += caller->storage_key_count();
        }

        out.last_tick_us = last_tick_us;
        out.max_tick_us = max_tick_us;
        return out;
    }

    void tick_locked(double dt) noexcept
    {
        const auto tick_start = std::chrono::steady_clock::now();
        ++ticks;
        try {
            if (directory) {
                poll_directory(dt);
            } else if (pending) {
                auto source = std::move(*pending);
                pending.reset();
                replace(active, source, "=offline Luau", &queued_storage, std::nullopt, false);
            }
        } catch (const std::bad_alloc&) {
            host.log(VISE_LOG_ERROR, "Luau reload rejected: allocation failed");
        } catch (const std::filesystem::filesystem_error&) {
            host.log(VISE_LOG_ERROR, "Luau directory scan failed");
        }
        if (active)
            active->tick(dt);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->tick(dt);
        }
        const auto tick_end = std::chrono::steady_clock::now();
        const double elapsed_us =
            std::chrono::duration<double, std::micro>(tick_end - tick_start).count();
        if (std::isfinite(elapsed_us) && elapsed_us >= 0.0) {
            last_tick_us = elapsed_us;
            if (elapsed_us > max_tick_us)
                max_tick_us = elapsed_us;
        }
    }

    void dispatch_ui_locked(bool overlay_open) noexcept
    {
        if (!ui_bridge)
            return;
        const vise_luau_ui_bridge_v1 bridge = *ui_bridge;
        if (active)
            active->dispatch_ui(overlay_open, bridge);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->dispatch_ui(overlay_open, bridge);
        }
    }

    bool replace(std::unique_ptr<Script>& script, const std::string& source, const char* chunk,
                 vise::luau::ScriptStorage* shared_storage,
                 std::optional<std::filesystem::path> owned_storage_path,
                 bool storage_path_rejected)
    {
        auto candidate = std::make_unique<Script>(
            host, this, &ui_bridge, &event_bus, shared_storage, std::move(owned_storage_path),
            storage_path_rejected, limits.max_storage_bytes, directory.has_value());
        if (!candidate->load(source, chunk))
            return false;

        // The candidate initialized, so the running version is going away: let it clean up
        // while its VM, timers and event subscriptions are still intact.
        if (script)
            script->unload(Script::UnloadReason::reload);

        // Destroy the prior VM first so its event subscriptions are unregistered
        // before activating the replacement and flushing queued init events.
        script.reset();
        script = std::move(candidate);
        script->activate();
        script->publish_init_logs();
        return true;
    }

    void poll_directory(double dt)
    {
        const bool was_unavailable = directory->unavailable();
        const auto* sources = directory->poll(dt);
        if (!was_unavailable && directory->unavailable())
            report_directory_unavailable();
        if (!sources)
            return;

        // A file over the source limit is not in `sources`. Treat it like an edit that fails
        // to load: the version that is running keeps running. The exception is a folder at
        // its max_scripts limit, where the kept versions give their slots to loadable files.
        const auto& oversized = directory->oversized();
        std::size_t kept_count = 0;
        for (const auto& entry : watched) {
            if (entry.second.active && oversized.contains(entry.first))
                ++kept_count;
        }
        const bool keep_oversized = sources->size() + kept_count <= directory->max_scripts();
        report_oversized(oversized, keep_oversized);

        for (auto& entry : watched) {
            if (!entry.second.active || sources->contains(entry.first))
                continue;
            if (keep_oversized && oversized.contains(entry.first))
                continue;
            entry.second.active->unload(Script::UnloadReason::removed);
        }
        std::erase_if(watched, [&](const auto& entry) {
            if (sources->contains(entry.first))
                return false;
            return !(keep_oversized && entry.second.active && oversized.contains(entry.first));
        });
        for (const auto& [name, source] : *sources) {
            auto& entry = watched[name];
            if (entry.loaded_source == source) {
                entry.rejected_source.reset();
                continue;
            }
            if (entry.rejected_source == source)
                continue;

            std::string candidate_source = source;
            const std::string chunk = "@" + std::string(name.begin(), name.end());
            const auto stem_u8 = std::filesystem::path(name).stem().u8string();
            const std::string stem(stem_u8.begin(), stem_u8.end());
            auto storage_path = vise::luau::resolve_storage_path(directory->directory(), stem);
            const bool rejected = !storage_path.has_value();
            if (replace(entry.active, source, chunk.c_str(), nullptr, std::move(storage_path),
                        rejected)) {
                entry.loaded_source = std::move(candidate_source);
                entry.rejected_source.reset();
            } else {
                entry.rejected_source = std::move(candidate_source);
            }
        }
        directory->accept();
    }

    // Scripts that are running keep running; new files and edits wait until the folder is usable.
    void report_directory_unavailable()
    {
        using Unavailable = vise::luau::DirectoryWatch::Unavailable;
        std::string line;
        switch (directory->unavailable_reason()) {
        case Unavailable::too_many_scripts:
            line = "Luau scripts folder has " + std::to_string(directory->scripts_found()) +
                   " .luau scripts, over max_scripts = " +
                   std::to_string(directory->max_scripts()) +
                   ", so new scripts and edits are not loaded; raise max_scripts under [luau] "
                   "in vise.ini (up to " + std::to_string(vise::luau::upper_max_scripts) +
                   ") or run 'vise-manage scripts disable <name> --target <game folder>'";
            break;
        case Unavailable::too_many_entries:
            line = "Luau scripts folder has more than " +
                   std::to_string(directory->entry_limit()) +
                   " entries, so new scripts and edits are not loaded; move files that are not "
                   "scripts out of it or raise max_scripts under [luau] in vise.ini (the folder "
                   "may hold 4 entries per script)";
            break;
        default:
            line = "Luau scripts folder is missing or unreadable, so new scripts and edits are "
                   "not loaded";
            break;
        }
        host.log(VISE_LOG_WARN, line);
    }

    // Says once per file why a script over the source limit is not (re)loaded, and once
    // more if the version kept for it has to be retired.
    void report_oversized(const vise::luau::DirectoryWatch::Names& oversized, bool keep_oversized)
    {
        std::erase_if(oversized_reported, [&oversized](const auto& entry) {
            return !oversized.contains(entry.first);
        });
        for (const auto& name : oversized) {
            const auto running = watched.find(name);
            const bool has_version = running != watched.end() && running->second.active;
            const bool kept = has_version && keep_oversized;
            const auto reported = oversized_reported.find(name);
            const bool first_report = reported == oversized_reported.end();
            if (!first_report && !(reported->second && !kept))
                continue;

            std::string line = "Luau script ";
            if (first_report && !has_version)
                line += "not loaded: ";
            else if (kept)
                line += "not reloaded: ";
            else
                line += "unloaded: ";
            line.append(name.begin(), name.end());
            line += " is over the " + std::to_string(directory->max_source_bytes()) +
                    "-byte source limit";
            if (kept)
                line += "; its last working version keeps running";
            else if (has_version)
                line += " and the folder is at its max_scripts limit";
            line += " (raise max_source_bytes in vise.ini or move code into require() modules)";
            host.log(VISE_LOG_WARN, line);
            oversized_reported.insert_or_assign(name, kept);
        }
    }

    void release_all_owned_canvases() noexcept
    {
        if (active)
            active->release_owned_canvases();
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->release_owned_canvases();
        }
    }

    void unload_all(Script::UnloadReason reason) noexcept
    {
        if (active)
            active->unload(reason);
        for (auto& entry : watched) {
            if (entry.second.active)
                entry.second.active->unload(reason);
        }
    }

    struct WatchedScript {
        std::optional<std::string> loaded_source;
        std::optional<std::string> rejected_source;
        std::unique_ptr<Script> active;
    };

    vise::Host host;
    vise_handle_t tick_handle{};
    bool shutting_down = false;
    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
    uint64_t ticks = 0;
    double last_tick_us = 0.0;
    double max_tick_us = 0.0;
    std::optional<vise_luau_ui_bridge_v1> ui_bridge;
    std::atomic<const vise_gameui_api_v1*> gameui{nullptr};
    // How many scripts use each game texture set VISE holds: the hold goes
    // back to the game only when the last of them releases it.
    mutable std::mutex texture_set_users_mutex;
    mutable std::map<uint64_t, uint32_t> texture_set_users;
    EventBus event_bus;
    vise::luau::ScriptStorage queued_storage;
    std::optional<std::string> pending;
    std::unique_ptr<Script> active;
    std::optional<vise::luau::DirectoryWatch> directory;
    vise::luau::LuauLimits limits;
    std::map<std::u8string, WatchedScript> watched;
    // Oversized files already reported; the value is whether a running version was kept.
    std::map<std::u8string, bool> oversized_reported;
};

bool is_relative_asset_subpath(std::string_view path, std::filesystem::path& out_rel)
{
    if (path.empty() || path.size() > 1024u || path.find('\0') != std::string_view::npos)
        return false;
    if (path.size() >= 2u &&
        std::isalpha(static_cast<unsigned char>(path[0])) != 0 &&
        path[1] == ':') {
        return false;
    }
    if (path.size() >= 2u &&
        ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'))) {
        return false;
    }
    out_rel = utf8_path(path);
    return !out_rel.empty() && !out_rel.is_absolute() &&
           !out_rel.has_root_name() && !out_rel.has_root_directory();
}

bool script_font_file_ok(const Runtime* runtime, std::string_view path)
{
    if (runtime == nullptr || !runtime->directory.has_value())
        return false;
    std::filesystem::path rel_input;
    if (!is_relative_asset_subpath(path, rel_input))
        return false;
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(runtime->directory->directory(), ec);
    if (ec || root.empty())
        return false;
    const std::filesystem::path target =
        std::filesystem::weakly_canonical(root / rel_input, ec);
    if (ec || target == root)
        return false;
    const std::filesystem::path rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty() || rel == "." || rel.is_absolute())
        return false;
    for (const auto& part : rel) {
        if (part == "..")
            return false;
    }
    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".ttf" && ext != ".otf")
        return false;
    if (!std::filesystem::is_regular_file(target, ec) || ec)
        return false;
    const auto file_size = std::filesystem::file_size(target, ec);
    return !ec && file_size > 0u && file_size <= 32ull * 1024ull * 1024ull;
}

int Script::ui_load_font(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024 || std::memchr(path, '\0', length) != nullptr) {
        lua_pushnil(vm);
        return 1;
    }
    const double size_px = luaL_checknumber(vm, 2);
    if (!std::isfinite(size_px) || size_px < 6.0 || size_px > 128.0) {
        lua_pushnil(vm);
        return 1;
    }
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, load_font),
                       sizeof(bridge->load_font)) ||
        bridge->load_font == nullptr ||
        !script_font_file_ok(self.runtime_, std::string_view(path, length))) {
        lua_pushnil(vm);
        return 1;
    }
    const uint32_t handle = bridge->load_font(bridge->ctx, path, static_cast<float>(size_px));
    if (handle == 0u)
        lua_pushnil(vm);
    else
        lua_pushnumber(vm, static_cast<double>(handle));
    return 1;
}

int Script::ui_push_font(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_font");
    const double id = luaL_checknumber(vm, 1);
    if (!std::isfinite(id) || std::trunc(id) != id || id < 1.0 || id > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    if (self.font_stack_depth_ >= font_stack_limit ||
        !ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, push_font),
                       sizeof(bridge.push_font)) ||
        bridge.push_font == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const int pushed = bridge.push_font(bridge.ctx, static_cast<uint32_t>(id));
    if (pushed == 0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    ++self.font_stack_depth_;
    lua_pushboolean(vm, 1);
    return 1;
}

int Script::ui_pop_font(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_font");
    if (self.font_stack_depth_ <= self.font_stack_floor_)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_font), sizeof(bridge.pop_font)) &&
        bridge.pop_font != nullptr)
        bridge.pop_font(bridge.ctx);
    --self.font_stack_depth_;
    return 0;
}

int Script::ui_measure_text(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "measure_text");
    const char* text = luaL_checkstring(vm, 1);
    uint32_t font_id = 0u;
    if (!lua_isnoneornil(vm, 2)) {
        const double id = luaL_checknumber(vm, 2);
        if (!std::isfinite(id) || std::trunc(id) != id || id < 0.0 || id > 4294967295.0)
            luaL_argerror(vm, 2, "measure_text font_id must be a non-negative integer");
        font_id = static_cast<uint32_t>(id);
    }
    float width = 0.0f;
    float height = 0.0f;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, measure_text),
                      sizeof(bridge.measure_text)) &&
        bridge.measure_text != nullptr) {
        bridge.measure_text(bridge.ctx, text, font_id, &width, &height);
    }
    lua_pushnumber(vm, static_cast<double>(width));
    lua_pushnumber(vm, static_cast<double>(height));
    return 2;
}

int Script::ui_canvas_create(lua_State* vm)
{
    auto& self = script(vm);
    const double w_num = luaL_checknumber(vm, 1);
    const double h_num = luaL_checknumber(vm, 2);
    if (!std::isfinite(w_num) || std::trunc(w_num) != w_num || w_num < 1.0 || w_num > 4294967295.0)
        luaL_argerror(vm, 1, "canvas width must be a positive integer");
    if (!std::isfinite(h_num) || std::trunc(h_num) != h_num || h_num < 1.0 || h_num > 4294967295.0)
        luaL_argerror(vm, 2, "canvas height must be a positive integer");

    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, create_canvas),
                       sizeof(bridge->create_canvas)) ||
        bridge->create_canvas == nullptr) {
        lua_pushnil(vm);
        return 1;
    }

    const uint32_t handle = bridge->create_canvas(
        bridge->ctx, static_cast<uint32_t>(w_num), static_cast<uint32_t>(h_num));
    if (handle == 0u) {
        lua_pushnil(vm);
        return 1;
    }
    self.owned_canvases_.push_back(handle);
    lua_pushnumber(vm, static_cast<double>(handle));
    return 1;
}

int Script::ui_canvas_update(lua_State* vm)
{
    auto& self = script(vm);
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);

    std::size_t byte_len = 0u;
    const void* pixels = luaL_checkbuffer(vm, 2, &byte_len);
    uint32_t stride = 0u;
    if (!lua_isnoneornil(vm, 3)) {
        const double stride_num = luaL_checknumber(vm, 3);
        if (!std::isfinite(stride_num) || std::trunc(stride_num) != stride_num ||
            stride_num < 0.0 || stride_num > 4294967295.0) {
            luaL_argerror(vm, 3, "canvas stride must be a non-negative integer");
        }
        stride = static_cast<uint32_t>(stride_num);
    }

    const bool owned = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id) !=
                       self.owned_canvases_.end();
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (!owned || pixels == nullptr || byte_len == 0u || bridge == nullptr ||
        !ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, update_canvas),
                       sizeof(bridge->update_canvas)) ||
        bridge->update_canvas == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }

    const int ok = bridge->update_canvas(
        bridge->ctx, id, static_cast<const uint8_t*>(pixels), byte_len, stride);
    lua_pushboolean(vm, ok != 0 ? 1 : 0);
    return 1;
}

int Script::ui_canvas_draw(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "canvas_draw");
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);
    const float x = check_finite_float(vm, 2, "canvas_draw x must be finite");
    const float y = check_finite_float(vm, 3, "canvas_draw y must be finite");
    const float w = check_finite_float(vm, 4, "canvas_draw w must be finite");
    const float h = check_finite_float(vm, 5, "canvas_draw h must be finite");
    const float r = opt_finite_float(vm, 6, 1.0f, "canvas_draw r must be finite");
    const float g = opt_finite_float(vm, 7, 1.0f, "canvas_draw g must be finite");
    const float b = opt_finite_float(vm, 8, 1.0f, "canvas_draw b must be finite");
    const float a = opt_finite_float(vm, 9, 1.0f, "canvas_draw a must be finite");

    const bool owned = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id) !=
                       self.owned_canvases_.end();
    if (!owned || w <= 0.0f || h <= 0.0f ||
        !ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_canvas),
                       sizeof(bridge.draw_canvas)) ||
        bridge.draw_canvas == nullptr) {
        lua_pushboolean(vm, 0);
        return 1;
    }

    const int drawn = bridge.draw_canvas(bridge.ctx, id, x, y, w, h, r, g, b, a);
    lua_pushboolean(vm, drawn != 0 ? 1 : 0);
    return 1;
}

int Script::ui_canvas_destroy(lua_State* vm)
{
    auto& self = script(vm);
    const double id_num = luaL_checknumber(vm, 1);
    if (!std::isfinite(id_num) || std::trunc(id_num) != id_num || id_num < 1.0 ||
        id_num > 4294967295.0) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const auto id = static_cast<uint32_t>(id_num);
    const auto it = std::find(self.owned_canvases_.begin(), self.owned_canvases_.end(), id);
    if (it == self.owned_canvases_.end()) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    self.owned_canvases_.erase(it);

    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, destroy_canvas),
                      sizeof(bridge->destroy_canvas)) &&
        bridge->destroy_canvas != nullptr) {
        bridge->destroy_canvas(bridge->ctx, id);
    }
    lua_pushboolean(vm, 1);
    return 1;
}

int Script::ui_viewport_size(lua_State* vm)
{
    const auto& self = script(vm);
    float width = 0.0f;
    float height = 0.0f;
    const vise_luau_ui_bridge_v1* bridge = self.bound_ui_bridge();
    if (bridge != nullptr &&
        ui_bridge_has(*bridge, offsetof(vise_luau_ui_bridge_v1, get_viewport_size),
                      sizeof(bridge->get_viewport_size)) &&
        bridge->get_viewport_size != nullptr) {
        bridge->get_viewport_size(bridge->ctx, &width, &height);
    }
    lua_pushnumber(vm, static_cast<double>(width));
    lua_pushnumber(vm, static_cast<double>(height));
    return 2;
}

int Script::ui_push_clip_rect(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "push_clip_rect");
    const float x = check_finite_float(vm, 1, "push_clip_rect x must be finite");
    const float y = check_finite_float(vm, 2, "push_clip_rect y must be finite");
    const float w = check_finite_float(vm, 3, "push_clip_rect w must be finite");
    const float h = check_finite_float(vm, 4, "push_clip_rect h must be finite");
    if (w < 0.0f)
        luaL_argerror(vm, 3, "push_clip_rect w must be non-negative");
    if (h < 0.0f)
        luaL_argerror(vm, 4, "push_clip_rect h must be non-negative");
    if (self.clip_stack_depth_ >= clip_stack_limit)
        luaL_errorL(vm, "UI clip stack overflow");
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, push_clip_rect),
                      sizeof(bridge.push_clip_rect)) &&
        bridge.push_clip_rect != nullptr) {
        bridge.push_clip_rect(bridge.ctx, x, y, w, h);
        ++self.clip_stack_depth_;
    }
    return 0;
}

int Script::ui_pop_clip_rect(lua_State* vm)
{
    auto& self = script(vm);
    const auto& bridge = self.require_ui_bridge(vm, "pop_clip_rect");
    if (self.clip_stack_depth_ <= self.clip_stack_floor_)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, pop_clip_rect),
                      sizeof(bridge.pop_clip_rect)) &&
        bridge.pop_clip_rect != nullptr) {
        bridge.pop_clip_rect(bridge.ctx);
    }
    --self.clip_stack_depth_;
    return 0;
}

int Script::ui_draw_rect_outline(lua_State* vm)
{
    const auto& bridge = script(vm).require_ui_bridge(vm, "draw_rect_outline");
    const float x = check_finite_float(vm, 1, "draw_rect_outline x must be finite");
    const float y = check_finite_float(vm, 2, "draw_rect_outline y must be finite");
    const float w = check_finite_float(vm, 3, "draw_rect_outline w must be finite");
    const float h = check_finite_float(vm, 4, "draw_rect_outline h must be finite");
    const float r = check_finite_float(vm, 5, "draw_rect_outline r must be finite");
    const float g = check_finite_float(vm, 6, "draw_rect_outline g must be finite");
    const float b = check_finite_float(vm, 7, "draw_rect_outline b must be finite");
    const float a = check_finite_float(vm, 8, "draw_rect_outline a must be finite");
    const float rounding =
        opt_finite_float(vm, 9, 0.0f, "draw_rect_outline rounding must be finite");
    const float thickness =
        opt_finite_float(vm, 10, 1.0f, "draw_rect_outline thickness must be finite");
    if (w <= 0.0f || h <= 0.0f)
        return 0;
    if (ui_bridge_has(bridge, offsetof(vise_luau_ui_bridge_v1, draw_rect_outline),
                      sizeof(bridge.draw_rect_outline)) &&
        bridge.draw_rect_outline != nullptr) {
        bridge.draw_rect_outline(bridge.ctx, x, y, w, h, r, g, b, a, rounding, thickness);
    }
    return 0;
}

int Script::audio_play(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t length = 0;
    const char* path = luaL_checklstring(vm, 1, &length);
    if (length == 0 || length > 1024)
        luaL_errorL(vm, "audio.play path must be 1 to 1024 bytes");
    if (std::memchr(path, '\0', length) != nullptr)
        luaL_errorL(vm, "audio.play path must not contain NUL bytes");
    if (!self.runtime_ || !self.runtime_->directory.has_value()) {
        lua_pushboolean(vm, 0);
        return 1;
    }

    std::filesystem::path rel_input;
    if (!is_relative_asset_subpath(std::string_view(path, length), rel_input)) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(self.runtime_->directory->directory(), ec);
    if (ec || root.empty()) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const std::filesystem::path target =
        std::filesystem::weakly_canonical(root / rel_input, ec);
    if (ec || target == root) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    const std::filesystem::path rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty() || rel == "." || rel.is_absolute()) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    for (const auto& part : rel) {
        if (part == "..") {
            lua_pushboolean(vm, 0);
            return 1;
        }
    }
    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool is_opus = ext == ".opus";
    if ((ext != ".wav" && !is_opus) || !std::filesystem::is_regular_file(target, ec) || ec) {
        lua_pushboolean(vm, 0);
        return 1;
    }

#if defined(_WIN32)
    const PlaySoundWFn play = play_sound_w();
    BOOL played = FALSE;
    if (play != nullptr) {
        // A .wav goes to WinMM as a file. An .opus file is decoded first and played from memory.
        played = is_opus ? (play_opus_file(play, target) ? TRUE : FALSE)
                         : play(target.c_str(), nullptr, kSndFilename | kSndAsync | kSndNoDefault);
    }
    lua_pushboolean(vm, played ? 1 : 0);
#else
    lua_pushboolean(vm, 0);
#endif
    return 1;
}

int Script::require_module(lua_State* vm)
{
    auto& self = script(vm);
    std::size_t name_len = 0;
    const char* name_ptr = luaL_checklstring(vm, 1, &name_len);
    const std::string_view name_view(name_ptr, name_len);

    if (!self.runtime_ || !self.runtime_->directory.has_value())
        luaL_errorL(vm, "require() is unavailable without a watched scripts directory");

    const std::string module_key(name_view);
    if (const auto it = self.module_cache_.find(module_key); it != self.module_cache_.end()) {
        lua_getref(vm, it->second);
        return 1;
    }

    const auto resolved =
        vise::luau::resolve_module_path(self.runtime_->directory->directory(), name_view);
    if (!resolved)
        luaL_errorL(vm, "require() rejected invalid or missing module");

    for (const auto& loading_name : self.module_loading_stack_) {
        if (loading_name == module_key)
            luaL_errorL(vm, "circular require detected: %s", module_key.c_str());
    }
    if (self.module_loading_stack_.size() >= vise::luau::max_require_depth)
        luaL_errorL(vm, "require() nesting depth limit exceeded");

    const std::size_t max_bytes = self.runtime_->limits.max_source_bytes;
    std::string source;
    try {
        std::ifstream file(*resolved, std::ios::binary);
        if (!file.is_open())
            luaL_errorL(vm, "require() could not open module");
        std::vector<char> buffer(max_bytes + 1u);
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (file.bad())
            luaL_errorL(vm, "require() failed to read module");
        if (!file.eof() || file.gcount() > static_cast<std::streamsize>(max_bytes))
            luaL_errorL(vm, "require() module exceeds source size limit");
        source.assign(buffer.data(), static_cast<std::size_t>(file.gcount()));
    } catch (const std::bad_alloc&) {
        luaL_errorL(vm, "require() out of memory");
    }

    std::size_t bytecode_len = 0;
    const std::unique_ptr<char, FreeDeleter> bytecode(
        luau_compile(source.data(), source.size(), nullptr, &bytecode_len));
    if (!bytecode)
        luaL_errorL(vm, "require() failed to compile module");

    const std::string chunk_name = "@lib/" + module_key + ".luau";
    if (luau_load(vm, chunk_name.c_str(), bytecode.get(), bytecode_len, 0) != LUA_OK)
        lua_error(vm);

    self.module_loading_stack_.push_back(module_key);
    const int status = lua_pcall(vm, 0, 1, 0);
    self.module_loading_stack_.pop_back();

    if (status != LUA_OK)
        lua_error(vm);

    const int ref = lua_ref(vm, -1);
    self.module_cache_.insert_or_assign(module_key, ref);
    return 1;
}

int Script::stats(lua_State* vm)
{
    const auto& self = script(vm);
    Runtime::StatsSnapshot snap{};
    if (self.runtime_)
        snap = self.runtime_->snapshot_stats(&self);

    lua_createtable(vm, 0, 8);
    lua_pushnumber(vm, snap.uptime_ms);
    lua_setfield(vm, -2, "uptime_ms");
    lua_pushnumber(vm, static_cast<double>(snap.ticks));
    lua_setfield(vm, -2, "ticks");
    lua_pushnumber(vm, static_cast<double>(snap.scripts_loaded));
    lua_setfield(vm, -2, "scripts_loaded");
    lua_pushnumber(vm, static_cast<double>(snap.active_listeners));
    lua_setfield(vm, -2, "active_listeners");
    lua_pushnumber(vm, static_cast<double>(snap.active_timers));
    lua_setfield(vm, -2, "active_timers");
    lua_pushnumber(vm, static_cast<double>(snap.storage_keys));
    lua_setfield(vm, -2, "storage_keys");
    lua_pushnumber(vm, snap.last_tick_us);
    lua_setfield(vm, -2, "last_tick_us");
    lua_pushnumber(vm, snap.max_tick_us);
    lua_setfield(vm, -2, "max_tick_us");
    return 1;
}

// ---------------------------------------------------------------------------
// vise.gameui: thin wrappers over the native Game UI table (vise/game_ui.hpp).
// Success returns the id (or true); a refusal returns false and the status
// name. Every surface exists; unimplemented ones answer "not_supported".
// ---------------------------------------------------------------------------

bool gameui_bridge_has(const vise_gameui_api_v1& bridge, std::size_t offset, std::size_t width)
{
    return static_cast<std::size_t>(bridge.size) >= offset + width;
}

const vise_gameui_api_v1* Script::gameui_bridge(lua_State* vm)
{
    const auto& self = script(vm);
    const auto* runtime = self.owner_runtime();
    const auto* bridge =
        runtime ? runtime->gameui.load(std::memory_order_acquire) : nullptr;
    if (!bridge || bridge->size < offsetof(vise_gameui_api_v1, game_atlas) ||
        bridge->version != VISE_GAMEUI_API_VERSION || !bridge->ctx)
        return nullptr;
    return bridge;
}

int push_gameui_status(lua_State* vm, vise_status_t status)
{
    lua_pushboolean(vm, 0);
    lua_pushstring(vm, vise_status_name(status));
    return 2;
}

int push_gameui_unavailable(lua_State* vm)
{
    lua_pushboolean(vm, 0);
    lua_pushliteral(vm, "game ui bridge unavailable");
    return 2;
}

int push_gameui_id(lua_State* vm, vise_status_t status, uint32_t id)
{
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(id));
    return 1;
}

int push_gameui_ok(lua_State* vm, vise_status_t status)
{
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushboolean(vm, 1);
    return 1;
}

bool read_gameui_kind(lua_State* vm, int index, int32_t& out)
{
    if (lua_type(vm, index) == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, index);
        if (value < 0.0 || value > static_cast<double>(VISE_GAMEUI_NOTICE_CHOICE) ||
            value != static_cast<double>(static_cast<int32_t>(value)))
            return false;
        out = static_cast<int32_t>(value);
        return true;
    }
    const char* name = luaL_checkstring(vm, index);
    struct Kind {
        const char* name;
        int32_t value;
    };
    static constexpr Kind kinds[] = {
        {"tip", VISE_GAMEUI_NOTICE_TIP},       {"toast", VISE_GAMEUI_NOTICE_TOAST},
        {"banner", VISE_GAMEUI_NOTICE_BANNER}, {"big", VISE_GAMEUI_NOTICE_BIG},
        {"card", VISE_GAMEUI_NOTICE_CARD},     {"choice", VISE_GAMEUI_NOTICE_CHOICE},
    };
    for (const auto& kind : kinds) {
        if (std::strcmp(name, kind.name) == 0) {
            out = kind.value;
            return true;
        }
    }
    return false;
}

bool read_gameui_u64(lua_State* vm, int index, uint64_t& out)
{
    out = 0u;
    if (lua_isnoneornil(vm, index))
        return true;
    if (lua_type(vm, index) == LUA_TSTRING) {
        // The whole string, decimal or 0x hex: no sign, no NUL, no overflow.
        std::size_t len = 0u;
        const char* text = lua_tolstring(vm, index, &len);
        uint64_t value = 0u;
        if (!text || !parse_u64_string(std::string_view(text, len), value))
            return false;
        out = value;
        return true;
    }
    if (lua_type(vm, index) == LUA_TNUMBER) {
        const double value = lua_tonumber(vm, index);
        if (!std::isfinite(value) || value < 0.0 || value > 9007199254740992.0 ||
            value != std::floor(value))
            return false;
        out = static_cast<uint64_t>(value);
        return true;
    }
    return false;
}

const char* optional_gameui_text(lua_State* vm, int index)
{
    return lua_isnoneornil(vm, index) ? "" : luaL_checkstring(vm, index);
}

// Reads an array of 0..4 strings (answers or choices). `storage` keeps the
// bytes alive while `pointers` are passed to the bridge.
bool read_gameui_strings(
    lua_State* vm,
    int index,
    std::vector<std::string>& storage,
    std::vector<const char*>& pointers)
{
    storage.clear();
    pointers.clear();
    if (lua_isnoneornil(vm, index))
        return true;
    if (lua_type(vm, index) != LUA_TTABLE)
        return false;
    const auto count = static_cast<int>(lua_objlen(vm, index));
    if (count > 4)
        return false;
    storage.reserve(static_cast<std::size_t>(count));
    for (int i = 1; i <= count; ++i) {
        lua_rawgeti(vm, index, i);
        if (lua_type(vm, -1) != LUA_TSTRING) {
            lua_pop(vm, 1);
            return false;
        }
        storage.emplace_back(lua_tostring(vm, -1));
        lua_pop(vm, 1);
    }
    pointers.reserve(storage.size());
    for (const auto& text : storage)
        pointers.push_back(text.c_str());
    return true;
}

int Script::gameui_available(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    lua_pushboolean(vm, bridge && bridge->available != 0u ? 1 : 0);
    return 1;
}

int Script::gameui_status(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge) {
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 1;
    }
    const char* text = "";
    if (bridge->status && bridge->status(bridge->ctx, &text) == VISE_OK && text)
        lua_pushstring(vm, text);
    else
        lua_pushliteral(vm, "status unavailable");
    return 1;
}

int Script::gameui_notice(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    int32_t kind = 0;
    if (!read_gameui_kind(vm, 1, kind)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "bad notice kind");
        return 2;
    }
    const char* title = optional_gameui_text(vm, 2);
    const char* body = optional_gameui_text(vm, 3);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 4, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key (number or decimal/0x string)");
        return 2;
    }
    const double seconds = lua_isnoneornil(vm, 5) ? 0.0 : luaL_checknumber(vm, 5);
    std::vector<std::string> storage;
    std::vector<const char*> answers;
    if (!read_gameui_strings(vm, 6, storage, answers)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "answers must be an array of at most 4 strings");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->notice_show(bridge->ctx, kind, title, body, picture,
                            static_cast<float>(seconds),
                            answers.empty() ? nullptr : answers.data(),
                            static_cast<uint32_t>(answers.size()), &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_hud(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto type = static_cast<int32_t>(luaL_checkinteger(vm, 1));
    const char* title = optional_gameui_text(vm, 2);
    const char* body = optional_gameui_text(vm, 3);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 4, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key (number or decimal/0x string)");
        return 2;
    }
    const double seconds = lua_isnoneornil(vm, 5) ? 0.0 : luaL_checknumber(vm, 5);
    std::vector<std::string> storage;
    std::vector<const char*> answers;
    if (!read_gameui_strings(vm, 6, storage, answers)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "answers must be an array of at most 4 strings");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->hud_show(bridge->ctx, type, title, body, picture,
                         static_cast<float>(seconds),
                         answers.empty() ? nullptr : answers.data(),
                         static_cast<uint32_t>(answers.size()), &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_hud_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    int32_t answer = 0;
    const vise_status_t status = bridge->hud_poll(bridge->ctx, id, &answer);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(answer));
    return 1;
}

int Script::gameui_cancel(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->notice_cancel(bridge->ctx, id));
}

int Script::gameui_prompt(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* desc = luaL_checkstring(vm, 1);
    uint32_t id = 0u;
    const vise_status_t status = bridge->prompt_show(bridge->ctx, desc, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_prompt_pressed(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    int32_t pressed = 0;
    const vise_status_t status = bridge->prompt_pressed(bridge->ctx, id, &pressed);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushboolean(vm, pressed != 0 ? 1 : 0);
    return 1;
}

int Script::gameui_prompt_hide(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->prompt_hide(bridge->ctx, id));
}

int Script::gameui_group(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* heading = optional_gameui_text(vm, 1);
    std::vector<std::string> storage;
    std::vector<const char*> choices;
    if (!read_gameui_strings(vm, 2, storage, choices) || choices.empty()) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "choices must be an array of 1 to 4 strings");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->group_show(bridge->ctx, heading, choices.data(),
                           static_cast<uint32_t>(choices.size()), &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_group_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    int32_t choice = 0;
    const vise_status_t status = bridge->group_poll(bridge->ctx, id, &choice);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(choice));
    return 1;
}

int Script::gameui_group_close(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->group_close(bridge->ctx, id));
}

int Script::gameui_page(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* heading = luaL_checkstring(vm, 1);
    const char* body = luaL_checkstring(vm, 2);
    std::vector<std::string> storage;
    std::vector<const char*> buttons;
    if (!read_gameui_strings(vm, 3, storage, buttons) || buttons.empty() ||
        buttons.size() > 5u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "buttons must be an array of 1 to 5 strings");
        return 2;
    }
    const auto priority = static_cast<uint32_t>(
        std::max<lua_Integer>(0, luaL_optinteger(vm, 4, 0)));
    const auto background = static_cast<uint32_t>(
        std::max<lua_Integer>(0, luaL_optinteger(vm, 5, 0)));
    uint64_t handle = 0u;
    const vise_status_t status =
        bridge->page_show(bridge->ctx, heading, body, buttons.data(),
                          static_cast<uint32_t>(buttons.size()), priority, background, &handle);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    std::array<char, 19> text{};
    std::snprintf(text.data(), text.size(), "0x%016llX",
                  static_cast<unsigned long long>(handle));
    lua_pushstring(vm, text.data());
    return 1;
}

int Script::gameui_page_close(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->page_close(bridge->ctx, handle));
}

int Script::gameui_page_update(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    const char* heading = lua_isnoneornil(vm, 2) ? "" : luaL_checkstring(vm, 2);
    const char* body = luaL_checkstring(vm, 3);
    return push_gameui_ok(vm, bridge->page_update(bridge->ctx, handle, heading, body));
}

int Script::gameui_page_poll(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t handle = 0u;
    if (!read_gameui_u64(vm, 1, handle) || handle == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "handle must be a non-zero 64-bit key");
        return 2;
    }
    int32_t slot = 0;
    const vise_status_t status = bridge->page_poll(bridge->ctx, handle, &slot);
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    lua_pushnumber(vm, static_cast<double>(slot));
    return 1;
}

int Script::gameui_phone_app_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* name = luaL_checkstring(vm, 1);
    const char* label = optional_gameui_text(vm, 2);
    uint64_t icon = 0u;
    if (!read_gameui_u64(vm, 3, icon)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "icon must be a 64-bit key");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_app_add(bridge->ctx, name, label, icon, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_app_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->phone_app_remove(bridge->ctx, id));
}

int Script::gameui_phone_reminder_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* title = luaL_checkstring(vm, 1);
    const char* body = optional_gameui_text(vm, 2);
    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_reminder_add(bridge->ctx, title, body, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_message_send(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* thread = luaL_checkstring(vm, 1);
    const char* body = luaL_checkstring(vm, 2);
    uint32_t id = 0u;
    const vise_status_t status = bridge->phone_message_send(bridge->ctx, thread, body, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_feed_post(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* title = luaL_checkstring(vm, 1);
    const char* body = optional_gameui_text(vm, 2);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 3, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->phone_feed_post(bridge->ctx, title, body, picture, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_phone_wallpaper_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 1, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->phone_wallpaper_set(bridge->ctx, picture));
}

int Script::gameui_phone_picture_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 1, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->phone_picture_set(bridge->ctx, picture));
}

int Script::gameui_phone_is_open(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_is_open),
                           sizeof(bridge->phone_is_open)) ||
        !bridge->phone_is_open) {
        lua_pushboolean(vm, 0);
        return 1;
    }
    int32_t open = 0;
    const bool is_open =
        bridge->phone_is_open(bridge->ctx, &open) == VISE_OK && open != 0;
    lua_pushboolean(vm, is_open ? 1 : 0);
    return 1;
}

int Script::gameui_phone_screen_rect(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_screen_rect),
                           sizeof(bridge->phone_screen_rect)) ||
        !bridge->phone_screen_rect) {
        lua_pushnil(vm);
        return 1;
    }
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    if (bridge->phone_screen_rect(bridge->ctx, &x, &y, &w, &h) != VISE_OK) {
        lua_pushnil(vm);
        return 1;
    }
    lua_pushnumber(vm, static_cast<double>(x));
    lua_pushnumber(vm, static_cast<double>(y));
    lua_pushnumber(vm, static_cast<double>(w));
    lua_pushnumber(vm, static_cast<double>(h));
    return 4;
}

int Script::gameui_phone_set_screen_rect(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, phone_set_screen_rect),
                           sizeof(bridge->phone_set_screen_rect)) ||
        !bridge->phone_set_screen_rect) {
        return push_gameui_unavailable(vm);
    }
    const float x = check_finite_float(vm, 1, "phone.set_screen_rect x must be finite");
    const float y = check_finite_float(vm, 2, "phone.set_screen_rect y must be finite");
    const float w = check_finite_float(vm, 3, "phone.set_screen_rect w must be finite");
    const float h = check_finite_float(vm, 4, "phone.set_screen_rect h must be finite");
    return push_gameui_ok(vm, bridge->phone_set_screen_rect(bridge->ctx, x, y, w, h));
}

int Script::gameui_pause_row_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* label = luaL_checkstring(vm, 1);
    uint32_t id = 0u;
    const vise_status_t status = bridge->pause_row_add(bridge->ctx, label, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_pause_row_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->pause_row_remove(bridge->ctx, id));
}

int Script::gameui_settings_section_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* name = luaL_checkstring(vm, 1);
    uint32_t id = 0u;
    const vise_status_t status = bridge->settings_section_add(bridge->ctx, name, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_settings_section_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const vise_status_t status = bridge->settings_section_remove(bridge->ctx, id);
    if (status == VISE_OK) {
        auto& rows = script(vm).gameui_setting_rows_;
        for (auto& entry : rows) {
            if (entry.callback != LUA_NOREF)
                lua_unref(vm, entry.callback);
        }
        rows.clear();
    }
    return push_gameui_ok(vm, status);
}

int Script::gameui_settings_row_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto section = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const char* label = luaL_checkstring(vm, 2);

    int32_t kind = 0;
    if (!lua_isnoneornil(vm, 3)) {
        if (lua_isnumber(vm, 3)) {
            kind = static_cast<int32_t>(lua_tointeger(vm, 3));
        } else if (const char* text = lua_tostring(vm, 3); text && std::strcmp(text, "bool") == 0) {
            kind = 0;
        } else {
            lua_pushboolean(vm, 0);
            lua_pushliteral(vm, "kind must be 0 or \"bool\" (the lent row is a switch)");
            return 2;
        }
    }
    if (kind != 0) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "not_supported: only bool switch rows are lent");
        return 2;
    }

    int32_t value = 0;
    if (!lua_isnoneornil(vm, 4)) {
        if (lua_isboolean(vm, 4))
            value = lua_toboolean(vm, 4) ? 1 : 0;
        else if (lua_isnumber(vm, 4))
            value = static_cast<int32_t>(lua_tointeger(vm, 4));
        if (value != 0 && value != 1) {
            lua_pushboolean(vm, 0);
            lua_pushliteral(vm, "value must be false/0 or true/1");
            return 2;
        }
    }

    int callback_ref = LUA_NOREF;
    if (!lua_isnoneornil(vm, 5)) {
        if (lua_type(vm, 5) != LUA_TFUNCTION) {
            lua_pushboolean(vm, 0);
            lua_pushliteral(vm, "on_change must be a function");
            return 2;
        }
        lua_pushvalue(vm, 5);
        callback_ref = lua_ref(vm, -1);
        lua_pop(vm, 1);
    }

    uint32_t id = 0u;
    const vise_status_t status = bridge->settings_row_add_ex(
        bridge->ctx, section, label, kind, value, &id);
    if (status != VISE_OK) {
        if (callback_ref != LUA_NOREF)
            lua_unref(vm, callback_ref);
        return push_gameui_status(vm, status);
    }
    if (callback_ref != LUA_NOREF)
        script(vm).gameui_setting_rows_.push_back({id, callback_ref});
    return push_gameui_id(vm, status, id);
}

int Script::gameui_settings_row_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    const vise_status_t status = bridge->settings_row_remove(bridge->ctx, id);
    if (status == VISE_OK) {
        auto& rows = script(vm).gameui_setting_rows_;
        for (auto it = rows.begin(); it != rows.end(); ++it) {
            if (it->id != id)
                continue;
            if (it->callback != LUA_NOREF)
                lua_unref(vm, it->callback);
            rows.erase(it);
            break;
        }
    }
    return push_gameui_ok(vm, status);
}

int Script::gameui_radio_station_add(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* label = luaL_checkstring(vm, 1);
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 2, picture)) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a 64-bit key");
        return 2;
    }
    uint32_t id = 0u;
    const vise_status_t status =
        bridge->radio_station_add(bridge->ctx, label, picture, &id);
    return push_gameui_id(vm, status, id);
}

int Script::gameui_radio_station_remove(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto id = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    return push_gameui_ok(vm, bridge->radio_station_remove(bridge->ctx, id));
}

int Script::gameui_radio_tile_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const auto station = static_cast<uint32_t>(luaL_checkinteger(vm, 1));
    uint64_t picture = 0u;
    if (!read_gameui_u64(vm, 2, picture) || picture == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "picture must be a non-zero 64-bit key");
        return 2;
    }
    return push_gameui_ok(vm, bridge->radio_tile_set(bridge->ctx, station, picture));
}

int Script::gameui_picture_load(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    const char* path = luaL_checkstring(vm, 1);
    const char* name = lua_isnoneornil(vm, 2) ? nullptr : luaL_checkstring(vm, 2);
    uint64_t key = 0u;
    const vise_status_t status = bridge->picture_load(bridge->ctx, path, name, &key);
    if (status == VISE_ERR_NOT_SUPPORTED) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "not_supported: the texture-from-pixels insertion path is "
                            "unverified; see docs/game-ui-native-bridge.md");
        return 2;
    }
    if (status != VISE_OK)
        return push_gameui_status(vm, status);
    std::array<char, 19> text{};
    std::snprintf(text.data(), text.size(), "0x%016llX",
                  static_cast<unsigned long long>(key));
    lua_pushstring(vm, text.data());
    return 1;
}

int Script::gameui_picture_release(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    return push_gameui_ok(vm, bridge->picture_release(bridge->ctx, key));
}

int Script::gameui_picture_bind(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge)
        return push_gameui_unavailable(vm);
    uint64_t asset_key = 0u;
    uint64_t picture_key = 0u;
    if (!read_gameui_u64(vm, 1, asset_key) || !read_gameui_u64(vm, 2, picture_key) ||
        asset_key == 0u || picture_key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "asset and picture must be non-zero 64-bit keys");
        return 2;
    }
    return push_gameui_ok(
        vm, bridge->picture_bind(bridge->ctx, asset_key, picture_key));
}

// vise.gameui.texture_set(key) -> true (loaded), false (loading), or nil and
// why. Asks the game to load one of its texture sets and holds it until
// texture_set_release(key); a set the game has loaded already is not held.
int Script::gameui_texture_set(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, texture_set_request),
                           sizeof(bridge->texture_set_request)) ||
        !bridge->texture_set_request) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 2;
    }
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    int32_t loaded = 0;
    const vise_status_t status = bridge->texture_set_request(bridge->ctx, key, &loaded);
    if (status != VISE_OK) {
        lua_pushnil(vm);
        lua_pushstring(vm, vise_status_name(status));
        return 2;
    }
    auto& self = script(vm);
    auto& used = self.texture_sets_used_;
    if (std::find(used.begin(), used.end(), key) == used.end()) {
        used.push_back(key);
        if (const Runtime* runtime = self.owner_runtime()) {
            std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
            ++runtime->texture_set_users[key];
        }
    }
    lua_pushboolean(vm, loaded != 0 ? 1 : 0);
    return 1;
}

bool Script::forget_texture_set(uint64_t key)
{
    const auto it = std::find(texture_sets_used_.begin(), texture_sets_used_.end(), key);
    if (it == texture_sets_used_.end())
        return false;
    texture_sets_used_.erase(it);
    if (const Runtime* runtime = owner_runtime()) {
        std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
        const auto users = runtime->texture_set_users.find(key);
        if (users != runtime->texture_set_users.end()) {
            if (users->second > 1u) {
                --users->second;
                return false;
            }
            runtime->texture_set_users.erase(users);
        }
    }
    return true;
}

// Unloading: the sets this script held go back, unless another script uses them.
void Script::release_texture_sets()
{
    if (texture_sets_used_.empty() || !vm_)
        return;
    const auto* bridge = gameui_bridge(vm_.get());
    const auto keys = texture_sets_used_;
    for (const uint64_t key : keys) {
        if (forget_texture_set(key) && bridge && bridge->texture_set_release)
            (void)bridge->texture_set_release(bridge->ctx, key);
    }
}

int Script::gameui_texture_set_release(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, texture_set_release),
                           sizeof(bridge->texture_set_release)) ||
        !bridge->texture_set_release)
        return push_gameui_unavailable(vm);
    uint64_t key = 0u;
    if (!read_gameui_u64(vm, 1, key) || key == 0u) {
        lua_pushboolean(vm, 0);
        lua_pushliteral(vm, "key must be a non-zero 64-bit key (number or 0x string)");
        return 2;
    }
    auto& self = script(vm);
    const bool mine = std::find(self.texture_sets_used_.begin(), self.texture_sets_used_.end(), key) !=
                      self.texture_sets_used_.end();
    if (mine && !self.forget_texture_set(key)) {
        lua_pushboolean(vm, 1); // another script still uses it: the hold stays
        return 1;
    }
    if (!mine) {
        // Not this script's: never release a set other scripts hold.
        if (const Runtime* runtime = self.owner_runtime()) {
            std::lock_guard<std::mutex> guard(runtime->texture_set_users_mutex);
            if (runtime->texture_set_users.count(key) != 0u)
                return push_gameui_ok(vm, VISE_ERR_NOT_FOUND);
        }
    }
    return push_gameui_ok(vm, bridge->texture_set_release(bridge->ctx, key));
}

// vise.gameui.game_atlas() -> atlas table, or nil and why ("building" while
// VISE draws it). The table: key, name, hash, width, height; fonts = { {face,
// size, line, ascent, descent, pad, cap_top, cap, glyphs = { code, x, y, w,
// h, xoff, advance, ... } } }; shapes and icons = { [name] = { x, y, w, h } }.
int Script::gameui_game_atlas(lua_State* vm)
{
    const auto* bridge = gameui_bridge(vm);
    if (!bridge ||
        !gameui_bridge_has(*bridge, offsetof(vise_gameui_api_v1, game_atlas),
                           sizeof(bridge->game_atlas)) ||
        !bridge->game_atlas) {
        lua_pushnil(vm);
        lua_pushliteral(vm, "game ui bridge unavailable");
        return 2;
    }
    const vise_gameui_atlas* atlas = nullptr;
    const char* reason = nullptr;
    const vise_status_t status = bridge->game_atlas(bridge->ctx, &atlas, &reason);
    if (status != VISE_OK || !atlas) {
        lua_pushnil(vm);
        if (reason && reason[0])
            lua_pushstring(vm, reason);
        else
            lua_pushstring(vm, status == VISE_OK ? "building" : vise_status_name(status));
        return 2;
    }
    lua_createtable(vm, 0, 8);
    std::array<char, 19> key{};
    std::snprintf(key.data(), key.size(), "0x%016llX", static_cast<unsigned long long>(atlas->key));
    lua_pushstring(vm, key.data());
    lua_setfield(vm, -2, "key");
    lua_pushliteral(vm, "vise_ui_kit_game_atlas");
    lua_setfield(vm, -2, "name");
    lua_pushnumber(vm, static_cast<double>(atlas->texture_hash));
    lua_setfield(vm, -2, "hash");
    lua_pushnumber(vm, static_cast<double>(atlas->width));
    lua_setfield(vm, -2, "width");
    lua_pushnumber(vm, static_cast<double>(atlas->height));
    lua_setfield(vm, -2, "height");

    const uint32_t fonts = atlas->fonts ? atlas->font_count : 0u;
    lua_createtable(vm, static_cast<int>(fonts), 0);
    for (uint32_t i = 0; i < fonts; ++i) {
        const auto& font = atlas->fonts[i];
        lua_createtable(vm, 0, 9);
        lua_pushstring(vm, font.face ? font.face : "");
        lua_setfield(vm, -2, "face");
        const std::pair<const char*, double> metrics[] = {
            {"size", static_cast<double>(font.size)}, {"line", static_cast<double>(font.line)},
            {"ascent", static_cast<double>(font.ascent)}, {"descent", static_cast<double>(font.descent)},
            {"pad", static_cast<double>(font.pad)}, {"cap_top", static_cast<double>(font.cap_top)},
            {"cap", static_cast<double>(font.cap)}};
        for (const auto& [name, value] : metrics) {
            lua_pushnumber(vm, value);
            lua_setfield(vm, -2, name);
        }
        const uint32_t glyphs = font.glyphs ? font.glyph_count : 0u;
        lua_createtable(vm, static_cast<int>(glyphs * 7u), 0);
        int at = 0;
        for (uint32_t g = 0; g < glyphs; ++g) {
            const auto& glyph = font.glyphs[g];
            const double values[] = {static_cast<double>(glyph.code), static_cast<double>(glyph.x),
                                     static_cast<double>(glyph.y), static_cast<double>(glyph.w),
                                     static_cast<double>(glyph.h), static_cast<double>(glyph.xoff),
                                     static_cast<double>(glyph.advance)};
            for (const double value : values) {
                lua_pushnumber(vm, value);
                lua_rawseti(vm, -2, ++at);
            }
        }
        lua_setfield(vm, -2, "glyphs");
        lua_rawseti(vm, -2, static_cast<int>(i + 1u));
    }
    lua_setfield(vm, -2, "fonts");

    const auto rects = [vm](const vise_gameui_atlas_rect* list, uint32_t count, const char* field) {
        lua_createtable(vm, 0, static_cast<int>(list ? count : 0u));
        for (uint32_t i = 0; list && i < count; ++i) {
            if (!list[i].name)
                continue;
            lua_createtable(vm, 4, 0);
            const double values[] = {static_cast<double>(list[i].x), static_cast<double>(list[i].y),
                                     static_cast<double>(list[i].w), static_cast<double>(list[i].h)};
            for (int v = 0; v < 4; ++v) {
                lua_pushnumber(vm, values[v]);
                lua_rawseti(vm, -2, v + 1);
            }
            lua_setfield(vm, -2, list[i].name);
        }
        lua_setfield(vm, -2, field);
    };
    rects(atlas->shapes, atlas->shape_count, "shapes");
    rects(atlas->icons, atlas->icon_count, "icons");
    return 1;
}

LightweightMutex runtime_mutex;
std::unique_ptr<Runtime> runtime;

void VISE_CALL Runtime::tick(void* userdata, double dt) noexcept
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime.get() != userdata || runtime->shutting_down)
        return;
    vise::luau::poll_input_backend();
    vise::luau::poll_pad_backend();
    runtime->tick_locked(dt);
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK)
        return status;
    {
        ScopedLock lock(runtime_mutex);
        if (runtime)
            return VISE_ERR_ALREADY_REGISTERED;
    }
    if (!host->register_tick || !host->unregister_tick || !api.has_capability("script_tick"))
        return VISE_ERR_NOT_SUPPORTED;
    if (const auto status = vise::fill_info(info, "vise-luau", runtime_version, "VISE");
        status != VISE_OK)
        return status;

    auto candidate = std::unique_ptr<Runtime>(new (std::nothrow) Runtime(host));
    if (!candidate)
        return VISE_ERR_OUT_OF_MEMORY;

    Runtime* raw_runtime = candidate.get();
    {
        ScopedLock lock(runtime_mutex);
        if (runtime)
            return VISE_ERR_ALREADY_REGISTERED;
        runtime = std::move(candidate);
    }

    vise_handle_t tick_handle{};
    const auto status = api.register_tick(Runtime::tick, raw_runtime, &tick_handle);
    ScopedLock lock(runtime_mutex);
    if (status != VISE_OK) {
        if (runtime.get() == raw_runtime)
            runtime.reset();
        return status;
    }
    if (runtime.get() == raw_runtime)
        runtime->tick_handle = tick_handle;
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    vise_handle_t tick_handle{};
    {
        ScopedLock lock(runtime_mutex);
        if (!runtime || runtime->host.get() != host || runtime->shutting_down)
            return;
        runtime->shutting_down = true;
        runtime->release_all_owned_canvases();
        runtime->ui_bridge.reset();
        runtime->gameui.store(nullptr, std::memory_order_release);
        tick_handle = runtime->tick_handle;
    }
    vise::Host(host).unregister_tick(tick_handle);
    {
        ScopedLock lock(runtime_mutex);
        if (runtime && runtime->host.get() == host) {
            runtime->unload_all(Script::UnloadReason::shutdown);
            runtime.reset();
        }
    }
    vise::luau::shutdown_input_backend();
    vise::luau::shutdown_pad_backend();
}

VISE_LUAU_QUEUE_SOURCE(vise_str_view_t source)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (runtime->directory)
        return VISE_ERR_UNAVAILABLE;
    if ((!source.data && source.len) || source.len > runtime->limits.max_source_bytes)
        return VISE_ERR_INVALID_ARG;
    try {
        std::string edit(source.data ? source.data : "", source.len);
        runtime->pending = std::move(edit);
        return VISE_OK;
    } catch (const std::bad_alloc&) {
        return VISE_ERR_OUT_OF_MEMORY;
    }
}

VISE_LUAU_WATCH_DIRECTORY(vise_str_view_t directory)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (runtime->directory)
        return VISE_ERR_ALREADY_REGISTERED;
    if (runtime->pending || runtime->active)
        return VISE_ERR_UNAVAILABLE;
    if (!directory.data || directory.len == 0 || directory.len > 4096)
        return VISE_ERR_INVALID_ARG;

    const auto utf8 = vise::view(directory);
    if (utf8.find('\0') != std::string_view::npos)
        return VISE_ERR_INVALID_ARG;

    try {
        std::filesystem::path path(std::u8string(utf8.begin(), utf8.end()));
        if (!path.is_absolute())
            return VISE_ERR_INVALID_ARG;
#ifdef _WIN32
        const auto drive = path.root_name().native();
        if (drive.size() != 2 || drive[1] != L':')
            return VISE_ERR_INVALID_ARG;
#endif
        std::error_code error;
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(path, error)) || error)
            return VISE_ERR_INVALID_ARG;
        runtime->limits = vise::luau::load_luau_limits_for_scripts_dir(path);
        runtime->queued_storage.set_max_bytes(runtime->limits.max_storage_bytes);
        runtime->directory.emplace(std::move(path), runtime->limits.max_scripts,
                                   runtime->limits.max_source_bytes);
        return VISE_OK;
    } catch (const std::bad_alloc&) {
        return VISE_ERR_OUT_OF_MEMORY;
    } catch (const std::filesystem::filesystem_error&) {
        return VISE_ERR_INVALID_ARG;
    }
}

VISE_LUAU_SET_GAMEUI_BRIDGE(const vise_gameui_api_v1* bridge)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (bridge) {
        if (bridge->size < offsetof(vise_gameui_api_v1, phone_is_open) ||
            bridge->version != VISE_GAMEUI_API_VERSION || !bridge->ctx)
            return VISE_ERR_ABI_MISMATCH;
    }
    runtime->gameui.store(bridge, std::memory_order_release);
    return VISE_OK;
}

VISE_LUAU_SET_UI_BRIDGE(const vise_luau_ui_bridge_v1* bridge)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down)
        return VISE_ERR_UNAVAILABLE;
    if (!bridge) {
        runtime->release_all_owned_canvases();
        runtime->ui_bridge.reset();
        return VISE_OK;
    }
    const auto min_size = static_cast<uint32_t>(offsetof(vise_luau_ui_bridge_v1, load_font));
    if (bridge->size < min_size)
        return VISE_ERR_ABI_MISMATCH;
    vise_luau_ui_bridge_v1 stored{};
    const std::size_t copy_n = std::min(static_cast<std::size_t>(bridge->size), sizeof(stored));
    std::memcpy(&stored, bridge, copy_n);
    stored.size = static_cast<uint32_t>(copy_n);
    if (runtime->ui_bridge.has_value() &&
        (runtime->ui_bridge->ctx != stored.ctx ||
         runtime->ui_bridge->destroy_canvas != stored.destroy_canvas)) {
        runtime->release_all_owned_canvases();
    }
    runtime->ui_bridge = stored;
    return VISE_OK;
}

VISE_LUAU_DISPATCH_UI(int overlay_open)
{
    ScopedLock lock(runtime_mutex);
    if (!runtime || runtime->shutting_down || !runtime->ui_bridge)
        return VISE_ERR_UNAVAILABLE;
    runtime->dispatch_ui_locked(overlay_open != 0);
    return VISE_OK;
}
