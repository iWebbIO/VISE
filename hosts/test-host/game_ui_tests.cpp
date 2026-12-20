// The native Game UI table driven with fake game functions: a notice of each
// implemented kind, the prompt-manager prompt, the unimplemented surfaces,
// and the script-thread gate.

#include "gfx_test_files.hpp"

#include <vise/core_config.hpp>
#include <vise/game_ui_runtime.hpp>
#include <vise/text_messages.hpp>
#include <vise/jump_hook.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#if defined(_WIN32) && defined(_MSC_VER)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#ifdef __linux__
#include <csignal>
#include <sys/mman.h>
#endif
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

#include "hook_test_page.hpp"

namespace {

using namespace vise::core;

struct RecordSnapshot {
    std::array<uint8_t, 0x100> bytes{};
    std::size_t size = 0u;
    uint32_t type = 0u;
    void* manager = nullptr;
};

struct Fake {
    std::array<uint8_t, 0x200> record{};
    std::array<uint8_t, 0x40> dictionary{};
    std::array<uint8_t, 0x100> texture{};
    std::array<uint8_t, 0x100> replacement_texture{};
    bool replace_pictures = false;
    uint32_t picture_hash = 0u;
    void* dictionary_texture = nullptr;
    std::array<uint8_t, 8> uploaded_pixels{};
    uint64_t uploaded_size = 0u;
    int texture_release_calls = 0;
    std::array<uint8_t, 0x40> store{};
    RecordSnapshot posted{};
    std::map<std::size_t, std::string> strings;
    std::vector<std::string> calls;
    int lock_depth = 0;
    bool no_manager = false;
    bool fault_in_post = false;
    bool thread_ok = true;
    bool script_ok = true;
    bool key_exists = false;
    uint32_t next_id = 77u;
    uint8_t manager{};
    uint8_t lock_object{};
    uint8_t prompt_object{};
    int32_t prompt_handle = 0;
    // With own_prompt_handles every prompt gets its own handle, a deleted one
    // is gone and only a live one reports a press; otherwise every prompt is 42.
    bool own_prompt_handles = false;
    std::vector<int32_t> live_prompts;
    std::vector<int32_t> deleted_prompts;
    // The handles the pressed query was asked about, in order (own handles only).
    std::vector<int32_t> asked_prompts;
    uint64_t allocated_size = 0u;
    std::string prompt_text;
    int create_calls = 0;
    std::array<uint8_t, 16> texture_desc{}; // the description of the last texture asked for
    bool refuse_texture = false; // the game makes no texture (no memory for one)
    int refuse_on_create_call = 0;
    int fault_on_create_call = 0;
    int register_calls = 0;
    std::vector<uint64_t> registered_keys;
    std::vector<uint32_t> added_tex_hashes;
    uint32_t slot_holders_return = 1u;
    int remove_calls = 0;
    int dict_dtor_calls = 0;
    uint32_t registered_slot = 5u;
    uint64_t page_handle = 0x1122334455667788ull;
    int page_push_calls = 0;
    int page_remove_calls = 0;
    int page_update_calls = 0;
    uint32_t page_heading = 0u;
    uint32_t page_background = 0u;
    uint8_t page_priority = 0u;
    std::array<uint32_t, 5> page_labels{};
    uint32_t page_label_count = 0u;
    std::string page_body;
    std::vector<uint64_t> phone_fields;
    int phone_notify_calls = 0;
    int phone_appended_calls = 0;
    int phone_removed_calls = 0;
    uint32_t phone_removed_index = 0u;
    std::array<uint8_t, 64u * 0x40u> phone_pool{};
    uint32_t phone_pool_used = 0u;
    uint8_t* phone_bound_object = nullptr;
    uint8_t* phone_grown_array = nullptr;
    bool phone_peek_has_event = false;
};

Fake g_fake;

std::size_t offset_in_record(const void* p)
{
    return static_cast<std::size_t>(static_cast<const uint8_t*>(p) - g_fake.record.data());
}

std::string record_string(std::size_t offset)
{
    const auto it = g_fake.strings.find(offset);
    return it == g_fake.strings.end() ? std::string{} : it->second;
}

template <typename T>
T record_value(std::size_t offset)
{
    T value{};
    std::memcpy(&value, g_fake.posted.bytes.data() + offset, sizeof(value));
    return value;
}

uint32_t read_u32_test(const void* base, std::size_t offset)
{
    uint32_t value = 0u;
    std::memcpy(&value, static_cast<const uint8_t*>(base) + offset, sizeof(value));
    return value;
}

void fake_lock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "lock" : "lock?");
    ++g_fake.lock_depth;
}

void fake_unlock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "unlock" : "unlock?");
    --g_fake.lock_depth;
}

void* fake_manager()
{
    return g_fake.no_manager ? nullptr : &g_fake.manager;
}

void* fake_allocate(uint64_t size)
{
    if (size > g_fake.record.size())
        return nullptr;
    g_fake.allocated_size = size;
    if (size == 0x40u) {
        g_fake.dictionary.fill(0);
        return g_fake.dictionary.data();
    }
    g_fake.record.fill(0xCC);
    return g_fake.record.data();
}

void fake_set_string(void* field, const char* text)
{
    g_fake.strings[offset_in_record(field)] = text ? text : "";
}

uint32_t fake_post(void* manager, uint32_t type, void* record)
{
    if (g_fake.fault_in_post)
        return 0u;
    g_fake.posted.size = static_cast<std::size_t>(g_fake.allocated_size);
    std::memcpy(g_fake.posted.bytes.data(), record, g_fake.posted.bytes.size());
    g_fake.posted.type = type;
    g_fake.posted.manager = manager;
    return g_fake.next_id;
}

template <uint32_t Type>
void* fake_ctor(void* record)
{
    std::memset(record, 0, 0x10);
    return record;
}

bool fake_prompt_live(int32_t handle)
{
    if (!g_fake.own_prompt_handles)
        return handle == 42;
    return std::find(g_fake.live_prompts.begin(), g_fake.live_prompts.end(), handle) !=
           g_fake.live_prompts.end();
}

void* fake_prompt_lookup(int32_t handle)
{
    g_fake.prompt_handle = handle;
    return fake_prompt_live(handle) ? &g_fake.prompt_object : nullptr;
}

void fake_prompt_set_text(void* prompt, uint32_t, const char* text)
{
    if (prompt == &g_fake.prompt_object)
        g_fake.prompt_text = text ? text : "";
}

void fake_dict_dtor(void*, int)
{
    ++g_fake.dict_dtor_calls;
}

void* g_dict_vtable[1] = {reinterpret_cast<void*>(&fake_dict_dtor)};

void* fake_create_texture(
    uint64_t,
    const void* desc,
    uint32_t,
    uint32_t,
    const void* source,
    uint32_t,
    uint8_t,
    void*,
    uint64_t,
    void*)
{
    ++g_fake.create_calls;
    // The game reads the description's first 14 bytes; keep 16 to see its padding.
    std::memcpy(g_fake.texture_desc.data(), desc, g_fake.texture_desc.size());
    if (g_fake.fault_on_create_call != 0 && g_fake.create_calls == g_fake.fault_on_create_call) {
#if defined(_WIN32) && defined(_MSC_VER)
        const volatile std::uintptr_t address = 0u;
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(
            *reinterpret_cast<const volatile uint8_t*>(address)));
#elif defined(__linux__)
        std::raise(SIGSEGV);
#endif
    }
    if (g_fake.refuse_texture ||
        (g_fake.refuse_on_create_call != 0 && g_fake.create_calls == g_fake.refuse_on_create_call))
        return nullptr;
    auto& texture = g_fake.dictionary_texture == g_fake.texture.data()
        ? g_fake.replacement_texture : g_fake.texture;
    texture.fill(0);
    *reinterpret_cast<uint16_t*>(texture.data() + 0x46u) = 1u;
    if (g_fake.replace_pictures) {
        const uint8_t* pixels = nullptr;
        std::memcpy(&pixels, source, sizeof(pixels));
        std::memcpy(&g_fake.uploaded_size, static_cast<const uint8_t*>(source) + 8u, 8u);
        std::memcpy(g_fake.uploaded_pixels.data(), pixels,
                    std::min<uint64_t>(g_fake.uploaded_pixels.size(), g_fake.uploaded_size));
    }
    return texture.data();
}

void* fake_make_dictionary(void* dictionary)
{
    *reinterpret_cast<void**>(dictionary) = g_dict_vtable;
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(dictionary) + 0x18u) = 1u;
    return dictionary;
}

bool fake_add_texture(void* dictionary, uint32_t hash, void* texture)
{
    g_fake.added_tex_hashes.push_back(hash);
    if (g_fake.replace_pictures) {
        auto* const bytes = static_cast<uint8_t*>(dictionary);
        g_fake.picture_hash = hash;
        g_fake.dictionary_texture = texture;
        *reinterpret_cast<uint32_t**>(bytes + 0x20u) = &g_fake.picture_hash;
        *reinterpret_cast<uint16_t*>(bytes + 0x28u) = 1u;
        *reinterpret_cast<void***>(bytes + 0x30u) = &g_fake.dictionary_texture;
        *reinterpret_cast<uint16_t*>(bytes + 0x38u) = 1u;
    }
    return true;
}

void fake_register_dictionary(void*, uint32_t* out_slot, uint64_t key, void*)
{
    ++g_fake.register_calls;
    g_fake.registered_keys.push_back(key);
    *out_slot = g_fake.registered_slot;
}

bool fake_key_exists(void*, uint64_t key)
{
    return g_fake.key_exists ||
           (g_fake.replace_pictures && g_fake.registered_keys.size() >
                static_cast<std::size_t>(g_fake.remove_calls) && g_fake.registered_keys.back() == key);
}

uint32_t fake_slot_holders(void*, uint32_t)
{
    return g_fake.slot_holders_return;
}

void fake_remove_slot(void*, uint32_t)
{
    ++g_fake.remove_calls;
}

void fake_release_texture(void*)
{
    ++g_fake.dict_dtor_calls;
    ++g_fake.texture_release_calls;
}

void* fake_alert_manager()
{
    return &g_fake.manager;
}

uint64_t fake_alert_push(
    void*,
    uint32_t heading,
    const char* body,
    const void* buttons,
    uint8_t priority,
    uint32_t background)
{
    ++g_fake.page_push_calls;
    g_fake.page_heading = heading;
    g_fake.page_body = body ? body : "";
    g_fake.page_priority = priority;
    g_fake.page_background = background;
    g_fake.page_label_count = 0u;
    if (buttons) {
        const auto* labels = static_cast<const uint32_t*>(buttons);
        for (uint32_t i = 0; i < 5u && labels[i] != 0u; ++i) {
            g_fake.page_labels[i] = labels[i];
            ++g_fake.page_label_count;
        }
    }
    return g_fake.page_handle;
}

void fake_alert_remove(void*, uint64_t)
{
    ++g_fake.page_remove_calls;
}

void fake_alert_update(void*, uint64_t, uint32_t heading, const char* body)
{
    ++g_fake.page_update_calls;
    g_fake.page_heading = heading;
    g_fake.page_body = body ? body : "";
}

void fake_button_original(void*, void*) {}

struct PauseSettingsFake {
    int pause_copies = 0;
    int pause_inserts = 0;
    int pause_parse_calls = 0;
    std::array<std::array<uint8_t, 0x68>, 8> pause_copies_storage{};
    // The element the fake type lookup calls a rage__fwuiGrid (every other one is a
    // rage__fwuiStackPanel).
    const void* grid_element = nullptr;
    std::array<std::array<uint8_t, 0x68>, 8> pause_copy_name_nodes{};
    std::array<std::array<char, 256>, 8> pause_copy_names{};
    int pause_attach_calls = 0;
    int pause_send_calls = 0;
    int pause_route_calls = 0;
    bool pause_visible = true;
    bool close_on_route = false;
    bool rebind_on_focus = false; // empty the router's +0x1C list while focus moves, as in game
    void* reenter_route_event = nullptr; // routed again through the same router while focus moves
    void* focus_widget = nullptr;
    void* focus_message = nullptr;
    void* nested_focus_widget = nullptr;
    void* nested_focus_message = nullptr;
    std::array<void*, 8> pause_copy_sources{};
    int settings_count_calls = 0;
    int settings_maker_calls = 0;
    int settings_refresh_calls = 0;
    int settings_labels_calls = 0;
    int settings_original_changes = 0;
    int settings_growth_calls = 0;
    int settings_section_find_calls = 0;
    std::array<uint8_t, 0x100> settings_row{};
    std::array<uint8_t, 0x18> settings_reference{};
    uint8_t* our_section = nullptr;
};

PauseSettingsFake g_ps;

void* fake_pause_copy_element(void* source)
{
    if (g_ps.pause_copies >= static_cast<int>(g_ps.pause_copies_storage.size()))
        return nullptr;
    const auto index = static_cast<std::size_t>(g_ps.pause_copies++);
    g_ps.pause_copy_sources[index] = source;
    auto* const copy = g_ps.pause_copies_storage[index].data();
    void* name_node = nullptr;
    std::memcpy(&name_node, static_cast<uint8_t*>(source) + 0x48u, sizeof(name_node));
    const char* tag = nullptr;
    if (name_node)
        std::memcpy(&tag, name_node, sizeof(tag));
    if (tag && std::strcmp(tag, "Name") == 0) {
        auto* const name_copy = g_ps.pause_copy_name_nodes[index].data();
        std::memcpy(copy, source, 0x68u);
        std::memcpy(name_copy, name_node, 0x68u);
        void* name_data = nullptr;
        uint32_t size = 0u;
        std::memcpy(&name_data, static_cast<uint8_t*>(name_node) + 0x50u, sizeof(name_data));
        std::memcpy(&size, static_cast<uint8_t*>(name_node) + 0x58u, sizeof(size));
        if (name_data && size <= g_ps.pause_copy_names[index].size()) {
            std::memcpy(g_ps.pause_copy_names[index].data(), name_data, size);
            void* copied_data = g_ps.pause_copy_names[index].data();
            std::memcpy(name_copy + 0x50u, &copied_data, sizeof(copied_data));
            std::memcpy(copy + 0x48u, &name_copy, sizeof(name_copy));
        }
    }
    return copy;
}

void fake_pause_insert_after(void*, void*)
{
    ++g_ps.pause_inserts;
}

void fake_pause_parse_array(void*, void*, void*)
{
    ++g_ps.pause_parse_calls;
}

void fake_pause_attach(void*, void*, uint8_t)
{
    ++g_ps.pause_attach_calls;
}

void fake_pause_send(void*, void*)
{
    ++g_ps.pause_send_calls;
    if (g_ps.nested_focus_widget) {
        void* const widget = g_ps.nested_focus_widget;
        g_ps.nested_focus_widget = nullptr;
        game_ui_pause_send(widget, g_ps.nested_focus_message);
    }
}

int fake_pause_route(void* router, void*)
{
    ++g_ps.pause_route_calls;
    if (g_ps.focus_widget) {
        void* const widget = g_ps.focus_widget;
        g_ps.focus_widget = nullptr;
        // In game the router empties its second binding list while it moves
        // focus and refills it with the new row's commands before returning.
        auto* const bindings = g_ps.rebind_on_focus && router
            ? static_cast<uint8_t*>(router) + 0x1Cu : nullptr;
        uint32_t bound = 0u;
        if (bindings) {
            const uint32_t empty = 0u;
            std::memcpy(&bound, bindings, sizeof(bound));
            std::memcpy(bindings, &empty, sizeof(empty));
        }
        game_ui_pause_send(widget, g_ps.focus_message);
        if (g_ps.reenter_route_event)
            (void)game_ui_pause_route(router, g_ps.reenter_route_event);
        if (bindings)
            std::memcpy(bindings, &bound, sizeof(bound));
    }
    if (g_ps.close_on_route)
        g_ps.pause_visible = false;
    return 7;
}

void set_fake_pause_trampolines(bool installed) noexcept
{
    auto& tr = game_ui_pause_trampolines();
    tr.parse.store(installed ? reinterpret_cast<void*>(&fake_pause_parse_array) : nullptr);
    tr.attach.store(installed ? reinterpret_cast<void*>(&fake_pause_attach) : nullptr);
    tr.send.store(installed ? reinterpret_cast<void*>(&fake_pause_send) : nullptr);
    tr.route.store(installed ? reinterpret_cast<void*>(&fake_pause_route) : nullptr);
}

struct FakePauseAttribute {
    uint8_t pad[8]{};
    const char* text = nullptr;
    uint8_t kind = 0; // 0 = string value, at attr+0x10
};

void* fake_pause_find_attribute(void* element, const char* name)
{
    static const char stack_type[] = "rage__fwuiStackPanel";
    static const char grid_type[] = "rage__fwuiGrid";
    static FakePauseAttribute attr{};
    attr.text = element && element == g_ps.grid_element ? grid_type : stack_type;
    return name && std::strcmp(name, "type") == 0 ? &attr : nullptr;
}

int fake_settings_count(void* rows, uint32_t* count)
{
    ++g_ps.settings_count_calls;
    (void)rows;
    if (count)
        *count = 10u;
    return 10;
}

void* fake_settings_row_maker(void* reference)
{
    ++g_ps.settings_maker_calls;
    std::memcpy(g_ps.settings_reference.data(), reference, g_ps.settings_reference.size());
    g_ps.settings_row.fill(0);
    return g_ps.settings_row.data();
}

void fake_settings_growth(void* section, uint32_t capacity)
{
    ++g_ps.settings_growth_calls;
    *reinterpret_cast<uint32_t*>(section) = capacity;
}

void* fake_settings_section_find(void*, uint32_t* hash)
{
    ++g_ps.settings_section_find_calls;
    if (g_ps.our_section && hash)
        *reinterpret_cast<uint32_t*>(g_ps.our_section + 0x10u) = *hash;
    return g_ps.our_section;
}

void fake_settings_row_refresh(void*)
{
    ++g_ps.settings_refresh_calls;
}

void fake_settings_row_labels(void*)
{
    ++g_ps.settings_labels_calls;
}

void fake_settings_value_change(void*, void*)
{
    ++g_ps.settings_original_changes;
}

void fake_phone_lock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "phone_lock" : "phone_lock?");
}

void fake_phone_unlock(void* lock)
{
    g_fake.calls.push_back(lock == &g_fake.lock_object ? "phone_unlock" : "phone_unlock?");
}

void fake_phone_notify_field(void* field)
{
    ++g_fake.phone_notify_calls;
    g_fake.phone_fields.push_back(reinterpret_cast<uint64_t>(field));
}

void fake_phone_notify_appended(void* field)
{
    ++g_fake.phone_appended_calls;
    g_fake.phone_fields.push_back(reinterpret_cast<uint64_t>(field));
}

void fake_phone_notify_removed(void* field, uint32_t index)
{
    ++g_fake.phone_removed_calls;
    g_fake.phone_removed_index = index;
    g_fake.phone_fields.push_back(reinterpret_cast<uint64_t>(field));
}

void fake_phone_new(void** out, void* klass)
{
    if (!out || g_fake.phone_pool_used >= 64u) {
        if (out)
            *out = nullptr;
        return;
    }
    uint8_t* const slot = g_fake.phone_pool.data() + g_fake.phone_pool_used * 0x40u;
    ++g_fake.phone_pool_used;
    std::memset(slot, 0, 0x40u);
    *reinterpret_cast<void**>(slot) = klass;
    *out = slot;
}

void fake_phone_array_store(void* array, uint32_t index, void* value)
{
    if (!array || index >= 64u)
        return;
    *reinterpret_cast<void**>(static_cast<uint8_t*>(array) + 0x28u + index * 8u) = value;
}

void* fake_phone_new_array(uint32_t, uint32_t, void*)
{
    return nullptr;
}

void fake_phone_original(void*) {}

bool fake_thread_ready() noexcept
{
    return g_fake.thread_ok;
}

bool fake_script_ready() noexcept
{
    return g_fake.script_ok;
}

void fake_log(void*, const char*) noexcept {}

GameUiGame fake_game();

// The fake title has one text in the label range, under its first hash.
constexpr uint32_t fake_title_label_hash = 0x4C41424Du;
char g_fake_title_text = 0;

bool fake_text_exists(uint32_t hash)
{
    return hash == fake_title_label_hash;
}

bool fake_text_missing(uint32_t)
{
    return false;
}

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
bool fake_text_exists_faults(uint32_t)
{
#ifdef _WIN32
    const volatile std::uintptr_t address = 0u;
    return *reinterpret_cast<const volatile int*>(address) != 0;
#else
    std::raise(SIGSEGV);
    return false;
#endif
}
#endif

void* fake_title_text_lookup(void*, uint32_t hash, uint8_t, void*)
{
    return hash == fake_title_label_hash ? &g_fake_title_text : nullptr;
}

void configure_runtime(GameUiRuntime& runtime, NativeRegistry* natives)
{
    runtime.game = fake_game();
    runtime.natives = natives;
    runtime.thread_ready = &fake_thread_ready;
    runtime.script_ready = &fake_script_ready;
    runtime.log = &fake_log;
    runtime.hud_ready = true;
    runtime.prompt_ready = true;
}

GameUiGame fake_game()
{
    GameUiGame game{};
    game.native_lock = &g_fake.lock_object;
    game.lock = &fake_lock;
    game.unlock = &fake_unlock;
    game.message_manager = &fake_manager;
    game.allocate = &fake_allocate;
    game.set_string = &fake_set_string;
    game.post = &fake_post;
    game.ctor_type0 = &fake_ctor<0>;
    game.ctor_type1 = &fake_ctor<1>;
    game.ctor_type3 = &fake_ctor<3>;
    game.ctor_type4 = &fake_ctor<4>;
    game.ctor_type6 = &fake_ctor<6>;
    game.ctor_type7 = &fake_ctor<7>;
    game.ctor_type8 = &fake_ctor<8>;
    game.ctor_type11 = &fake_ctor<11>;
    game.ctor_type12 = &fake_ctor<12>;
    game.prompt_lookup = &fake_prompt_lookup;
    game.prompt_set_text = &fake_prompt_set_text;
    game.picture_store = g_fake.store.data();
    game.create_texture = &fake_create_texture;
    game.make_dictionary = &fake_make_dictionary;
    game.add_texture = &fake_add_texture;
    game.register_dictionary = &fake_register_dictionary;
    game.key_exists = &fake_key_exists;
    game.slot_holders = &fake_slot_holders;
    game.remove_slot = &fake_remove_slot;
    game.release_texture = &fake_release_texture;
    game.alert_manager = &fake_alert_manager;
    game.alert_push = &fake_alert_push;
    game.alert_remove = &fake_alert_remove;
    game.alert_update = &fake_alert_update;
    game.text_exists = &fake_text_missing;
    game.pause_parse_array = &fake_pause_parse_array;
    game.pause_copy_element = &fake_pause_copy_element;
    game.pause_insert_after = &fake_pause_insert_after;
    game.pause_attach = &fake_pause_attach;
    game.pause_send = &fake_pause_send;
    game.pause_route = &fake_pause_route;
    game.pause_find_attribute = &fake_pause_find_attribute;
    game.settings_section_count = &fake_settings_count;
    game.settings_row_maker = &fake_settings_row_maker;
    game.settings_growth = &fake_settings_growth;
    game.settings_section_find = &fake_settings_section_find;
    game.settings_value_change = &fake_settings_value_change;
    game.settings_row_refresh = &fake_settings_row_refresh;
    game.settings_row_labels = &fake_settings_row_labels;
    game.phone_lock_object = &g_fake.lock_object;
    game.phone_lock = &fake_phone_lock;
    game.phone_unlock = &fake_phone_unlock;
    game.phone_notify_field = &fake_phone_notify_field;
    game.phone_notify_cleared = nullptr;
    game.phone_notify_appended = &fake_phone_notify_appended;
    game.phone_notify_removed = &fake_phone_notify_removed;
    game.phone_new = &fake_phone_new;
    game.phone_array_store = &fake_phone_array_store;
    game.phone_new_array = &fake_phone_new_array;
    return game;
}

void reset_fake()
{
    g_fake = Fake{};
    g_ps = PauseSettingsFake{};
}

// --- Fake prompt-manager script commands -----------------------------------

struct PromptCalls {
    int begin = 0;
    int set_type = 0;
    int control = 0;
    int standard = 0;
    int end = 0;
    int pressed_asks = 0;
    int deletes = 0;
};

PromptCalls g_prompts;
int32_t g_last_type = 0;
uint32_t g_last_action = 0u;

vise_status_t fake_prompt_begin(void*, NativeCallContext& ctx) noexcept
{
    ++g_prompts.begin;
    int32_t handle = 42;
    if (g_fake.own_prompt_handles) {
        handle = 1000 + g_prompts.begin;
        g_fake.live_prompts.push_back(handle);
    }
    ctx.set_return_i32(handle);
    return VISE_OK;
}

vise_status_t fake_prompt_set_type(void*, NativeCallContext& ctx) noexcept
{
    ++g_prompts.set_type;
    g_last_type = ctx.arg_i32(1);
    return VISE_OK;
}

vise_status_t fake_prompt_control(void*, NativeCallContext& ctx) noexcept
{
    ++g_prompts.control;
    g_last_action = static_cast<uint32_t>(ctx.arg_u64(1));
    return VISE_OK;
}

vise_status_t fake_prompt_standard(void*, NativeCallContext&) noexcept
{
    ++g_prompts.standard;
    return VISE_OK;
}

vise_status_t fake_prompt_end(void*, NativeCallContext&) noexcept
{
    ++g_prompts.end;
    return VISE_OK;
}

vise_status_t fake_prompt_pressed(void*, NativeCallContext& ctx) noexcept
{
    ++g_prompts.pressed_asks;
    if (g_fake.own_prompt_handles)
        g_fake.asked_prompts.push_back(ctx.arg_i32(0));
    const bool pressed = !g_fake.own_prompt_handles || fake_prompt_live(ctx.arg_i32(0));
    ctx.set_return_i32(pressed ? 1 : 0);
    return VISE_OK;
}

vise_status_t fake_prompt_delete(void*, NativeCallContext& ctx) noexcept
{
    ++g_prompts.deletes;
    if (g_fake.own_prompt_handles) {
        const int32_t handle = ctx.arg_i32(0);
        auto& live = g_fake.live_prompts;
        live.erase(std::remove(live.begin(), live.end(), handle), live.end());
        g_fake.deleted_prompts.push_back(handle);
    }
    return VISE_OK;
}

struct ClearCalls {
    int count = 0;
    int32_t type = 0;
    int32_t id = 0;
};
ClearCalls g_clears;

vise_status_t fake_clear_message(void*, NativeCallContext& ctx) noexcept
{
    ++g_clears.count;
    g_clears.type = ctx.arg_i32(0);
    g_clears.id = ctx.arg_i32(1);
    return VISE_OK;
}

bool register_fake_prompt_natives(NativeRegistry& registry)
{
    g_prompts = {};
    g_clears = {};
    return registry.register_native(gameui_prompt_register_begin_hash, &fake_prompt_begin) ==
               VISE_OK &&
           registry.register_native(gameui_prompt_set_type_hash, &fake_prompt_set_type) ==
               VISE_OK &&
           registry.register_native(gameui_prompt_set_control_action_hash,
                                    &fake_prompt_control) == VISE_OK &&
           registry.register_native(gameui_prompt_set_standard_mode_hash,
                                    &fake_prompt_standard) == VISE_OK &&
           registry.register_native(gameui_prompt_end_registration_hash, &fake_prompt_end) ==
               VISE_OK &&
           registry.register_native(gameui_prompt_is_just_pressed_hash,
                                    &fake_prompt_pressed) == VISE_OK &&
           registry.register_native(gameui_prompt_delete_hash, &fake_prompt_delete) == VISE_OK &&
           registry.register_native(gameui_clear_message_request_hash, &fake_clear_message) ==
               VISE_OK;
}

// --- Tests -----------------------------------------------------------------

bool test_tip_notice()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api && api->size == sizeof(vise_gameui_api_v1));
    CHECK(api->version == VISE_GAMEUI_API_VERSION);
    CHECK(api->available == 1u);

    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "Title", "A tip", 0u, 0.0f, nullptr, 0u,
                           &id) == VISE_OK);
    CHECK(id == 77u);
    CHECK(g_fake.posted.type == 4u);
    CHECK(g_fake.posted.size == 0x68u);
    CHECK(record_value<uint32_t>(0x48u) == 4u);
    CHECK(record_value<uint32_t>(0x34u) == 0xEDE11BCFu);
    CHECK(std::fabs(record_value<float>(0x4Cu) - 7.5f) < 0.001f);
    CHECK(record_string(0x60u) == "A tip");
    CHECK(g_fake.lock_depth == 0);
    return true;
}

bool test_card_notice()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CARD, "Card title", "Card line",
                           0x1122334455667788ull, 3.0f, nullptr, 0u, &id) == VISE_OK);
    CHECK(id == 77u);
    CHECK(g_fake.posted.type == 12u);
    CHECK(g_fake.posted.size == 0xC8u);
    CHECK(record_value<uint32_t>(0x34u) == 0x33104E7Cu);
    CHECK(std::fabs(record_value<float>(0x4Cu) - 3.0f) < 0.001f);
    CHECK(record_value<uint64_t>(0x58u) == 0x1122334455667788ull);
    CHECK(record_string(0x98u) == "Card title");
    CHECK(record_string(0xA8u) == "Card line");
    return true;
}

bool test_banner_and_big()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_BANNER, "Banner", "", 0u, 0.0f, nullptr, 0u,
                           &id) == VISE_OK);
    CHECK(g_fake.posted.type == 0u);
    CHECK(g_fake.posted.size == 0xD8u);
    CHECK(record_string(0xD0u) == "Banner");

    reset_fake();
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_BIG, "Headline", "Details", 0u,
                           0.0f, nullptr, 0u, &id) == VISE_OK);
    CHECK(g_fake.posted.type == 1u);
    CHECK(g_fake.posted.size == 0x70u);
    CHECK(record_string(0x60u) == "Headline");
    CHECK(record_string(0x58u) == "Details");
    return true;
}

bool test_choice_and_stubs()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 1u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Choice", "Body", 0u, 0.0f,
                           nullptr, 0u, &id) == VISE_OK);
    CHECK(id == 77u);
    CHECK(g_fake.posted.type == 7u);
    CHECK(g_fake.posted.size == 0xF8u);
    CHECK(record_value<uint32_t>(0x34u) == 0xF77A5ECEu);
    CHECK(record_string(0x60u) == "Choice");
    CHECK(record_string(0x70u) == "Body");

    // Type 2 is refused by the title's filter; raw types 5/9/10/13 have no maker.
    CHECK(api->hud_show(api->ctx, 2, "No", "No", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(api->hud_show(api->ctx, 5, "No", "No", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_ERR_NOT_SUPPORTED);

    // No prompt natives here, so a group has nothing to show.
    CHECK(api->group_show(api->ctx, "Heading", nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->group_close(api->ctx, id) == VISE_ERR_NOT_FOUND);
    const char* page_button[] = {"OK"};
    uint64_t page_handle = 0u;
    CHECK(api->page_show(api->ctx, "head", "body", page_button, 1u, 0u, 0u,
                         &page_handle) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->page_close(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_app_add(api->ctx, "app", "label", 0u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_app_remove(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_reminder_add(api->ctx, "r", "b", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_message_send(api->ctx, "t", "b", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_feed_post(api->ctx, "t", "b", 0u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_wallpaper_set(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_picture_set(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    // The game save API is not wrapped here.
    uint64_t save_generation = 0u;
    uint32_t save_size = 0u;
    int32_t save_present = 0;
    char save_out[8] = {};
    CHECK(api->save_data_get(api->ctx, nullptr, &save_generation, save_out, sizeof(save_out),
                             &save_size, &save_present) == VISE_ERR_INVALID_ARG);
    CHECK(api->save_data_get(api->ctx, "Stats", &save_generation, save_out, sizeof(save_out),
                             &save_size, &save_present) == VISE_ERR_UNAVAILABLE);
    CHECK(api->save_data_set(api->ctx, "Stats", 0u, "x", 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->pause_row_add(api->ctx, "row", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->pause_row_remove(api->ctx, 77u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->settings_section_add(api->ctx, "sec", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->settings_section_remove(api->ctx, 77u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->settings_row_add(api->ctx, 1u, "row", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->settings_row_remove(api->ctx, 77u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->radio_station_add(api->ctx, "station", 1u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->radio_station_remove(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->radio_tile_set(api->ctx, 1u, 1u) == VISE_ERR_NOT_SUPPORTED);
    return true;
}

bool test_thread_gate()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;
    g_fake.thread_ok = false;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_ERR_UNAVAILABLE);
    CHECK(g_fake.posted.manager == nullptr);
    return true;
}

bool test_prompt()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{}; configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);

    uint32_t id = 0u;
    CHECK(api->prompt_show(api->ctx, "Search the crate", &id) == VISE_OK);
    CHECK(id == 42u);
    CHECK(g_prompts.begin == 1);
    CHECK(g_prompts.set_type == 2);
    CHECK(g_prompts.control == 1);
    CHECK(g_last_action == gameui_prompt_control_action);
    CHECK(g_prompts.standard == 1);
    CHECK(g_prompts.end == 1);
    CHECK(g_fake.prompt_handle == 42);
    CHECK(g_fake.prompt_text == "Search the crate");

    int32_t pressed = 0;
    CHECK(api->prompt_pressed(api->ctx, id, &pressed) == VISE_OK);
    CHECK(pressed == 1);
    CHECK(g_prompts.pressed_asks == 1);

    CHECK(api->prompt_hide(api->ctx, id) == VISE_OK);
    CHECK(g_prompts.deletes == 1);
    CHECK(api->prompt_pressed(api->ctx, id, &pressed) == VISE_ERR_NOT_FOUND);
    return true;
}

bool test_prompt_action_and_picture_source()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    CHECK(registry.register_native(gameui_prompt_is_valid_hash,
        [](void*, NativeCallContext& call) noexcept -> vise_status_t {
            call.set_return_i32(fake_prompt_live(call.arg_i32(0)) ? 1 : 0); return VISE_OK;
        }) == VISE_OK);
    GameUiRuntime runtime{}; configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0;
    CHECK(api->prompt_show_for && api->prompt_shown && api->picture_key && api->picture_source);
    CHECK(api->prompt_show_for(api->ctx, "Other button", 0x12345678, &id) == VISE_OK);
    CHECK(id == 42 && g_last_action == 0x12345678 && g_fake.prompt_text == "Other button");
    int32_t shown = 0;
    CHECK(api->prompt_shown(api->ctx, id, &shown) == VISE_OK && shown == 1);
    CHECK(api->prompt_shown(api->ctx, 0, &shown) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_show_for(api->ctx, "bad action", 0, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_show_for(api->ctx, nullptr, 1, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_show_for(api->ctx, "missing output", 1, nullptr) == VISE_ERR_INVALID_ARG);
    g_fake.script_ok = false;
    CHECK(api->prompt_show_for(api->ctx, "off thread", 1, &id) == VISE_ERR_UNAVAILABLE);
    CHECK(api->prompt_shown(api->ctx, 42, &shown) == VISE_ERR_UNAVAILABLE && shown == 0);
    g_fake.script_ok = true;
    const uint64_t key = api->picture_key(api->ctx, "Custom");
    CHECK(key != 0 && key == api->picture_key(api->ctx, "custom"));
    char path[32]{};
    CHECK(api->picture_source(api->ctx, key, path, sizeof(path)) == VISE_ERR_NOT_SUPPORTED);
    runtime.pictures[0].key = key; runtime.pictures[0].path = "picture.png";
    CHECK(api->picture_source(api->ctx, key, path, sizeof(path)) == VISE_OK && std::strcmp(path, "picture.png") == 0);
    CHECK(api->picture_source(api->ctx, key, path, 1) == VISE_ERR_INVALID_ARG && path[0] == 0);
    CHECK(api->picture_source(api->ctx, key, nullptr, 0) == VISE_ERR_INVALID_ARG);
    return true;
}

bool test_prompt_without_natives()
{
    reset_fake();
    g_prompts = {};
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.prompt_ready = false;
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;
    CHECK(api->prompt_show(api->ctx, "No natives", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(g_prompts.begin == 0);
    return true;
}

bool test_notice_refusal_frees()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    g_fake.fault_in_post = true; // post returns 0, as a refused message does
    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TOAST, "", "Toast", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_ERR_INTERNAL);
    CHECK(g_fake.lock_depth == 0);
    return true;
}

bool test_raw_types()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;

    CHECK(api->hud_show(api->ctx, 3, "Bar", "Green", 0u, 0.0f, nullptr, 0u, &id) == VISE_OK);
    CHECK(g_fake.posted.type == 3u);
    CHECK(g_fake.posted.size == 0x80u);
    CHECK(record_string(0x60u) == "Green");

    reset_fake();
    CHECK(api->hud_show(api->ctx, 6, "", "Pink line", 0u, 0.0f, nullptr, 0u, &id) == VISE_OK);
    CHECK(g_fake.posted.type == 6u);
    CHECK(g_fake.posted.size == 0x70u);
    CHECK(record_string(0x60u) == "Pink line");

    reset_fake();
    CHECK(api->hud_show(api->ctx, 8, "First", "Second", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_OK);
    CHECK(g_fake.posted.type == 8u);
    CHECK(g_fake.posted.size == 0x88u);
    CHECK(record_string(0x58u) == "First");
    CHECK(record_string(0x60u) == "Second");
    return true;
}

bool test_choice_answers()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{}; configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);

    const char* answers[] = {"Yes", "No"};
    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Continue?", "Pick one", 0u,
                           0.0f, answers, 2u, &id) == VISE_OK);
    CHECK(id == 77u);
    CHECK(g_prompts.begin == 2);
    CHECK(g_fake.prompt_text == "No");

    int32_t answer = 0;
    CHECK(api->hud_poll(api->ctx, id, &answer) == VISE_OK);
    CHECK(answer == 1);
    CHECK(g_prompts.deletes == 2);
    CHECK(api->hud_poll(api->ctx, id, &answer) == VISE_OK);
    CHECK(answer == 0);
    return true;
}

// The title ends most notices by itself and never says so, so a script that
// posts many of them fills the tracking table. Later notices must still be
// cancellable and a later choice must still have its answers read; a choice
// that still waits for its answer must never be the one that gives way.
bool test_notice_table_reuses_oldest()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{}; configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);

    // Forty tips, none cancelled: eight more than the table holds.
    uint32_t id = 0u;
    for (uint32_t i = 0u; i < 40u; ++i) {
        g_fake.next_id = 100u + i;
        CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "A tip", 0u, 0.0f, nullptr,
                               0u, &id) == VISE_OK);
        CHECK(id == 100u + i);
    }
    // The newest is taken down through the title's clear request...
    CHECK(api->notice_cancel(api->ctx, 139u) == VISE_OK);
    CHECK(g_clears.count == 1 && g_clears.type == 4 && g_clears.id == 139);
    // ...and so is the oldest one still tracked; the eight before it gave way.
    CHECK(api->notice_cancel(api->ctx, 108u) == VISE_OK);
    CHECK(g_clears.count == 2 && g_clears.id == 108);
    CHECK(api->notice_cancel(api->ctx, 107u) == VISE_ERR_NOT_FOUND);
    CHECK(api->notice_cancel(api->ctx, 100u) == VISE_ERR_NOT_FOUND);
    CHECK(g_clears.count == 2);

    // A choice posted into a full table keeps its answer prompts and has them read.
    for (uint32_t i = 0u; i < 2u; ++i) {
        g_fake.next_id = 140u + i;
        CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "A tip", 0u, 0.0f, nullptr,
                               0u, &id) == VISE_OK);
    }
    const char* answers[] = {"Yes", "No"};
    g_fake.next_id = 200u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Continue?", "Pick one", 0u,
                           0.0f, answers, 2u, &id) == VISE_OK);
    CHECK(id == 200u);
    CHECK(g_prompts.deletes == 0);

    // Forty more tips: plain notices give way, the choice never does.
    for (uint32_t i = 0u; i < 40u; ++i) {
        g_fake.next_id = 300u + i;
        CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "A tip", 0u, 0.0f, nullptr,
                               0u, &id) == VISE_OK);
    }
    CHECK(g_prompts.deletes == 0);
    int32_t answer = 0;
    CHECK(api->hud_poll(api->ctx, 200u, &answer) == VISE_OK);
    CHECK(answer == 1);
    CHECK(g_prompts.deletes == 2);

    // A table of nothing but choices that still wait for an answer: none of
    // them gives way, so none loses its answer prompts to a later notice.
    reset_fake();
    NativeRegistry choices_registry;
    CHECK(register_fake_prompt_natives(choices_registry));
    // Every prompt has its own handle here (1001, 1002, ... in the order made),
    // so the checks see whose prompts are deleted and whose still answer.
    g_fake.own_prompt_handles = true;
    GameUiRuntime choices{}; configure_runtime(choices, &choices_registry);
    const auto* choices_api = make_game_ui_api(choices);
    for (uint32_t i = 0u; i < 32u; ++i) {
        g_fake.next_id = 500u + i;
        CHECK(choices_api->notice_show(choices_api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Continue?",
                                       "Pick one", 0u, 0.0f, answers, 2u, &id) == VISE_OK);
    }
    CHECK(g_prompts.deletes == 0);
    CHECK(g_fake.live_prompts.size() == 64u);
    // A tip posted now is shown but not remembered, and no prompt is deleted for it.
    g_fake.next_id = 600u;
    CHECK(choices_api->notice_show(choices_api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "A tip", 0u, 0.0f,
                                   nullptr, 0u, &id) == VISE_OK);
    CHECK(id == 600u);
    CHECK(g_prompts.deletes == 0);
    CHECK(choices_api->notice_cancel(choices_api->ctx, 600u) == VISE_ERR_NOT_FOUND);
    // A 33rd choice is shown without answers: its own two prompts are deleted.
    g_fake.next_id = 601u;
    CHECK(choices_api->notice_show(choices_api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Continue?",
                                   "Pick one", 0u, 0.0f, answers, 2u, &id) == VISE_OK);
    CHECK(g_prompts.deletes == 2);
    CHECK(g_fake.deleted_prompts == std::vector<int32_t>({1065, 1066}));
    CHECK(g_fake.live_prompts.size() == 64u);
    CHECK(choices_api->hud_poll(choices_api->ctx, 601u, &answer) == VISE_ERR_NOT_FOUND);
    // The oldest choice still has its answer read, from its own prompts only;
    // once answered it holds no prompts, so the next notice takes its place.
    g_fake.asked_prompts.clear();
    CHECK(choices_api->hud_poll(choices_api->ctx, 500u, &answer) == VISE_OK);
    CHECK(answer == 1);
    CHECK(!g_fake.asked_prompts.empty());
    for (const int32_t asked : g_fake.asked_prompts)
        CHECK(asked == 1001 || asked == 1002);
    CHECK(g_prompts.deletes == 4);
    CHECK(g_fake.deleted_prompts == std::vector<int32_t>({1065, 1066, 1001, 1002}));
    g_fake.next_id = 602u;
    CHECK(choices_api->notice_show(choices_api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "A tip", 0u, 0.0f,
                                   nullptr, 0u, &id) == VISE_OK);
    CHECK(g_prompts.deletes == 4);
    CHECK(choices_api->hud_poll(choices_api->ctx, 500u, &answer) == VISE_ERR_NOT_FOUND);
    g_fake.asked_prompts.clear();
    CHECK(choices_api->hud_poll(choices_api->ctx, 501u, &answer) == VISE_OK);
    CHECK(answer == 1);
    CHECK(!g_fake.asked_prompts.empty());
    for (const int32_t asked : g_fake.asked_prompts)
        CHECK(asked == 1003 || asked == 1004);
    CHECK(g_fake.deleted_prompts == std::vector<int32_t>({1065, 1066, 1001, 1002, 1003, 1004}));
    g_clears = {};
    CHECK(choices_api->notice_cancel(choices_api->ctx, 602u) == VISE_OK);
    CHECK(g_clears.count == 1 && g_clears.type == 4 && g_clears.id == 602);
    return true;
}

bool test_group_prompts()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{}; configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);

    const char* choices[] = {"Say hello", "Pop the hood"};
    uint32_t id = 0u;
    CHECK(api->group_show(api->ctx, "Larp", choices, 2u, &id) == VISE_OK);
    CHECK(id >= 0x40000001u);
    CHECK(g_prompts.begin == 2);
    CHECK(g_last_action == gameui_group_control_actions[1]);
    CHECK(g_fake.prompt_text == "Larp Pop the hood");

    int32_t choice = 0;
    CHECK(api->group_poll(api->ctx, id, &choice) == VISE_OK);
    CHECK(choice == 1);
    CHECK(api->group_poll(api->ctx, id, &choice) == VISE_ERR_NOT_FOUND);
    return true;
}

bool test_picture_gate()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    const auto cwd_u8 = std::filesystem::current_path().u8string();
    runtime.scripts_dir.assign(cwd_u8.begin(), cwd_u8.end());

    const auto image = std::filesystem::current_path() / "vise_game_ui_test.png";
    {
        std::ofstream out(image, std::ios::binary);
        out << "not a real png, only the gate is tested";
    }

    uint64_t key = 1u;
    CHECK(api->picture_load(api->ctx, "vise_game_ui_test.png", "test", &key) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(key == 0u);
    CHECK(api->picture_load(api->ctx, "../outside.png", "test", &key) == VISE_ERR_INVALID_ARG);
    CHECK(api->picture_load(api->ctx, "vise_game_ui_test.txt", "test", &key) ==
          VISE_ERR_INVALID_ARG);

    std::error_code ec;
    std::filesystem::remove(image, ec);
    return true;
}

bool test_picture_key()
{
    CHECK(game_ui_picture_key("loading_screen_01") == 0x4139DEC467B6636Bull);
    CHECK(game_ui_picture_key("larp_test") == 0x816FDEA548FC0DDBull);
    CHECK(game_ui_picture_key("app_icon_settings") == 0x6FC7906F07CE87BAull);
    CHECK(game_ui_picture_key("Phone_Home_Background_01") == 0xC58E8A5D46542B25ull);
    return true;
}

bool test_picture_rgba()
{
    g_fake = {};
    g_fake.replace_pictures = true;
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));
    const auto* api = make_game_ui_api(runtime);

    const std::array<uint8_t, 8> pixels{0, 1, 2, 255, 4, 5, 6, 127};
    uint64_t key = 123u;
    const auto rgba = [&](const char* name, uint32_t w, uint32_t h, std::size_t len) {
        return api->picture_rgba(api->ctx, name, w, h, pixels.data(), len, &key);
    };
    CHECK(rgba("chart", 1, 2, 8) == VISE_ERR_NOT_SUPPORTED && key == 0u);
    runtime.picture_ready = true;
    CHECK(rgba("", 1, 2, 8) == VISE_ERR_INVALID_ARG);
    CHECK(rgba("chart", 0, 2, 8) == VISE_ERR_INVALID_ARG);
    CHECK(rgba("chart", 1, 4097, 8) == VISE_ERR_INVALID_ARG);
    CHECK(rgba("chart", UINT32_MAX, UINT32_MAX, SIZE_MAX) == VISE_ERR_INVALID_ARG);
    CHECK(rgba("chart", 1, 2, 7) == VISE_ERR_INVALID_ARG);
    CHECK(api->picture_rgba(api->ctx, "chart", 1, 2, nullptr, 8, &key) == VISE_ERR_INVALID_ARG);
    CHECK(g_fake.create_calls == 0 && key == 0u);

    CHECK(rgba("chart", 1, 2, 8) == VISE_OK);
    const auto chart = key;
    CHECK(chart == game_ui_picture_key("chart"));
    CHECK(g_fake.uploaded_pixels == pixels && g_fake.uploaded_size == 8u);
    CHECK(g_fake.lock_depth == 0);
    CHECK(rgba("CHART", 1, 2, 8) == VISE_ERR_INVALID_ARG);

    g_fake.refuse_texture = true;
    auto* const old_texture = g_fake.dictionary_texture;
    CHECK(rgba("chart", 1, 1, 4) == VISE_ERR_INTERNAL && key == 0u);
    CHECK(g_fake.dictionary_texture == old_texture && runtime.pictures[0].height == 2u);
    CHECK(g_fake.texture_release_calls == 0);
    g_fake.refuse_texture = false;

    for (int frame = 0; frame < 60; ++frame) {
        CHECK(rgba("chart", 1, 1, 4) == VISE_OK && key == chart);
        CHECK(g_fake.register_calls == 1 && g_fake.remove_calls == 0);
        CHECK(g_fake.texture_release_calls == frame + 1);
        CHECK(runtime.pictures[0].height == 1u && runtime.pictures[0].texture == g_fake.dictionary_texture);
    }
    g_fake.slot_holders_return = 2;
    CHECK(api->picture_release(api->ctx, chart) == VISE_ERR_UNAVAILABLE);
    g_fake.slot_holders_return = 1;
    CHECK(api->picture_release(api->ctx, chart) == VISE_OK);
    CHECK(api->picture_release(api->ctx, chart) == VISE_ERR_NOT_FOUND);
    CHECK(g_fake.remove_calls == 1);
    CHECK(rgba("chart", 1, 2, 8) == VISE_OK && key == chart);
    game_ui_shutdown(runtime);
    CHECK(api->picture_release(api->ctx, chart) == VISE_ERR_NOT_SUPPORTED);
    CHECK(g_fake.remove_calls == 1);
    return true;
}

// Every slot of the picture table takes a picture, the image hooks answer the
// last slot, and a release makes room for the next picture.
bool test_picture_table_holds_64()
{
    reset_fake();
    g_fake.replace_pictures = true;
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.picture_ready = true;
    runtime.image_base = 0x140000000ull;
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));
    const auto* api = make_game_ui_api(runtime);

    CHECK(runtime.pictures.size() == 64u);
    const std::array<uint8_t, 8> pixels{10, 20, 30, 255, 40, 50, 60, 255};
    std::vector<uint64_t> keys;
    for (std::size_t i = 0u; i < runtime.pictures.size(); ++i) {
        const std::string name = "icon_" + std::to_string(i);
        const uint32_t height = i + 1u == runtime.pictures.size() ? 2u : 1u;
        uint64_t key = 0u;
        CHECK(api->picture_rgba(api->ctx, name.c_str(), 1u, height, pixels.data(),
                                4u * height, &key) == VISE_OK);
        CHECK(key == game_ui_picture_key(name.c_str()) && runtime.pictures[i].key == key);
        keys.push_back(key);
    }
    uint64_t extra = 0xDEADBEEFu; // the refused call must clear it
    CHECK(api->picture_rgba(api->ctx, "icon_extra", 1u, 1u, pixels.data(), 4u, &extra) ==
          VISE_ERR_OUT_OF_MEMORY);
    CHECK(extra == 0u);

    // The image hooks find the picture in the last slot.
    game_ui_set_override_ready(runtime, true);
    uint64_t reference[2] = {0u, keys.back()};
    CHECK(game_ui_picture_ready(reference) == 1u);
    float size[2] = {};
    game_ui_picture_size(size, keys.back());
    CHECK(size[0] == 1.0f && size[1] == 2.0f);
    game_ui_set_override_ready(runtime, false);

    // A release makes room, and the next picture takes the freed slot.
    CHECK(api->picture_release(api->ctx, keys[40]) == VISE_OK);
    CHECK(api->picture_rgba(api->ctx, "icon_extra", 1u, 1u, pixels.data(), 4u, &extra) ==
          VISE_OK);
    CHECK(extra == game_ui_picture_key("icon_extra") && runtime.pictures[40].key == extra);
    game_ui_shutdown(runtime);
    return true;
}

#ifdef _WIN32
bool test_picture_insertion()
{
    reset_fake();
    const unsigned char png[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00,
        0x00, 0x72, 0xB6, 0x0D, 0x24, 0x00, 0x00, 0x00, 0x12, 0x49, 0x44, 0x41, 0x54, 0x78,
        0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0, 0x1F, 0x0C, 0x81, 0x34, 0x18, 0x00, 0x00, 0x49,
        0xC8, 0x09, 0xF7, 0xF9, 0xAB, 0xB6, 0x0D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E,
        0x44, 0xAE, 0x42, 0x60, 0x82};
    const auto image = std::filesystem::current_path() / "vise_game_ui_quadrants.png";
    {
        std::ofstream out(image, std::ios::binary);
        out.write(reinterpret_cast<const char*>(png), sizeof(png));
    }

    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.picture_ready = true;
    runtime.image_base = 0x140000000ull;
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));
    const auto cwd_u8 = std::filesystem::current_path().u8string();
    runtime.scripts_dir.assign(cwd_u8.begin(), cwd_u8.end());

    const auto* api = make_game_ui_api(runtime);
    uint64_t key = 0u;
    CHECK(api->picture_load(api->ctx, "vise_game_ui_quadrants.png", "vise_test_quadrants",
                            &key) == VISE_OK);
    CHECK(key == game_ui_picture_key("vise_test_quadrants"));
    CHECK(g_fake.create_calls == 1);
    CHECK(g_fake.register_calls == 1);
    // 2x2 RGBA8, and every byte the game reads past the known fields is zero:
    // left unwritten, +0xD bit 1 makes the game refuse the texture.
    CHECK(g_fake.texture_desc[0] == 2u && g_fake.texture_desc[2] == 2u);
    CHECK(g_fake.texture_desc[7] == 0x1Cu);
    for (std::size_t at = 0xBu; at < g_fake.texture_desc.size(); ++at)
        CHECK(g_fake.texture_desc[at] == 0u);

    uint64_t again = 0u;
    CHECK(api->picture_load(api->ctx, "vise_game_ui_quadrants.png", "vise_test_quadrants",
                            &again) == VISE_OK);
    CHECK(again == key);
    CHECK(g_fake.create_calls == 1); // cached by path + key

    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CARD, "Quadrants", "RGBA", key, 5.0f,
                           nullptr, 0u, &id) == VISE_OK);
    CHECK(record_value<uint64_t>(0x58u) == 0u);
    CHECK(record_value<uint64_t>(0x60u) == key);
    CHECK(record_value<uint32_t>(0x68u) == joaat("vise_test_quadrants"));

    const uint64_t asset_key = 0x1234567890ABCDEFull;
    CHECK(api->picture_bind(api->ctx, asset_key, key) == VISE_OK);
    CHECK(api->picture_bind(api->ctx, asset_key, 0u) == VISE_OK); // unbind
    CHECK(api->picture_bind(api->ctx, asset_key, 0u) == VISE_ERR_NOT_FOUND);
    CHECK(api->picture_bind(api->ctx, asset_key, key) == VISE_OK);
    game_ui_set_override_ready(runtime, true);
    uint64_t reference[2] = {0u, asset_key};
    CHECK(game_ui_picture_ready(reference) == 1u);
    float size[3] = {0.0f, 0.0f, 17.0f};
    game_ui_picture_size(size, asset_key);
    CHECK(size[0] == 2.0f && size[1] == 2.0f && size[2] == 17.0f);

    struct ImageLookup {
        uint32_t flags = 0u;
        uint64_t key = 0u;
        uint32_t hash = 0u;
        bool aligned = false;
        std::array<float, 4> rectangle{};
        int calls = 0;
        int image_reference = 0;
    } lookup;
    runtime.game.store_picture = [](void* renderer, uint32_t flags, uint64_t lookup_key,
                                    uint32_t hash, const void* rect) -> void* {
        auto& args = *static_cast<ImageLookup*>(renderer);
        args.flags = flags;
        args.key = lookup_key;
        args.hash = hash;
        args.aligned = (reinterpret_cast<uintptr_t>(rect) % 16u) == 0u;
        std::memcpy(args.rectangle.data(), rect, sizeof(args.rectangle));
        ++args.calls;
        return &args.image_reference;
    };
    void* context[4] = {nullptr, nullptr, nullptr, &lookup};
    uint32_t data[5] = {0u, 0u, 0u, 0u, 0x81u};
    std::array<float, 4> rectangle = {1.0f, 2.0f, 128.0f, 128.0f};
    CHECK(game_ui_asset_override(context, data, asset_key, rectangle.data()) ==
          &lookup.image_reference);
    CHECK(lookup.calls == 1 && lookup.flags == 0x81u && lookup.key == key &&
          lookup.hash == joaat("vise_test_quadrants") && lookup.aligned &&
          lookup.rectangle == rectangle);
    CHECK(game_ui_asset_override(context, data, 0u, rectangle.data()) == nullptr);
    CHECK(lookup.calls == 1);

    // A portrait wallpaper (512x1024) and the picture_load side limit stay on
    // the override. One pixel past 2048 falls through to the title asset.
    runtime.pictures[0].width = 512u;
    runtime.pictures[0].height = 1024u;
    float portrait[2] = {};
    game_ui_picture_size(portrait, asset_key);
    CHECK(portrait[0] == 512.0f && portrait[1] == 1024.0f);
    CHECK(game_ui_asset_override(context, data, asset_key, rectangle.data()) ==
          &lookup.image_reference);
    CHECK(lookup.calls == 2);
    runtime.pictures[0].width = picture_override_max_side;
    runtime.pictures[0].height = 1024u;
    CHECK(game_ui_asset_override(context, data, asset_key, rectangle.data()) ==
          &lookup.image_reference);
    CHECK(lookup.calls == 3);
    runtime.pictures[0].height = picture_override_max_side + 1u;
    const int calls_before_skip = lookup.calls;
    CHECK(game_ui_asset_override(context, data, asset_key, rectangle.data()) == nullptr);
    CHECK(lookup.calls == calls_before_skip);
    runtime.pictures[0].width = 2u;
    runtime.pictures[0].height = 2u;
    game_ui_set_override_ready(runtime, false);

    CHECK(api->picture_release(api->ctx, key) == VISE_OK);
    CHECK(g_fake.remove_calls == 1);
    CHECK(g_fake.dict_dtor_calls == 1);
    CHECK(api->picture_release(api->ctx, key) == VISE_ERR_NOT_FOUND);

    g_fake.key_exists = true;
    uint64_t collision = 0u;
    CHECK(api->picture_load(api->ctx, "vise_game_ui_quadrants.png", "vise_test_other",
                            &collision) == VISE_ERR_INVALID_ARG);
    CHECK(g_fake.create_calls == 1);

    std::error_code ec;
    std::filesystem::remove(image, ec);
    return true;
}
#endif

#ifdef _WIN32
// The game's archives as the atlas build sees them: a name, one entry, its bytes.
struct FakeArchive {
    std::string name;
    std::string entry;
    std::vector<uint8_t> bytes;
    int opens = 0;
    std::size_t at = 0;
    bool ready = true;  // false: the game has not finished opening it
    bool listed = true; // in the game's archive table (still open)
    bool named = true;  // false: the game can't find its file by name, only by place
    int tries = 0;      // opens asked for, found or not
};

struct FakeArchives {
    std::vector<FakeArchive> list;
    int walks = 0;
    std::vector<std::string> logs;
} g_archives;

bool fake_archive_at(void*, uint32_t index, void** out)
{
    if (index == 0u)
        ++g_archives.walks;
    if (index >= g_archives.list.size())
        return false;
    *out = &g_archives.list[index];
    return true;
}

const char* fake_archive_name(void*, void* archive)
{
    return static_cast<FakeArchive*>(archive)->name.c_str();
}

int64_t fake_archive_open(void*, void* archive, const char* entry)
{
    auto& file = *static_cast<FakeArchive*>(archive);
    ++file.tries;
    if (!file.ready || !file.named || file.entry != entry)
        return -1;
    ++file.opens;
    file.at = 0;
    return 7;
}

int64_t fake_archive_size(void*, void* archive, int64_t)
{
    return static_cast<int64_t>(static_cast<FakeArchive*>(archive)->bytes.size());
}

int32_t fake_archive_read(void*, void* archive, int64_t, void* buffer, int32_t count)
{
    auto& file = *static_cast<FakeArchive*>(archive);
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(count), file.bytes.size() - file.at);
    std::memcpy(buffer, file.bytes.data() + file.at, n);
    file.at += n;
    return static_cast<int32_t>(n);
}

bool fake_archive_close(void*, void*, int64_t)
{
    return true;
}

bool fake_archive_listed(void*, void* archive)
{
    return static_cast<FakeArchive*>(archive)->listed;
}

int64_t fake_archive_count(void*, void*)
{
    return 1;
}

int64_t fake_archive_open_index(void*, void* archive, uint32_t index)
{
    auto& file = *static_cast<FakeArchive*>(archive);
    if (!file.ready || index != 0u)
        return -1;
    ++file.opens;
    file.at = 0;
    return 7;
}

void capture_log(void*, const char* text) noexcept
{
    g_archives.logs.emplace_back(text);
}

void setup_atlas_runtime(GameUiRuntime& runtime, bool with_fontlib)
{
    configure_runtime(runtime, nullptr);
    runtime.log = &capture_log;
    runtime.picture_ready = true;
    runtime.image_base = 0x140000000ull;
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));
    g_archives = {};
    g_archives.list.push_back({"common.rpf", "other.gfx", {1u, 2u}});
    if (with_fontlib) {
        g_archives.list.push_back({"data.rpf/data/ui/scaleform/scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx",
                                   gfx_test::font_file({"gta_art_deco_regular", "gta_art_deco_bold",
                                                        "gta_art_deco_condensed_bold",
                                                        "gta_art_deco_condensed_heavy"})});
    }
    g_archives.list.push_back({"data.rpf/data/ui/scaleform/scaleform_platform_xbsx.rpf", "input_icons.gfx",
                               gfx_test::icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}})});
    runtime.archives.archive_at = &fake_archive_at;
    runtime.archives.archive_name = &fake_archive_name;
    runtime.archives.open = &fake_archive_open;
    runtime.archives.size = &fake_archive_size;
    runtime.archives.read = &fake_archive_read;
    runtime.archives.close = &fake_archive_close;
    runtime.archives.listed = &fake_archive_listed;
    runtime.archives.file_count = &fake_archive_count;
    runtime.archives.open_index = &fake_archive_open_index;
    runtime.archives_ready = true;
    runtime.atlas_draw_inline = true;
}

std::size_t logs_starting(const char* prefix)
{
    return static_cast<std::size_t>(std::count_if(g_archives.logs.begin(), g_archives.logs.end(),
        [prefix](const std::string& line) { return line.rfind(prefix, 0) == 0; }));
}

bool test_atlas_one_build_per_session()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas == nullptr && why != nullptr && std::string_view(why) == "building");
    CHECK(g_fake.create_calls == 0);

    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && why == nullptr);
    CHECK(atlas->key == game_ui_picture_key("vise_ui_kit_game_atlas"));
    CHECK(atlas->texture_hash == joaat("vise_ui_kit_game_atlas"));
    CHECK(atlas->width == 2048u && atlas->height == 256u);
    CHECK(atlas->font_count == 8u);
    CHECK(std::string_view(atlas->fonts[0].face) == "plain" && atlas->fonts[0].size == 30u);
    CHECK(std::string_view(atlas->fonts[7].face) == "heavy" && atlas->fonts[7].size == 60u);
    CHECK(atlas->fonts[0].glyph_count == 1u && atlas->fonts[0].glyphs[0].code == 72u);
    CHECK(atlas->fonts[0].pad == 2);
    CHECK(atlas->shape_count == 15u && std::string_view(atlas->shapes[0].name) == "white");
    CHECK(atlas->icon_count == 5u);
    bool has_btn_a = false;
    for (uint32_t i = 0; i < atlas->icon_count; ++i) {
        if (std::string_view(atlas->icons[i].name) == "btn_a")
            has_btn_a = atlas->icons[i].w == 13u && atlas->icons[i].h == 13u;
    }
    CHECK(has_btn_a);
    CHECK(g_fake.create_calls == 1 && g_fake.register_calls == 1);
    CHECK(logs_starting("game ui atlas: built") == 1u);
    CHECK(runtime.game_atlas.overlay_stores == 1u);

    const vise_gameui_atlas* again = nullptr;
    CHECK(api->game_atlas(api->ctx, &again, &why) == VISE_OK);
    CHECK(again == atlas && why == nullptr);
    CHECK(g_fake.create_calls == 1);
    CHECK(g_archives.list[1].opens == 1 && g_archives.list[2].opens == 1);
    CHECK(logs_starting("game ui atlas: built") == 1u);

    // The kit's atlas is not a script's to release.
    CHECK(api->picture_release(api->ctx, atlas->key) == VISE_ERR_INVALID_ARG);
    CHECK(g_fake.remove_calls == 0);
    game_ui_shutdown(runtime);
    return true;
}

bool test_atlas_waits_when_the_overlay_cannot_keep_it()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    runtime.overlay_game_atlas_store = [](const uint8_t*, uint32_t, uint32_t) noexcept -> bool {
        return false;
    };
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_UNAVAILABLE);
    CHECK(why != nullptr && std::string_view(why) == "the overlay has not kept the atlas yet");
    CHECK(runtime.game_atlas.overlay_stores == 0u);
    CHECK(!runtime.game_atlas.atlas.rgba.empty());
    runtime.overlay_game_atlas_store = [](const uint8_t* rgba, uint32_t width, uint32_t height) noexcept -> bool {
        return rgba != nullptr && width == 2048u && height == 256u;
    };
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr);
    CHECK(runtime.game_atlas.overlay_stores == 1u);
    CHECK(runtime.game_atlas.atlas.rgba.capacity() == 0u);
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(runtime.game_atlas.overlay_stores == 1u);
    game_ui_shutdown(runtime);
    return true;
}

// The game can refuse a picture (it has no memory for a texture that size):
// the log says which step it refused, and for what size.
bool test_atlas_says_what_the_game_refused()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    g_fake.refuse_texture = true;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas == nullptr && why != nullptr && std::string_view(why) == "building");
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_INTERNAL);
    CHECK(atlas == nullptr && why != nullptr);
    CHECK(g_fake.create_calls == 1 && g_fake.register_calls == 0);
    CHECK(logs_starting("game ui picture: the game made no texture for 'vise_ui_kit_game_atlas' "
                        "(2048x256)") == 1u);
    CHECK(logs_starting("game ui atlas: not built") == 1u);
    game_ui_shutdown(runtime);
    return true;
}

// A full picture table or a store not ready yet are waited out: the drawn
// atlas is kept and added on a later call.
bool test_atlas_waits_for_room_and_the_store()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (std::size_t i = 0; i < runtime.pictures.size(); ++i)
        runtime.pictures[i].key = 0x1000u + i;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK); // drawn
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_UNAVAILABLE);
    CHECK(atlas == nullptr && why != nullptr &&
          std::string_view(why) == "no free picture slot for the atlas yet");
    CHECK(g_fake.create_calls == 0);
    runtime.pictures[3].key = 0u; // a script released one

    // The store without its final vtable yet: wait for it too.
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    const uint64_t early = vtable + 8u;
    std::memcpy(g_fake.store.data(), &early, sizeof(early));
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_UNAVAILABLE);
    CHECK(why != nullptr && std::string_view(why) == "the game's picture store is not ready yet");
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));

    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && why == nullptr);
    CHECK(g_fake.create_calls == 1 && g_fake.register_calls == 1);
    CHECK(logs_starting("game ui atlas: not built") == 0u);
    CHECK(runtime.game_atlas.atlas.rgba.capacity() == 0u);
    game_ui_shutdown(runtime);
    return true;
}

// After a restart in the same process the game's store still holds the atlas
// VISE added before: it is taken as it is.
bool test_atlas_takes_its_picture_back_after_a_restart()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    g_fake.key_exists = true;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && why == nullptr);
    CHECK(atlas->key == game_ui_picture_key("vise_ui_kit_game_atlas"));
    CHECK(g_fake.create_calls == 0 && g_fake.register_calls == 0);
    bool tracked = false;
    for (const auto& entry : runtime.pictures)
        tracked = tracked || (entry.key == atlas->key && entry.internal);
    CHECK(tracked);
    CHECK(api->picture_release(api->ctx, atlas->key) == VISE_ERR_INVALID_ARG);
    g_fake.key_exists = false;
    game_ui_shutdown(runtime);
    return true;
}

bool test_atlas_failure_is_sticky()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    // Off the game thread nothing is read and nothing is decided.
    g_fake.thread_ok = false;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_UNAVAILABLE);
    CHECK(g_archives.walks == 0);
    g_fake.thread_ok = true;

    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_NOT_FOUND);
    CHECK(atlas == nullptr && why != nullptr);
    CHECK(std::string_view(why).find("scaleform_fontlib.rpf") != std::string_view::npos);
    const std::string first = why;
    const int walks = g_archives.walks;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_NOT_FOUND);
    CHECK(atlas == nullptr && why != nullptr && first == why);
    CHECK(g_archives.walks == walks);
    CHECK(g_fake.create_calls == 0);
    // one line says it was not built, one what the game has open
    CHECK(logs_starting("game ui atlas: not built") == 1u);
    CHECK(logs_starting("game ui atlas: archives: ") == 1u);

    // A missing archive is asked for again after a while (the game may open it
    // later): the next walk finds it and the atlas is built.
    runtime.game_atlas.failed_at -= std::chrono::seconds(11);
    g_archives.list.insert(g_archives.list.begin() + 1,
        FakeArchive{"data.rpf/data/ui/scaleform/scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx",
                    gfx_test::font_file({"gta_art_deco_regular", "gta_art_deco_bold",
                                         "gta_art_deco_condensed_bold", "gta_art_deco_condensed_heavy"})});
    // (OK without an atlas while it is being drawn)
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(g_archives.walks > walks);
    for (int i = 0; i < 3 && atlas == nullptr; ++i)
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr);
    CHECK(logs_starting("game ui atlas: the game's archive was open on try 2") == 1u);
    CHECK(logs_starting("game ui atlas: not built") == 1u);
    CHECK(logs_starting("game ui atlas: archives: ") == 1u);

    // Without the game's picture store there is nothing to build into.
    GameUiRuntime bare{};
    setup_atlas_runtime(bare, true);
    bare.picture_ready = false;
    const auto* bare_api = make_game_ui_api(bare);
    CHECK(bare_api->game_atlas(bare_api->ctx, &atlas, &why) == VISE_ERR_NOT_SUPPORTED);
    CHECK(why != nullptr && g_archives.walks == 0);
    // other failures are not asked again
    bare.game_atlas.failed_at -= std::chrono::seconds(11);
    CHECK(bare_api->game_atlas(bare_api->ctx, &atlas, &why) == VISE_ERR_NOT_SUPPORTED);
    CHECK(g_archives.walks == 0);
    return true;
}

// The game opens its font archive only at start-up and closes it again: VISE
// reads the font file the moment the game opens it, and builds from that copy.
bool test_atlas_uses_the_font_read_at_start_up()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    // the button archive is closed later too: none open when the atlas asks
    g_archives.list.pop_back();
    FakeArchive general{"scaleform_general.rpf", "other.gfx", {1u}};
    FakeArchive fontlib{"scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx",
                        gfx_test::font_file({"gta_art_deco_regular", "gta_art_deco_bold",
                                             "gta_art_deco_condensed_bold", "gta_art_deco_condensed_heavy"})};
    FakeArchive icons{"scaleform_platform_xbsx.rpf", "input_icons.gfx",
                      gfx_test::icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}})};
    game_ui_archive_opened(runtime, &general);
    game_ui_archive_opened(runtime, &fontlib);
    game_ui_archive_opened(runtime, &icons);
    CHECK(fontlib.opens == 1 && icons.opens == 1);
    // a second opening of the same archive reads nothing more
    game_ui_archive_opened(runtime, &fontlib);
    game_ui_archive_opened(runtime, &icons);
    CHECK(fontlib.opens == 1 && icons.opens == 1);

    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (int i = 0; i < 4 && atlas == nullptr; ++i)
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && atlas->font_count == 8u);
    CHECK(logs_starting("game ui atlas: the font file was read when the game opened its archive") == 1u);
    return true;
}

// The game opens an archive before it can be read from: VISE tries again
// while the archive stays open, and the atlas then has the font.
bool test_atlas_reads_the_font_again_while_its_archive_is_open()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    g_archives.list.pop_back();
    FakeArchive fontlib{"scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx",
                        gfx_test::font_file({"gta_art_deco_regular", "gta_art_deco_bold",
                                             "gta_art_deco_condensed_bold", "gta_art_deco_condensed_heavy"})};
    FakeArchive icons{"scaleform_platform_xbsx.rpf", "input_icons.gfx",
                      gfx_test::icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}})};
    fontlib.ready = false;
    icons.ready = false;
    game_ui_archive_opened(runtime, &fontlib);
    game_ui_archive_opened(runtime, &icons);
    CHECK(fontlib.opens == 0 && fontlib.tries == 1);
    // not ready yet: asked again, still kept
    CHECK(game_ui_archive_poll(runtime));
    CHECK(fontlib.tries == 2 && fontlib.opens == 0);
    fontlib.ready = true;
    icons.ready = true;
    CHECK(!game_ui_archive_poll(runtime)); // both read: nothing left to try
    CHECK(fontlib.opens == 1 && icons.opens == 1);
    CHECK(logs_starting("game ui atlas: read gfxfontlib_efigs.gfx on try 3") == 1u);
    CHECK(!game_ui_archive_poll(runtime));
    CHECK(fontlib.tries == 3);

    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (int i = 0; i < 4 && atlas == nullptr; ++i)
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && atlas->font_count == 8u);
    return true;
}

// The game's archives don't give their files by name to VISE: the files are
// read by their place instead, and the atlas has the game's font.
bool test_atlas_reads_the_font_by_its_place()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    g_archives.list.pop_back();
    FakeArchive fontlib{"scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx",
                        gfx_test::font_file({"gta_art_deco_regular", "gta_art_deco_bold",
                                             "gta_art_deco_condensed_bold", "gta_art_deco_condensed_heavy"})};
    FakeArchive icons{"scaleform_platform_xbsx.rpf", "input_icons.gfx",
                      gfx_test::icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}})};
    fontlib.named = false;
    icons.named = false;
    game_ui_archive_opened(runtime, &fontlib);
    game_ui_archive_opened(runtime, &icons);
    {
        std::lock_guard<std::mutex> guard(runtime.opened_mutex);
        CHECK(!runtime.opened_fontlib.empty() && !runtime.opened_icons.empty());
        CHECK(runtime.opened_pending.empty());
    }
    CHECK(logs_starting("game ui atlas: read gfxfontlib_efigs.gfx by its place in scaleform_fontlib.rpf") == 1u);
    CHECK(logs_starting("game ui atlas: read input_icons.gfx by its place in scaleform_platform_xbsx.rpf") == 1u);

    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (int i = 0; i < 4 && atlas == nullptr; ++i)
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && atlas->font_count == 8u);
    return true;
}

// An archive still in the game's table whose files the game won't give by name
// is read by place too, not only one caught as it opened.
bool test_atlas_reads_a_listed_archive_by_its_place()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    for (auto& archive : g_archives.list)
        archive.named = false;
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (int i = 0; i < 4 && atlas == nullptr; ++i)
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
    CHECK(atlas != nullptr && atlas->font_count == 8u);
    CHECK(logs_starting("game ui atlas: read gfxfontlib_efigs.gfx by its place in scaleform_fontlib.rpf") == 1u);
    CHECK(logs_starting("game ui atlas: read input_icons.gfx by its place in scaleform_platform_xbsx.rpf") == 1u);
    game_ui_shutdown(runtime);
    return true;
}

// An archive is only read from while the game's table holds it: one closed
// (or never listed) is let go, and the log says so.
bool test_atlas_lets_a_closed_archive_go()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    FakeArchive fontlib{"scaleform_fontlib.rpf", "gfxfontlib_efigs.gfx", {1u, 2u}};
    FakeArchive icons{"scaleform_platform_xbsx.rpf", "input_icons.gfx", {1u}};
    fontlib.ready = false;
    icons.ready = false;
    icons.listed = false;
    game_ui_archive_opened(runtime, &fontlib);
    game_ui_archive_opened(runtime, &icons);
    CHECK(fontlib.tries == 1 && icons.tries == 1);
    fontlib.listed = false;
    CHECK(!game_ui_archive_poll(runtime));
    CHECK(fontlib.tries == 1 && icons.tries == 1); // neither asked again
    {
        std::lock_guard<std::mutex> guard(runtime.opened_mutex);
        CHECK(runtime.opened_reason.find("closed before it could be read") != std::string::npos);
        CHECK(runtime.opened_first_reason.find("gfxfontlib_efigs.gfx") != std::string::npos);
    }
    return true;
}

// Archives the game opens are only remembered by name when VISE can't read
// the font from them: the log then says what the game opened.
bool test_atlas_names_start_up_archives_when_the_font_is_missing()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, false);
    FakeArchive general{"scaleform_general.rpf", "other.gfx", {1u}};
    FakeArchive maps{"maps.rpf", "other.gfx", {1u}};
    game_ui_archive_opened(runtime, &general);
    game_ui_archive_opened(runtime, &maps);
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_ERR_NOT_FOUND);
    bool named = false;
    for (const auto& line : g_archives.logs) {
        if (line.rfind("game ui atlas: archives: ", 0) == 0)
            named = line.find("opened since VISE started: 2, with scaleform/font: scaleform_general.rpf") !=
                        std::string::npos &&
                    line.find("maps.rpf") == std::string::npos;
    }
    CHECK(named);
    return true;
}

// The game finds a file in an archive by its folder and name: the folder is
// the archive's path up to its file name, as long as the archive says it is.
bool test_archive_full_name()
{
    std::string path = "platform:/data/ui/scaleform/scaleform_fontlib.rpf";
    std::array<uint8_t, 0x80> desc{};
    std::array<uint8_t, 0x80> archive{};
    const char* text = path.c_str();
    std::memcpy(desc.data() + 0x38, &text, sizeof(text));
    const uint16_t name_at = 28u;
    std::memcpy(desc.data() + 0x0E, &name_at, sizeof(name_at));
    const uint8_t* desc_at = desc.data();
    std::memcpy(archive.data() + 8, &desc_at, sizeof(desc_at));
    uint32_t mount = 28u;
    std::memcpy(archive.data() + 0x78, &mount, sizeof(mount));
    char out[512] = {};
    CHECK(game_archive_full_name(archive.data(), "gfxfontlib_efigs.gfx", out, sizeof(out)));
    CHECK(std::string(out) == "platform:/data/ui/scaleform/gfxfontlib_efigs.gfx");
    // a name with a device is used as it is
    CHECK(!game_archive_full_name(archive.data(), "common:/x.gfx", out, sizeof(out)));
    // a folder length not set yet is no disagreement
    mount = 0u;
    std::memcpy(archive.data() + 0x78, &mount, sizeof(mount));
    CHECK(game_archive_full_name(archive.data(), "input_icons.gfx", out, sizeof(out)));
    CHECK(std::string(out) == "platform:/data/ui/scaleform/input_icons.gfx");
    // the archive and its path must agree on the folder
    mount = 27u;
    std::memcpy(archive.data() + 0x78, &mount, sizeof(mount));
    CHECK(!game_archive_full_name(archive.data(), "gfxfontlib_efigs.gfx", out, sizeof(out)));
    mount = 28u;
    std::memcpy(archive.data() + 0x78, &mount, sizeof(mount));
    // a short name kept inside the descriptor has no folder
    desc[0x47] = 0x8Du;
    CHECK(!game_archive_full_name(archive.data(), "gfxfontlib_efigs.gfx", out, sizeof(out)));
    desc[0x47] = 0u;
    // too long for the room given
    CHECK(!game_archive_full_name(archive.data(), "gfxfontlib_efigs.gfx", out, 30u));
    return true;
}

bool test_atlas_draws_on_a_worker()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_atlas_runtime(runtime, true);
    runtime.atlas_draw_inline = false;
    const auto* api = make_game_ui_api(runtime);
    const vise_gameui_atlas* atlas = nullptr;
    const char* why = nullptr;
    for (int i = 0; i < 1000 && atlas == nullptr; ++i) {
        CHECK(api->game_atlas(api->ctx, &atlas, &why) == VISE_OK);
        if (atlas == nullptr)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(atlas != nullptr && atlas->font_count == 8u);
    CHECK(g_fake.create_calls == 1);
    game_ui_shutdown(runtime);
    return true;
}
#endif

// The game's texture-set store as texture_set_request sees it.
struct FakeSets {
    std::map<uint64_t, uint32_t> known; // key -> index
    std::map<uint32_t, int32_t> loaded; // index -> 1 loaded, 0 loading, -1 failed call
    int finds = 0;
    int requests = 0;
    int releases = 0;
    int32_t request_answer = 1;
    bool release_skips = false;
} g_sets;

bool fake_set_find(void*, uint64_t key, uint32_t* out_index)
{
    ++g_sets.finds;
    const auto it = g_sets.known.find(key);
    if (it == g_sets.known.end())
        return false;
    *out_index = it->second;
    return true;
}

int32_t fake_set_loaded(void*, uint64_t, uint32_t index)
{
    return g_sets.loaded[index];
}

int32_t fake_set_request(void*, uint64_t, uint32_t, void* object)
{
    ++g_sets.requests;
    if (g_sets.request_answer == 1)
        std::memset(object, 0xAB, 8u);
    return g_sets.request_answer;
}

int32_t fake_set_release(void*, void* object)
{
    if (g_sets.release_skips) // the game call was not made (an earlier fault)
        return 0;
    if (static_cast<const uint8_t*>(object)[0] == 0xABu)
        ++g_sets.releases;
    return 1;
}

void setup_sets_runtime(GameUiRuntime& runtime)
{
    configure_runtime(runtime, nullptr);
    g_sets = {};
    runtime.game.texture_sets.find = &fake_set_find;
    runtime.game.texture_sets.loaded = &fake_set_loaded;
    runtime.game.texture_sets.request = &fake_set_request;
    runtime.game.texture_sets.release = &fake_set_release;
    runtime.texture_sets_ready = true;
    runtime.ui_pictures_ready = true;
}

bool test_texture_set_hold()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_sets_runtime(runtime);
    const auto* api = make_game_ui_api(runtime);
    const uint64_t controls = 0x1111222233334444ull;
    g_sets.known[controls] = 5u;
    g_sets.loaded[5u] = 0;

    int32_t loaded = -1;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_OK);
    CHECK(loaded == 0 && g_sets.requests == 1);
    g_sets.loaded[5u] = 1;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_OK);
    CHECK(loaded == 1 && g_sets.requests == 1); // held: asked once
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_OK);
    CHECK(g_sets.releases == 1);
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_ERR_NOT_FOUND);
    CHECK(g_sets.releases == 1);

    // A set the game has loaded already is drawn as it is: no request, nothing to release.
    const uint64_t blips = 0x5555666677778888ull;
    g_sets.known[blips] = 6u;
    g_sets.loaded[6u] = 1;
    CHECK(api->texture_set_request(api->ctx, blips, &loaded) == VISE_OK);
    CHECK(loaded == 1 && g_sets.requests == 1);
    CHECK(api->texture_set_release(api->ctx, blips) == VISE_ERR_NOT_FOUND);

    // Unknown sets, a failed loaded call, zero keys and our own pictures are refused.
    CHECK(api->texture_set_request(api->ctx, 0x9999ull, &loaded) == VISE_ERR_NOT_FOUND);
    g_sets.known[0x7777ull] = 7u;
    g_sets.loaded[7u] = -1;
    CHECK(api->texture_set_request(api->ctx, 0x7777ull, &loaded) == VISE_ERR_INTERNAL);
    CHECK(api->texture_set_request(api->ctx, 0u, &loaded) == VISE_ERR_INVALID_ARG);
    CHECK(api->texture_set_request(api->ctx, controls, nullptr) == VISE_ERR_INVALID_ARG);
    runtime.pictures[0].key = 0xABCDull;
    g_sets.known[0xABCDull] = 8u;
    CHECK(api->texture_set_request(api->ctx, 0xABCDull, &loaded) == VISE_ERR_INVALID_ARG);
    runtime.pictures[0].key = 0u;

    // Off the game thread nothing is asked of the game.
    g_fake.thread_ok = false;
    const int finds = g_sets.finds;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_ERR_UNAVAILABLE);
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_ERR_UNAVAILABLE);
    CHECK(g_sets.finds == finds);
    g_fake.thread_ok = true;

    // Without the traced store calls there is nothing to ask.
    runtime.texture_sets_ready = false;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_ERR_NOT_SUPPORTED);
    runtime.texture_sets_ready = true;

    // Without the single pictures' calls an unknown key may still be a picture's.
    runtime.ui_pictures_ready = false;
    CHECK(api->texture_set_request(api->ctx, 0x9999ull, &loaded) == VISE_ERR_NOT_SUPPORTED);
    runtime.ui_pictures_ready = true;

    // A hold the game has no room for, or one whose call failed, is not kept.
    g_sets.loaded[5u] = 0;
    g_sets.request_answer = 0;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_ERR_OUT_OF_MEMORY && loaded == 0);
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_ERR_NOT_FOUND);
    g_sets.request_answer = -1;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_ERR_INTERNAL && loaded == 0);
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_ERR_NOT_FOUND);
    g_sets.request_answer = 1;
    CHECK(api->texture_set_request(api->ctx, controls, &loaded) == VISE_OK && loaded == 0);
    CHECK(api->texture_set_release(api->ctx, controls) == VISE_OK);
    return true;
}

bool test_texture_set_limit_and_shutdown()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_sets_runtime(runtime);
    const auto* api = make_game_ui_api(runtime);
    int32_t loaded = -1;
    for (uint32_t i = 0; i < 33u; ++i) {
        g_sets.known[0x100ull + i] = 100u + i;
        g_sets.loaded[100u + i] = 0;
    }
    for (uint32_t i = 0; i < 32u; ++i)
        CHECK(api->texture_set_request(api->ctx, 0x100ull + i, &loaded) == VISE_OK);
    CHECK(api->texture_set_request(api->ctx, 0x100ull + 32u, &loaded) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(g_sets.requests == 32);
    // A released set makes room.
    CHECK(api->texture_set_release(api->ctx, 0x100ull) == VISE_OK);
    CHECK(api->texture_set_request(api->ctx, 0x100ull + 32u, &loaded) == VISE_OK);
    // A release that was not tried keeps its hold, to be given back later.
    g_sets.release_skips = true;
    CHECK(api->texture_set_release(api->ctx, 0x101ull) == VISE_ERR_INTERNAL);
    g_sets.release_skips = false;
    CHECK(api->texture_set_release(api->ctx, 0x101ull) == VISE_OK);
    CHECK(api->texture_set_request(api->ctx, 0x101ull, &loaded) == VISE_OK);
    // Shutdown on the game thread gives every held set back.
    game_ui_shutdown(runtime);
    CHECK(g_sets.releases == 2 + 32);
    CHECK(api->texture_set_release(api->ctx, 0x101ull) == VISE_ERR_NOT_FOUND);
    return true;
}

// Before VISE stops ticking on the game thread it asks that thread to give the
// holds back, and new holds are refused from then on.
bool test_texture_sets_go_back_on_the_game_thread()
{
    reset_fake();
    GameUiRuntime runtime{};
    setup_sets_runtime(runtime);
    const auto* api = make_game_ui_api(runtime);
    int32_t loaded = -1;
    g_sets.known[0x200ull] = 20u;
    g_sets.loaded[20u] = 0;
    CHECK(api->texture_set_request(api->ctx, 0x200ull, &loaded) == VISE_OK);
    // Nothing asked: a tick does nothing.
    game_ui_game_thread_tick(runtime);
    CHECK(g_sets.releases == 0);
    // Asked with no game-thread tick to answer: it gives up after the wait.
    CHECK(!game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(5)));
    std::atomic<bool> stop{false};
    std::thread game_thread([&runtime, &stop] {
        while (!stop.load()) {
            game_ui_game_thread_tick(runtime);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const bool answered = game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(2000));
    stop.store(true);
    game_thread.join();
    CHECK(answered);
    CHECK(g_sets.releases == 1);
    CHECK(api->texture_set_request(api->ctx, 0x200ull, &loaded) == VISE_ERR_UNAVAILABLE);
    game_ui_shutdown(runtime);
    CHECK(g_sets.releases == 1);
    return true;
}

#if (defined(_WIN32) && defined(_M_X64)) || (defined(__linux__) && defined(__x86_64__))
// A game image of the test's own for the live texture-set calls: address space
// as large as the game's, with only the written pages in memory.
class TestImage {
public:
    static constexpr std::size_t size = 0x0AB44000u;

    TestImage()
    {
#if defined(_WIN32)
        base_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
#else
        void* const at = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        base_ = at == MAP_FAILED ? nullptr : static_cast<uint8_t*>(at);
#endif
    }
    ~TestImage()
    {
        if (base_ == nullptr)
            return;
#if defined(_WIN32)
        (void)VirtualFree(base_, 0u, MEM_RELEASE);
#else
        (void)munmap(base_, size);
#endif
    }
    TestImage(const TestImage&) = delete;
    TestImage& operator=(const TestImage&) = delete;

    uint64_t base() const { return reinterpret_cast<uintptr_t>(base_); }

    bool write(uint32_t rva, const void* bytes, std::size_t count)
    {
        constexpr std::size_t page = 4096u;
        if (base_ == nullptr || rva + count > size)
            return false;
        const std::size_t first = rva / page * page;
        const std::size_t length = (rva + count + page - 1u) / page * page - first;
#if defined(_WIN32)
        if (VirtualAlloc(base_ + first, length, MEM_COMMIT, PAGE_EXECUTE_READWRITE) == nullptr)
            return false;
#else
        if (mprotect(base_ + first, length, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
            return false;
#endif
        std::memcpy(base_ + rva, bytes, count);
        return true;
    }

    // The game function at `rva` is the test's `fn`: mov rax, fn; jmp rax.
    template <typename Fn>
    bool function(uint32_t rva, Fn* fn)
    {
        std::array<uint8_t, 12> code{0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
        const auto target = reinterpret_cast<uintptr_t>(fn);
        std::memcpy(code.data() + 2u, &target, sizeof(target));
        return write(rva, code.data(), code.size());
    }

private:
    uint8_t* base_ = nullptr;
};

bool test_lmb_symbol_verification()
{
    using namespace vise::core;
    TestImage image;
    CHECK(image.base() != 0u);
    struct Prologue {
        uint32_t rva;
        std::vector<uint8_t> bytes;
    };
    const std::array<Prologue, 13> prologues = {{
        {0x37580D0u, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x78}},
        {0x53D54B0u, {0x48, 0x8B, 0x05, 0x41, 0xF9, 0xA4, 0x04, 0xC3}},
        {0x23598B0u, {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x50}},
        {0x2358900u, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20}},
        {0x2359A50u, {0x48, 0x83, 0xEC, 0x28, 0x4C, 0x89, 0x4C, 0x24, 0x20, 0x45, 0x31, 0xC9}},
        {0x2358620u, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38}},
        {0x239E0A0u, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCF, 0x48, 0x8B, 0x89, 0x20, 0x02, 0x00, 0x00}},
        {0x23A1050u, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x89, 0xCE, 0x48, 0x85, 0xC0}},
        {0x22BE480u, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8D, 0x74, 0x24, 0x20, 0x89, 0xD3}},
        {0x239E120u, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x85, 0xD2, 0x74, 0x0B, 0x48, 0x89, 0xD0}},
        {0x23A7A20u, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x38, 0x07, 0x00, 0x00}},
        {0x23A39C0u, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x8B, 0x41, 0x40}},
        {0x23A36D0u, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x40}},
    }};
    for (const auto& spec : prologues)
        CHECK(image.write(spec.rva, spec.bytes.data(), spec.bytes.size()));
    struct PointerCheck { uint32_t rva; uint32_t value; };
    constexpr std::array<PointerCheck, 5> checks = {{
        {0x61CAE80u, 0x239F170u}, {0x61CAEB8u, 0x23A39C0u},
        {0x61CAEC0u, 0x23A36D0u}, {0x61A2C90u, 0x22B8540u},
        {0x61A38E0u, 0x22B9440u},
    }};
    for (const auto& check : checks) {
        const uint64_t value = image.base() + check.value;
        CHECK(image.write(check.rva, &value, sizeof(value)));
    }
    const auto initialize = [&](GameUiRuntime& runtime) {
        uint32_t verified = 0u;
        uint32_t missing = 0u;
        return init_game_ui(runtime, image.base(), static_cast<uint32_t>(TestImage::size),
                            "1.0.2.1", {}, {}, nullptr, &fake_thread_ready,
                            &fake_script_ready, nullptr, nullptr, verified, missing);
    };
    GameUiRuntime runtime;
    CHECK(initialize(runtime));
    CHECK(runtime.page_symbols_ok && runtime.status_page_verified == 6u);
    CHECK(runtime.settings_symbols_ok && runtime.status_settings_verified == 7u);
    game_ui_shutdown(runtime);
    const auto relay_for = [&](const Prologue& spec, uint32_t relay_rva) {
        const auto length = spec.bytes.size();
        std::array<uint8_t, 19> entry{};
        entry.fill(0xCCu);
        entry[0] = 0xE9u;
        const auto displacement = static_cast<int32_t>(static_cast<int64_t>(relay_rva) -
                                                      static_cast<int64_t>(spec.rva + 5u));
        std::memcpy(entry.data() + 1u, &displacement, sizeof(displacement));
        std::array<uint8_t, 47> relay{};
        constexpr std::array<uint8_t, 6> jump = {0xFFu, 0x25u, 0u, 0u, 0u, 0u};
        std::copy(jump.begin(), jump.end(), relay.begin());
        const uint64_t target = image.base() + 0x07000300u;
        std::memcpy(relay.data() + 6u, &target, sizeof(target));
        std::copy(spec.bytes.begin(), spec.bytes.end(), relay.begin() + 14);
        std::copy(jump.begin(), jump.end(), relay.begin() + 14 +
                    static_cast<std::ptrdiff_t>(length));
        const uint64_t resume = image.base() + spec.rva + length;
        std::memcpy(relay.data() + 20u + length, &resume, sizeof(resume));
        const uint8_t ret = 0xC3u;
        return image.write(0x07000300u, &ret, 1u) &&
               image.write(relay_rva, relay.data(), 28u + length) &&
               image.write(spec.rva, entry.data(), length);
    };
    CHECK(relay_for(prologues[0], 0x07000000u));
    CHECK(relay_for(prologues[10], 0x07000100u));
    CHECK(initialize(runtime));
    CHECK(runtime.page_symbols_ok && runtime.status_page_verified == 6u);
    CHECK(runtime.settings_symbols_ok && runtime.status_settings_verified == 7u);
    game_ui_shutdown(runtime);
    // The relay copy must retain every stock byte.
    const uint8_t corrupt = 0u;
    CHECK(image.write(0x0700000Eu, &corrupt, 1u));
    CHECK(initialize(runtime));
    CHECK(!runtime.page_symbols_ok && runtime.status_page_verified == 5u);
    CHECK(runtime.settings_symbols_ok && runtime.status_settings_verified == 7u);
    game_ui_shutdown(runtime);
    CHECK(relay_for(prologues[0], 0x07000000u));
    // A JumpHook-looking E9 at settings remains a mismatch.
    CHECK(image.write(0x023A7A25u, prologues[10].bytes.data() + 5u,
                       prologues[10].bytes.size() - 5u));
    CHECK(initialize(runtime));
    CHECK(runtime.page_symbols_ok && runtime.status_page_verified == 6u);
    CHECK(!runtime.settings_symbols_ok && runtime.status_settings_verified == 6u);
    game_ui_shutdown(runtime);
    CHECK(relay_for(prologues[10], 0x07000100u));
    // Even a valid relay at page.button_event is outside the two-site allowlist.
    CHECK(relay_for(prologues[5], 0x07000200u));
    CHECK(initialize(runtime));
    CHECK(!runtime.page_symbols_ok && runtime.status_page_verified == 5u);
    CHECK(runtime.settings_symbols_ok && runtime.status_settings_verified == 7u);
    game_ui_shutdown(runtime);
    // Relay acceptance does not bypass the existing settings data checks.
    const uint64_t bad_pointer = 0u;
    CHECK(image.write(0x61CAE80u, &bad_pointer, sizeof(bad_pointer)));
    (void)initialize(runtime);
    CHECK(!runtime.settings_symbols_ok && runtime.status_settings_verified == 7u);
    game_ui_shutdown(runtime);
    return true;
}

// The game's side of the live calls: one dictionary and the picture groups. The
// addresses below are the txd_* and ui_picture_* ones of game_ui.cpp.
struct LiveSets {
    static constexpr uint64_t dictionary = 0x1111222233334444ull;
    static constexpr uint32_t dictionary_slot = 9u;
    static constexpr uint32_t module = 4u;
    static constexpr uint32_t first_index = 1000u;

    uint64_t base = 0u;
    uint64_t lock_object = 0u;
    int lock_depth = 0;
    bool unlocked_call = false;
    std::map<uint64_t, int> groups;     // a picture's key -> references
    std::map<uint64_t, bool> pictures;  // a picture's key -> loaded once held
    int32_t dictionary_holds = 0;
    bool dictionary_loaded = false;
    uint32_t streaming_index = 0u;
    bool no_room = false;
    bool foreign_object = false;
    bool fault_in_request = false;
    bool fault_in_release = false;
    int finds = 0;

    void called() { unlocked_call = unlocked_call || lock_depth != 1; }
} g_live;

void live_lock(void* object)
{
    if (reinterpret_cast<uintptr_t>(object) == g_live.lock_object)
        ++g_live.lock_depth;
}

void live_unlock(void* object)
{
    if (reinterpret_cast<uintptr_t>(object) == g_live.lock_object)
        --g_live.lock_depth;
}

bool live_dictionary_loaded(uint32_t streaming_index)
{
    g_live.called();
    g_live.streaming_index = streaming_index;
    return g_live.dictionary_loaded;
}

// A script resource as the game's constructors leave it: vtable, kind, id at +0x10.
void* live_resource(void* object, uint32_t vtable_rva, uint16_t kind, int32_t id)
{
    auto* const bytes = static_cast<uint8_t*>(object);
    const uint64_t vtable = g_live.base + (g_live.foreign_object ? 0x1000u : vtable_rva);
    std::memset(bytes, 0, 0x38u);
    std::memcpy(bytes, &vtable, sizeof(vtable));
    std::memcpy(bytes + 0x08u, &kind, sizeof(kind));
    std::memcpy(bytes + 0x10u, &id, sizeof(id));
    return object;
}

void* live_dictionary_resource(void* object, uint32_t index)
{
    g_live.called();
    ++g_live.dictionary_holds;
    return live_resource(object, 0x06309860u, 6u, static_cast<int32_t>(index));
}

void live_dictionary_release(void* object)
{
    g_live.called();
    int32_t index = 0;
    std::memcpy(&index, static_cast<const uint8_t*>(object) + 0x10u, sizeof(index));
    if (index == static_cast<int32_t>(LiveSets::module << 22 | LiveSets::dictionary_slot))
        --g_live.dictionary_holds;
}

const void* live_picture_find(uint64_t key)
{
    g_live.called();
    ++g_live.finds;
    const auto it = g_live.pictures.find(key);
    return it == g_live.pictures.end() ? nullptr : &*it;
}

bool live_picture_loaded(uint64_t group)
{
    g_live.called();
    return g_live.groups.count(group) != 0u && g_live.pictures[group];
}

void live_fault()
{
#if defined(_WIN32)
    const volatile std::uintptr_t address = 0u;
    (void)*reinterpret_cast<const volatile uint8_t*>(address);
#else
    std::raise(SIGSEGV);
#endif
}

// The group's id is its key's low 31 bits here, which the release gives back.
void* live_picture_resource(void* object, const void* keys)
{
    g_live.called();
    if (g_live.fault_in_request)
        live_fault();
    const auto* const array = static_cast<const uint8_t*>(keys);
    uint32_t count = 0u;
    uint32_t stride = 0u;
    uint64_t key = 0u;
    std::memcpy(&count, array + 0x08u, sizeof(count));
    std::memcpy(&stride, array + 0x10u, sizeof(stride));
    std::memcpy(&key, array + 0x28u, sizeof(key));
    if (count != 1u || stride != sizeof(key) || g_live.no_room)
        return live_resource(object, 0x063098D0u, 7u, -1);
    ++g_live.groups[key];
    return live_resource(object, 0x063098D0u, 7u, static_cast<int32_t>(key & 0x7FFFFFFFu));
}

void live_picture_release(void* object)
{
    g_live.called();
    if (g_live.fault_in_release)
        live_fault();
    int32_t group = -1;
    std::memcpy(&group, static_cast<const uint8_t*>(object) + 0x10u, sizeof(group));
    for (auto it = g_live.groups.begin(); it != g_live.groups.end(); ++it) {
        if (static_cast<int32_t>(it->first & 0x7FFFFFFFu) != group)
            continue;
        if (--it->second == 0)
            g_live.groups.erase(it);
        return;
    }
}

// Single UI pictures through the live calls: the key is looked up as a
// dictionary first, then as a picture; a picture is held as a group of one.
bool test_ui_pictures_live()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    TestImage image;
    CHECK(image.base() != 0u);
    g_live = {};
    g_live.base = image.base();
    g_live.lock_object = image.base() + 0xAAD44E0u;
    CHECK(image.function(0x4B40u, &live_lock) && image.function(0x4D9DAB0u, &live_unlock));
    CHECK(image.function(0x04E51F40u, &live_dictionary_loaded));
    CHECK(image.function(0x05B979E0u, &live_dictionary_resource));
    CHECK(image.function(0x029E8D70u, &live_dictionary_release));
    CHECK(image.function(0x04F66960u, &live_picture_find));
    CHECK(image.function(0x044F1730u, &live_picture_loaded));
    CHECK(image.function(0x029E8E30u, &live_picture_resource));
    CHECK(image.function(0x029E8E20u, &live_picture_release));
    // The dictionary store: one bucket with one entry.
    struct Entry {
        uint64_t key;
        uint32_t slot;
        uint32_t next;
    } const entry{LiveSets::dictionary, LiveSets::dictionary_slot, 0xFFFFFFFFu};
    const uint32_t bucket = 0u;
    const uint32_t bucket_count = 1u;
    const Entry* const entries = &entry;
    const uint32_t* const buckets = &bucket;
    CHECK(image.write(0x0AB42F08u, &entries, sizeof(entries)));
    CHECK(image.write(0x0AB42F18u, &buckets, sizeof(buckets)));
    CHECK(image.write(0x0AB42F20u, &bucket_count, sizeof(bucket_count)));
    CHECK(image.write(0x0AB42E90u, &LiveSets::first_index, sizeof(uint32_t)));
    CHECK(image.write(0x0AB42E94u, &LiveSets::module, sizeof(uint32_t)));
    runtime.image_base = image.base();
    game_ui_bind_texture_sets(runtime);
    runtime.texture_sets_ready = true;
    runtime.ui_pictures_ready = true;
    const auto* api = make_game_ui_api(runtime);

    const uint64_t photo = game_ui_picture_key("phone_home_background_01");
    const uint64_t logo = 0xC110EFD800000001ull;
    g_live.pictures = {{photo, false}, {logo, true}, {LiveSets::dictionary, true}};
    int32_t loaded = -1;

    // Asked for once and held; loaded later; given back once.
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK && loaded == 0);
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK && loaded == 0);
    CHECK(g_live.groups.at(photo) == 1);
    g_live.pictures[photo] = true;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK && loaded == 1);
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_OK && g_live.groups.empty());
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_NOT_FOUND);

    // One a game script has loaded is drawn as it is and keeps its reference.
    g_live.groups[logo] = 1;
    CHECK(api->texture_set_request(api->ctx, logo, &loaded) == VISE_OK && loaded == 1);
    CHECK(api->texture_set_release(api->ctx, logo) == VISE_ERR_NOT_FOUND);
    CHECK(g_live.groups.at(logo) == 1);
    g_live.groups.clear();

    // A key that is both a dictionary's and a picture's is the dictionary's.
    const int finds = g_live.finds;
    CHECK(api->texture_set_request(api->ctx, LiveSets::dictionary, &loaded) == VISE_OK && loaded == 0);
    CHECK(g_live.finds == finds && g_live.dictionary_holds == 1 && g_live.groups.empty());
    CHECK(g_live.streaming_index == LiveSets::first_index + LiveSets::dictionary_slot);
    g_live.dictionary_loaded = true;
    CHECK(api->texture_set_request(api->ctx, LiveSets::dictionary, &loaded) == VISE_OK && loaded == 1);
    CHECK(api->texture_set_release(api->ctx, LiveSets::dictionary) == VISE_OK);
    CHECK(g_live.dictionary_holds == 0);

    // Unknown keys, and pictures when their calls did not match this build.
    CHECK(api->texture_set_request(api->ctx, 0x9999ull, &loaded) == VISE_ERR_NOT_FOUND);
    runtime.ui_pictures_ready = false;
    const int finds_without = g_live.finds;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_NOT_SUPPORTED);
    g_live.dictionary_loaded = false;
    CHECK(api->texture_set_request(api->ctx, LiveSets::dictionary, &loaded) == VISE_OK && loaded == 0);
    CHECK(g_live.dictionary_holds == 1 && g_live.finds == finds_without);
    CHECK(api->texture_set_release(api->ctx, LiveSets::dictionary) == VISE_OK);
    CHECK(g_live.dictionary_holds == 0);
    runtime.ui_pictures_ready = true;

    // No group left: nothing is held, and a later call tries again.
    g_live.pictures[photo] = false;
    g_live.no_room = true;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_OUT_OF_MEMORY && loaded == 0);
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_NOT_FOUND);
    g_live.no_room = false;
    CHECK(!runtime.texture_sets_faulted.load());

    // Off the game thread nothing is asked of the game.
    g_fake.thread_ok = false;
    const int finds_on_thread = g_live.finds;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_UNAVAILABLE);
    CHECK(g_live.finds == finds_on_thread);
    g_fake.thread_ok = true;

    // An object that is not the game's picture resource is not held, and not asked for again.
    g_live.foreign_object = true;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_INTERNAL);
    CHECK(runtime.texture_sets_faulted.load());
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_INTERNAL);
    CHECK(g_live.groups.at(photo) == 1);
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_NOT_FOUND);
    g_live.foreign_object = false;
    g_live.groups.clear();
    runtime.texture_sets_faulted.store(false);

    // Shutdown gives held pictures and dictionaries back, each its own way.
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK);
    CHECK(api->texture_set_request(api->ctx, LiveSets::dictionary, &loaded) == VISE_OK);
    CHECK(g_live.groups.at(photo) == 1 && g_live.dictionary_holds == 1);
    game_ui_shutdown(runtime);
    CHECK(g_live.groups.empty() && g_live.dictionary_holds == 0);

    // A fault in a picture call turns the sets off and leaves the lock free.
    g_live.fault_in_request = true;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_INTERNAL);
    CHECK(runtime.texture_sets_faulted.load());
    g_live.fault_in_request = false;
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_ERR_INTERNAL);
    CHECK(g_live.groups.empty() && g_live.lock_depth == 0);

    // One in the release loses the hold: it is not tried a second time, and unload knows of it.
    runtime.texture_sets_faulted.store(false);
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK);
    CHECK(!runtime.texture_set_release_failed.load());
    g_live.fault_in_release = true;
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_INTERNAL);
    CHECK(runtime.texture_sets_faulted.load() && runtime.texture_set_release_failed.load());
    g_live.fault_in_release = false;
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_NOT_FOUND);
    CHECK(g_live.groups.at(photo) == 1);

    // Shutdown does not try it a second time either, and says that it was not given back.
    runtime.texture_sets_faulted.store(false);
    g_live.groups.clear();
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK);
    g_live.fault_in_release = true;
    static std::string last_line;
    runtime.log = [](void*, const char* what) noexcept { last_line = what; };
    game_ui_shutdown(runtime);
    g_live.fault_in_release = false;
    CHECK(last_line == "game ui: 1 texture sets not given back (a game call failed)");
    CHECK(api->texture_set_release(api->ctx, photo) == VISE_ERR_NOT_FOUND);
    CHECK(g_live.groups.at(photo) == 1);

    // Asked of the game thread: a fault costs every hold, one tick settles it, and the caller hears of it.
    runtime.texture_sets_faulted.store(false);
    runtime.texture_set_release_failed.store(false);
    g_live.groups.clear();
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK);
    CHECK(api->texture_set_request(api->ctx, LiveSets::dictionary, &loaded) == VISE_OK);
    CHECK(g_live.groups.at(photo) == 1 && g_live.dictionary_holds == 1);
    CHECK(!game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(0))); // no tick yet
    g_live.fault_in_release = true;
    game_ui_game_thread_tick(runtime);
    g_live.fault_in_release = false;
    CHECK(runtime.texture_set_release_done.load() == runtime.texture_set_release_asked.load());
    CHECK(last_line == "game ui: 2 texture sets not given back (a game call failed)");
    CHECK(g_live.dictionary_holds == 1); // not tried after the fault
    CHECK(!game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(0)));

    // The same answer when the faulting tick ends the wait, long before its deadline.
    runtime.texture_sets_faulted.store(false);
    runtime.texture_sets_closing.store(false);
    runtime.texture_set_release_failed.store(false);
    g_live.groups.clear();
    CHECK(api->texture_set_request(api->ctx, photo, &loaded) == VISE_OK);
    g_live.fault_in_release = true;
    std::atomic<bool> stop{false};
    std::thread game_thread([&runtime, &stop] {
        while (!stop.load() &&
               runtime.texture_set_release_asked.load() == runtime.texture_set_release_done.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (!stop.load())
            game_ui_game_thread_tick(runtime);
    });
    const bool given_back = game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(5000));
    const bool settled =
        runtime.texture_set_release_done.load() == runtime.texture_set_release_asked.load();
    stop.store(true);
    game_thread.join();
    g_live.fault_in_release = false;
    CHECK(settled && !given_back);
    CHECK(g_live.lock_depth == 0 && !g_live.unlocked_call);
    return true;
}
#else
bool test_ui_pictures_live() { return true; }
#endif

bool test_text_hook()
{
    game_ui_text_reset();
    const uint32_t hello = game_ui_text_add("Hello");
    const uint32_t hello_again = game_ui_text_add("Hello");
    const uint32_t world = game_ui_text_add("World");
    CHECK(hello != 0u);
    CHECK(hello == hello_again);
    CHECK(world != 0u && world != hello);
    CHECK(hello >= 0x4C415251u && hello <= 0x4C415350u);
    CHECK(game_ui_text_is_ours(hello));
    CHECK(!game_ui_text_is_ours(0x22222222u));

    void* const entry = game_ui_text_lookup_entry(hello);
    CHECK(entry != nullptr);
    uint64_t table = 0u;
    uint64_t found = 0u;
    CHECK(game_ui_text_lookup(&table, hello, 0u, &found) == entry);
    CHECK(table == 0xFFFFFFFEA5B67FD4ull);
    CHECK(found == 0xFFFFFFFEA5B67FD4ull);
    auto* const* const vtable = *static_cast<void* const* const*>(entry);
    CHECK(vtable != nullptr);
    char record[0x30]{};
    const auto get_text = reinterpret_cast<bool (*)(void*, int, void*)>(vtable[1]);
    CHECK(get_text(entry, 0, record));
    const char* text = nullptr;
    std::memcpy(&text, record + 0x18u, sizeof(text));
    CHECK(text && std::strcmp(text, "Hello") == 0);

    CHECK(game_ui_text_add("") == 0u);
    CHECK(game_ui_text_add(std::string(256u, 'a')) == 0u);
    CHECK(game_ui_text_add("bad\n") == 0u);
    game_ui_text_reset();
    return true;
}

bool test_text_hook_bounds()
{
    game_ui_text_reset();
    for (int i = 0; i < 256; ++i) {
        const std::string text = "vise_text_" + std::to_string(i);
        const uint32_t hash = game_ui_text_add(text);
        CHECK(hash >= 0x4C415251u && hash <= 0x4C415350u);
    }
    CHECK(game_ui_text_add("one_too_many") == 0u);
    game_ui_text_reset();
    return true;
}

bool test_text_key_lifecycle()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->text_key != nullptr && api->text_key_release != nullptr);

    uint32_t hash = 0u;
    CHECK(api->text_key(api->ctx, "PengVIn", &hash) == VISE_ERR_NOT_SUPPORTED);
    CHECK(hash == 0u);

    game_ui_set_text_ready(runtime, true);
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status);
    CHECK(std::strstr(status, "text=ready") != nullptr);

    CHECK(api->text_key(api->ctx, nullptr, &hash) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_key(api->ctx, "", &hash) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_key(api->ctx, "bad\n", &hash) == VISE_ERR_INVALID_ARG);
    const std::string too_long(256u, 'x');
    CHECK(api->text_key(api->ctx, too_long.c_str(), &hash) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_key(api->ctx, "ok", nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_key_release(api->ctx, 0u) == VISE_ERR_INVALID_ARG);

    g_fake.thread_ok = false;
    CHECK(api->text_key(api->ctx, "PengVIn", &hash) == VISE_ERR_UNAVAILABLE);
    CHECK(api->text_key_release(api->ctx, 0x4C415251u) == VISE_ERR_UNAVAILABLE);
    g_fake.thread_ok = true;

    uint32_t first = 0u;
    uint32_t second = 0u;
    CHECK(api->text_key(api->ctx, "PengVIn", &first) == VISE_OK);
    CHECK(first != 0u);
    CHECK(api->text_key(api->ctx, "PengVIn", &second) == VISE_OK);
    CHECK(second == first);
    CHECK(game_ui_text_is_ours(first));

    void* const entry = game_ui_text_lookup_entry(first);
    CHECK(entry != nullptr);
    auto* const* const vtable = *static_cast<void* const* const*>(entry);
    char record[0x30]{};
    const auto get_text = reinterpret_cast<bool (*)(void*, int, void*)>(vtable[1]);
    CHECK(get_text(entry, 0, record));
    CHECK(std::strcmp(*reinterpret_cast<const char**>(record + 0x18u), "PengVIn") == 0);

    CHECK(api->text_key_release(api->ctx, first) == VISE_OK);
    CHECK(game_ui_text_is_ours(first));
    CHECK(api->text_key_release(api->ctx, first) == VISE_OK);
    CHECK(!game_ui_text_is_ours(first));
    CHECK(api->text_key_release(api->ctx, first) == VISE_ERR_NOT_FOUND);

    // A title thread that looked the entry up before the release still reads
    // the same words after other text takes a key.
    uint32_t other = 0u;
    CHECK(api->text_key(api->ctx, "Other words", &other) == VISE_OK);
    CHECK(other != first);
    record[0x18] = 0;
    CHECK(get_text(entry, 0, record));
    CHECK(std::strcmp(*reinterpret_cast<const char**>(record + 0x18u), "PengVIn") == 0);

    CHECK(api->text_key(api->ctx, "PengVIn", &second) == VISE_OK);
    CHECK(second == first && game_ui_text_is_ours(first));
    CHECK(api->text_key_release(api->ctx, other) == VISE_OK);

    // Core restart drops holds without clearing or reusing label slots.
    uint32_t hud_verified = 0u;
    uint32_t hud_missing = 0u;
    CHECK(!init_game_ui(runtime, 0u, 0u, "unknown", {}, {}, nullptr, &fake_thread_ready,
                        &fake_script_ready, nullptr, nullptr, hud_verified, hud_missing));
    configure_runtime(runtime, nullptr);
    runtime.page_symbols_ok = true;
    game_ui_set_text_ready(runtime, true);
    CHECK(!game_ui_text_is_ours(first));
    record[0x18] = 0;
    CHECK(get_text(entry, 0, record));
    CHECK(std::strcmp(*reinterpret_cast<const char**>(record + 0x18u), "PengVIn") == 0);
    uint32_t after_restart = 0u;
    CHECK(api->text_key(api->ctx, "After restart", &after_restart) == VISE_OK);
    CHECK(after_restart != first && after_restart != other);
    CHECK(api->text_key(api->ctx, "PengVIn", &second) == VISE_OK);
    CHECK(second == first);
    CHECK(api->text_key_release(api->ctx, after_restart) == VISE_OK);
    CHECK(api->text_key_release(api->ctx, second) == VISE_OK);

    // Each slot keeps its words for the session, so distinct words run out
    // at 1024 and already given words still get their key.
    uint32_t taken = 3u;
    for (int i = 0; taken < 1024u; ++i, ++taken) {
        const std::string text = "tick_label_" + std::to_string(i);
        uint32_t k = 0u;
        CHECK(api->text_key(api->ctx, text.c_str(), &k) == VISE_OK);
        CHECK(api->text_key_release(api->ctx, k) == VISE_OK);
    }
    uint32_t full = 0u;
    CHECK(api->text_key(api->ctx, "one_too_many", &full) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(full == 0u);
    CHECK(api->text_key(api->ctx, "tick_label_0", &full) == VISE_OK);
    CHECK(api->text_key_release(api->ctx, full) == VISE_OK);
    game_ui_text_reset();

    // The bridge's own word stays when a label with the same words goes.
    const uint32_t bridge = game_ui_text_add("Back");
    CHECK(bridge != 0u);
    uint32_t label = 0u;
    CHECK(api->text_key(api->ctx, "Back", &label) == VISE_OK);
    CHECK(label != bridge);
    CHECK(api->text_key_release(api->ctx, label) == VISE_OK);
    CHECK(game_ui_text_is_ours(bridge) && !game_ui_text_is_ours(label));
    CHECK(api->text_key_release(api->ctx, bridge) == VISE_ERR_NOT_FOUND);

    game_ui_text_reset();
    return true;
}

bool fake_title_has_station(uint32_t hash)
{
    return hash == 0x12345678u;
}

const char* set_text_words(uint32_t hash)
{
    void* const entry = game_ui_text_lookup_entry(hash);
    if (!entry)
        return nullptr;
    auto* const* const vtable = *static_cast<void* const* const*>(entry);
    char record[0x30]{};
    const auto get_text = reinterpret_cast<bool (*)(void*, int, void*)>(vtable[1]);
    if (!get_text(entry, 0, record))
        return nullptr;
    return *reinterpret_cast<const char**>(record + 0x18u);
}

bool test_text_set_lifecycle()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->size >= offsetof(vise_gameui_api_v1, text_clear) + sizeof api->text_clear);
    CHECK(api->text_set != nullptr && api->text_clear != nullptr);

    constexpr uint32_t station = 0x76690001u;
    CHECK(api->text_set(api->ctx, station, "Night Drive") == VISE_ERR_NOT_SUPPORTED);

    runtime.game.text_exists = &fake_title_has_station;
    game_ui_set_text_ready(runtime, true);
    CHECK(api->text_set(api->ctx, 0u, "Night Drive") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, station, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, station, "") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, station, "bad\n") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, station, std::string(256u, 'x').c_str()) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, 0x12345678u, "Title words") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, 0x4C415251u, "VISE words") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, 0x4C41424Du, "Label words") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_set(api->ctx, 0x4D214AACu, "Settings words") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_clear(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->text_clear(api->ctx, station) == VISE_ERR_NOT_FOUND);

    // Claiming a hash needs the script thread.
    g_fake.thread_ok = false;
    CHECK(api->text_set(api->ctx, station, "Night Drive") == VISE_ERR_UNAVAILABLE);
    CHECK(!game_ui_text_is_ours(station));
    g_fake.thread_ok = true;

    CHECK(api->text_set(api->ctx, station, "Night Drive") == VISE_OK);
    CHECK(game_ui_text_is_ours(station));
    const char* const before = set_text_words(station);
    CHECK(before && std::strcmp(before, "Night Drive") == 0);

    // Later sets work off the script thread, and a reader keeps the words
    // before until the set after.
    g_fake.thread_ok = false;
    CHECK(api->text_set(api->ctx, station, "Song one") == VISE_OK);
    g_fake.thread_ok = true;
    const char* const now = set_text_words(station);
    CHECK(now && std::strcmp(now, "Song one") == 0);
    CHECK(std::strcmp(before, "Night Drive") == 0);

    CHECK(api->text_clear(api->ctx, station) == VISE_OK);
    CHECK(!game_ui_text_is_ours(station));
    CHECK(api->text_clear(api->ctx, station) == VISE_ERR_NOT_FOUND);
    CHECK(std::strcmp(now, "Song one") == 0);
    g_fake.thread_ok = false;
    CHECK(api->text_set(api->ctx, station, "Song two") == VISE_OK);
    g_fake.thread_ok = true;
    const char* const again = set_text_words(station);
    CHECK(again && std::strcmp(again, "Song two") == 0);

    // 512 hashes per session; hashes already claimed keep working.
    for (uint32_t i = 1u; i < 512u; ++i)
        CHECK(api->text_set(api->ctx, station + i * 7u, "Song") == VISE_OK);
    CHECK(api->text_set(api->ctx, 0x76700000u, "One too many") == VISE_ERR_OUT_OF_MEMORY);
    CHECK(api->text_set(api->ctx, station, "Song three") == VISE_OK);
    CHECK(api->text_set(api->ctx, station + 511u * 7u, "Last song") == VISE_OK);
    const char* const last = set_text_words(station + 511u * 7u);
    CHECK(last && std::strcmp(last, "Last song") == 0);

    // A core restart stops serving set texts; the same hash can be set again.
    uint32_t hud_verified = 0u;
    uint32_t hud_missing = 0u;
    CHECK(!init_game_ui(runtime, 0u, 0u, "unknown", {}, {}, nullptr, &fake_thread_ready,
                        &fake_script_ready, nullptr, nullptr, hud_verified, hud_missing));
    configure_runtime(runtime, nullptr);
    runtime.game.text_exists = &fake_title_has_station;
    game_ui_set_text_ready(runtime, true);
    CHECK(!game_ui_text_is_ours(station));
    CHECK(std::strcmp(again, "Song two") == 0);
    CHECK(api->text_set(api->ctx, station, "After restart") == VISE_OK);
    const char* const restarted = set_text_words(station);
    CHECK(restarted && std::strcmp(restarted, "After restart") == 0);

    // Clearing an already-served hash must still work after text_ready turns off
    // (for example after a title-check fault on an unrelated hash).
    game_ui_set_text_ready(runtime, false);
    CHECK(api->text_clear(api->ctx, station) == VISE_OK);
    CHECK(!game_ui_text_is_ours(station));
    CHECK(api->text_clear(api->ctx, station) == VISE_ERR_NOT_SUPPORTED);

    game_ui_text_reset();
    CHECK(!game_ui_text_is_ours(station));
    return true;
}

bool test_label_pool_full()
{
    reset_fake();
    game_ui_text_reset();
    game_ui_page_events_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.page_symbols_ok = true;
    runtime.page_ready = true;
    game_ui_set_text_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    uint32_t hash = 0u;
    int labels = 0;
    while (labels < 4096) {
        const std::string text = "label_" + std::to_string(labels);
        if (api->text_key(api->ctx, text.c_str(), &hash) != VISE_OK)
            break;
        ++labels;
    }
    const char* buttons[] = {"OK"};
    uint64_t handle = 0u;
    CHECK(api->page_show(api->ctx, "Heading", "Body", buttons, 1u, 3u, 6u, &handle) ==
          VISE_OK);
    CHECK(game_ui_text_is_ours(g_fake.page_heading));
    CHECK(labels == 1024);

    game_ui_text_reset();
    return true;
}

bool test_label_skips_title_text()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.game.text_exists = &fake_text_exists;
    game_ui_set_text_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    game_ui_text_hook_install(reinterpret_cast<void*>(&fake_title_text_lookup));

    uint32_t hash = 0u;
    CHECK(api->text_key(api->ctx, "Lookout", &hash) == VISE_OK);
    CHECK(hash == fake_title_label_hash + 1u);
    uint64_t table = 0u;
    CHECK(game_ui_text_lookup(&table, fake_title_label_hash, 1u, nullptr) == &g_fake_title_text);

    CHECK(api->text_key_release(api->ctx, hash) == VISE_OK);
    uint32_t other = 0u;
    CHECK(api->text_key(api->ctx, "Other", &other) == VISE_OK);
    CHECK(other == fake_title_label_hash + 2u);
    CHECK(game_ui_text_lookup(&table, fake_title_label_hash, 1u, nullptr) == &g_fake_title_text);

    // Without the title's check, text keys stay off.
    runtime.page_symbols_ok = true;
    runtime.game.text_exists = nullptr;
    game_ui_set_text_ready(runtime, true);
    CHECK(api->text_key(api->ctx, "Lookout", &hash) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->text_key_release(api->ctx, other) == VISE_ERR_NOT_SUPPORTED);

    game_ui_text_hook_install(nullptr);
    game_ui_text_reset();
    return true;
}

bool test_bridge_pool_full()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    game_ui_set_text_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    int words = 0;
    while (words < 4096 && game_ui_text_add("word_" + std::to_string(words)) != 0u)
        ++words;
    uint32_t hash = 0u;
    CHECK(api->text_key(api->ctx, "Lookout", &hash) == VISE_OK);
    CHECK(game_ui_text_is_ours(hash));
    CHECK(words == 256);

    game_ui_text_reset();
    return true;
}

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
bool test_text_key_title_fault()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.page_symbols_ok = true;
    runtime.game.text_exists = &fake_text_exists_faults;
    game_ui_set_text_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    uint32_t hash = 0u;
    CHECK(api->text_key(api->ctx, "Lookout", &hash) == VISE_ERR_INTERNAL);
    CHECK(hash == 0u);
    CHECK(api->text_key(api->ctx, "Lookout", &hash) == VISE_ERR_UNAVAILABLE);
    CHECK(api->text_key_release(api->ctx, 0x4C41424Du) == VISE_ERR_UNAVAILABLE);
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status);
    CHECK(std::strstr(status, "text=ready") == nullptr);

    game_ui_text_reset();
    return true;
}
#endif

bool test_page()
{
    reset_fake();
    game_ui_text_reset();
    game_ui_page_events_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.page_symbols_ok = true;
    runtime.page_ready = true;
    const auto* api = make_game_ui_api(runtime);

    const char* buttons[] = {"OK", "BACK"};
    uint64_t handle = 0u;
    CHECK(api->page_show(api->ctx, "Heading", "Body", buttons, 2u, 3u, 6u, &handle) ==
          VISE_OK);
    CHECK(handle == g_fake.page_handle);
    CHECK(g_fake.page_push_calls == 1);
    CHECK(g_fake.page_heading == game_ui_text_add("Heading"));
    CHECK(g_fake.page_body == "Body");
    CHECK(g_fake.page_priority == 3u);
    CHECK(g_fake.page_background == 0x750CBA04u);
    CHECK(g_fake.page_label_count == 2u);
    CHECK(g_fake.page_labels[0] == game_ui_text_add("OK"));
    CHECK(g_fake.page_labels[1] == game_ui_text_add("BACK"));

    struct Payload {
        uint64_t header;
        uint64_t handle;
        uint32_t action;
        uint32_t pad;
    } payload{0u, handle, 0xBECD815Au, 0u};
    game_ui_button_hook_install(reinterpret_cast<void*>(&fake_button_original));
    game_ui_button_event(nullptr, &payload);

    int32_t slot = 0;
    CHECK(api->page_poll(api->ctx, handle, &slot) == VISE_OK);
    CHECK(slot == 1);
    CHECK(api->page_poll(api->ctx, handle, &slot) == VISE_OK);
    CHECK(slot == 0);

    CHECK(api->page_update(api->ctx, handle, "New heading", "New body") == VISE_OK);
    CHECK(g_fake.page_update_calls == 1);
    CHECK(g_fake.page_heading == game_ui_text_add("New heading"));
    const char* updated[] = {"Continue", "Cancel", "More"};
    CHECK(api->page_update_buttons(api->ctx, handle, nullptr, "Next", updated, 0u) == VISE_ERR_INVALID_ARG);
    ++g_fake.page_handle;
    CHECK(api->page_update_buttons(api->ctx, handle, nullptr, "Next", updated, 3u) == VISE_OK);
    CHECK(g_fake.page_heading == game_ui_text_add("New heading"));
    CHECK(g_fake.page_label_count == 3u && g_fake.page_labels[0] == game_ui_text_add("Continue"));
    CHECK(g_fake.page_labels[2] == game_ui_text_add("More"));
    CHECK(g_fake.page_priority == 3u && g_fake.page_background == 0x750CBA04u);
    CHECK(g_fake.page_remove_calls == 1);
    payload.handle = g_fake.page_handle;
    game_ui_button_event(nullptr, &payload);
    CHECK(api->page_poll(api->ctx, handle, &slot) == VISE_OK && slot == 1);
    g_fake.page_remove_calls = 0;

    CHECK(api->page_close(api->ctx, handle) == VISE_OK);
    CHECK(g_fake.page_remove_calls == 1);
    CHECK(api->page_poll(api->ctx, handle, &slot) == VISE_ERR_NOT_FOUND);

    // A hot reload clears tracking; close must still reach the title.
    CHECK(api->page_close(api->ctx, handle) == VISE_OK);
    CHECK(g_fake.page_remove_calls == 2);

    CHECK(api->page_show(api->ctx, "", "Body", buttons, 1u, 0u, 0u, &handle) ==
          VISE_ERR_INVALID_ARG);
    const char* six[] = {"1", "2", "3", "4", "5", "6"};
    CHECK(api->page_show(api->ctx, "H", "B", six, 6u, 0u, 0u, &handle) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->page_show(api->ctx, "H", "B", buttons, 2u, 0u, 7u, &handle) ==
          VISE_ERR_INVALID_ARG);

    game_ui_text_reset();
    game_ui_page_events_reset();
    return true;
}

bool test_phone_validation()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;

    CHECK(api->phone_app_add(api->ctx, nullptr, "l", 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_app_add(api->ctx, "app", "l", 0u, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_app_add(api->ctx, "app", "l", 0u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_app_remove(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_app_remove(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_reminder_add(api->ctx, "", "b", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_reminder_add(api->ctx, "t", "b", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_message_send(api->ctx, "t", "", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_message_send(api->ctx, "t", "b", &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_feed_post(api->ctx, "", "b", 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_feed_post(api->ctx, "t", "b", 0u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_wallpaper_set(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_wallpaper_set(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_picture_set(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_picture_set(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    return true;
}

bool test_phone_contacts_unverified()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->size >= offsetof(vise_gameui_api_v1, phone_contact_poll) +
                       sizeof(api->phone_contact_poll));

    uint32_t id = 42u;
    CHECK(api->phone_contact_add(api->ctx, 0u, "Handler", nullptr, 0u, &id) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(id == 0u);
    CHECK(api->phone_contact_add(api->ctx, 0u, "", nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_add(api->ctx, 0u, nullptr, nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_add(api->ctx, 0u, "Handler", "bad\ntag", 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    const std::string long_name(256u, 'x');
    CHECK(api->phone_contact_add(api->ctx, 0u, long_name.c_str(), nullptr, 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_add(api->ctx, 0u, "Handler", nullptr, 0u, nullptr) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_remove(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_remove(api->ctx, 42u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_contact_poll(api->ctx, 42u, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_poll(api->ctx, 0u, &id) == VISE_ERR_INVALID_ARG && id == 0u);

    // The installed home-grid bridge and a live phone do not enable Contacts.
    runtime.phone_symbols_ok = true;
    runtime.phone_ready.store(true);
    runtime.phone_home.store(1u);
    id = 42u;
    CHECK(api->phone_contact_add(api->ctx, 42u, "Handler", "Work", 123u, &id) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(id == 0u);
    id = 42u;
    CHECK(api->phone_contact_poll(api->ctx, 42u, &id) == VISE_ERR_NOT_SUPPORTED && id == 0u);
    CHECK(g_fake.phone_notify_calls == 0);
    CHECK(g_fake.phone_appended_calls == 0);
    CHECK(g_fake.phone_removed_calls == 0);
    return true;
}

bool test_phone_contacts_bridge()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    runtime.phone_contact_symbols_ok = true;
    game_ui_set_phone_ready(runtime, true);
    game_ui_set_phone_contacts_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    alignas(8) uint8_t contacts[0x98]{};
    alignas(8) uint8_t contacts_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t stock_array[0x30]{};
    alignas(8) uint8_t grown_array[0x68]{};
    alignas(8) uint8_t wrapper[0x20]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t row[0x28]{};
    alignas(8) uint8_t row_class[0x80]{};
    alignas(8) uint8_t registry[0x10]{};
    alignas(8) uint8_t group[0x190]{};
    alignas(8) uint8_t binding[0x4D0]{};
    const auto store = [](uint8_t* base, std::size_t offset, auto value) {
        std::memcpy(base + offset, &value, sizeof(value));
    };
    const auto read32 = [](const uint8_t* base, std::size_t offset) {
        uint32_t value = 0u;
        std::memcpy(&value, base + offset, sizeof(value));
        return value;
    };
    const auto read_ptr = [](const uint8_t* base, std::size_t offset) {
        uint8_t* value = nullptr;
        std::memcpy(&value, base + offset, sizeof(value));
        return value;
    };
    store(contacts, 0u, &contacts_class[0]);
    store(contacts_class, 0x18u, 0x3EE8D224u);
    store(contacts, 0x10u, 0xF462DF36u);
    store(contacts, 0x40u, &list[0]);
    store(list, 8u, &stock_array[0]);
    store(list, 0x10u, 1u);
    store(stock_array, 8u, 1u); // full so the first add must grow the VM array
    store(stock_array, 0xCu, 1u);
    store(stock_array, 0x20u, &wrapper_class[0]);
    store(stock_array, 0x28u, &wrapper[0]);
    store(wrapper, 0u, &wrapper_class[0]);
    store(wrapper, 8u, &row[0]);
    store(wrapper, 0x10u, uint64_t{0x56});
    store(row, 0u, &row_class[0]);
    store(row_class, 0x18u, 0xAD18E33Au);
    store(row, 8u, 42u);
    store(row, 0xCu, 0x8C36CF96u);
    store(row, 0x18u, uint64_t{123});

    store(registry, 0u, 1u);
    store(registry, 8u, &group[0]);
    std::memset(group, 0x80, 16u);
    group[0] = 0x20u;
    store(group, 0x10u, 0xC863AC9Eu);
    store(group, 0x18u, &binding[0]);
    store(binding, 0x4C0u, 0x80000002u);
    store(binding, 0x4C4u, 10u);
    store(binding, 0x4C8u, 0x3EE8D224u);
    g_fake.phone_bound_object = contacts;
    g_fake.phone_grown_array = grown_array;
    runtime.game.phone_binding_registry = registry;
    runtime.game.phone_vm_thread_id = []() -> uint32_t { return 10u; };
    runtime.game.phone_resolve_ui_handle = [](uint32_t handle) -> void* {
        return handle == 0x80000002u ? g_fake.phone_bound_object : nullptr;
    };
    runtime.game.phone_new_array = [](uint32_t length, uint32_t room, void* klass) -> void* {
        auto* array = g_fake.phone_grown_array;
        if (!array || room > 8u)
            return nullptr;
        std::memcpy(array + 8u, &length, sizeof(length));
        std::memcpy(array + 0xCu, &room, sizeof(room));
        std::memcpy(array + 0x20u, &klass, sizeof(klass));
        return array;
    };
    // The fake objects reside outside both GC windows.
    const uint64_t young = 1u, old = 1u, cards = 1u;
    runtime.game.phone_young_base = &young;
    runtime.game.phone_old_base = &old;
    runtime.game.phone_cards = &cards;

    struct PeekCell {
        uint64_t* args;
        uint64_t* result;
        uint32_t flags = 0u;
    };
    std::atomic<void*> original{reinterpret_cast<void*>(+[](void* raw) {
        auto* cell = static_cast<PeekCell*>(raw);
        *cell->result = g_fake.phone_peek_has_event ? 1u : 0u;
    })};
    constexpr uint32_t select = 0xB841988Cu;
    struct Event {
        uint32_t type;
        uint32_t index;
        uint32_t hash;
        uint32_t unused;
        uint64_t extra;
    };
    const auto peek = [&](bool has_event, Event& event, uint32_t channel = 0xC44A10D7u) {
        g_fake.phone_peek_has_event = has_event;
        uint64_t args[]{channel, reinterpret_cast<uint64_t>(&event)};
        PeekCell cell{args, args}; // the return overwrites the original channel
        game_ui_phone_peek_message(&cell, &original);
        return args[0];
    };

    uint32_t id = 0u;
    uint32_t called = 0u;
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK);
    CHECK(std::string_view(status).find("phone_contacts=ready") != std::string_view::npos);
    CHECK(api->phone_contact_add(api->ctx, 0u, "Handler", nullptr, 412u, &id) == VISE_OK);
    CHECK(id != 0u);
    Event event{};
    CHECK(peek(false, event, 1u) == 0u && read32(list, 0x10u) == 1u);
    store(binding, 0x4C4u, 11u);
    CHECK(peek(false, event) == 0u && read32(list, 0x10u) == 1u);
    store(binding, 0x4C4u, 10u);
    CHECK(peek(false, event) == 0u && read32(list, 0x10u) == 2u);
    CHECK(g_fake.phone_appended_calls == 1 && read_ptr(list, 8u) == grown_array);
    CHECK(read_ptr(grown_array, 0x28u) == wrapper && read32(row, 8u) == 42u);
    auto* custom_row = read_ptr(read_ptr(grown_array, 0x30u), 8u);
    CHECK(read32(custom_row, 8u) == id && read32(custom_row, 0x18u) == 412u);

    event = Event{select, 0u, 42u, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == select);
    event = Event{select, 1u, 0x6273D2EDu, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == select);
    event = Event{select, 1u, id, 0u, 0u};
    CHECK(peek(true, event, 1u) == 1u && event.type == select);
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == id);
    CHECK(api->phone_contact_poll(api->ctx, id, &called) == VISE_OK && called == id);
    CHECK(api->phone_contact_poll(api->ctx, id, &called) == VISE_OK && called == 0u);

    uint32_t updated = 0u;
    CHECK(api->phone_contact_add(api->ctx, id, "Dispatcher", nullptr, 0u, &updated) == VISE_OK);
    CHECK(updated == id && peek(false, event) == 0u);
    CHECK(read32(custom_row, 0x10u) == game_ui_text_add("Dispatcher"));
    CHECK(read32(custom_row, 0x18u) == 123u && g_fake.phone_appended_calls == 1);
    CHECK(api->phone_contact_remove(api->ctx, id) == VISE_OK);
    CHECK(api->phone_contact_poll(api->ctx, id, &called) == VISE_ERR_NOT_FOUND && called == 0u);
    CHECK(peek(false, event) == 0u && read32(list, 0x10u) == 1u);
    CHECK(g_fake.phone_removed_calls == 1 && g_fake.phone_removed_index == 1u);
    CHECK(read_ptr(grown_array, 0x30u) == nullptr);
    event = Event{select, 1u, id, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u);

    game_ui_set_phone_contacts_ready(runtime, false);
    game_ui_set_phone_ready(runtime, false);
    game_ui_text_reset();
    return true;
}

struct FakeItemSourceState {
    uint8_t* base = nullptr;
    uint8_t* slots = nullptr;
    uint32_t reset_calls = 0u;
    void* last_reset_src = nullptr;
    uint32_t last_reset_count = 0u;
    int32_t last_reset_mode = -99;
    uint32_t orig_request_calls = 0u;
    uint32_t last_orig_start = 0u;
    uint32_t last_orig_end = 0u;
    uint32_t bind_calls = 0u;
    void* last_bind_src = nullptr;
    uint32_t last_bind_global = 0u;
    uint32_t last_bind_slot = 0u;
    uint32_t last_bind_list = 0u;
    uint32_t last_bind_prefab = 0u;
};

FakeItemSourceState g_item_source;

void fake_item_source_orig_request(void* base, uint32_t start, uint32_t end)
{
    ++g_item_source.orig_request_calls;
    g_item_source.last_orig_start = start;
    g_item_source.last_orig_end = end;
    if (base == g_item_source.base && g_item_source.slots && start < end) {
        uint32_t win_start = 0u;
        std::memcpy(&win_start, static_cast<uint8_t*>(base) + 0x118u, sizeof(win_start));
        const uint64_t fake_path = 0x100000ull;
        const uint32_t prefab = 0x8C36CF96u;
        for (uint32_t i = start; i < end; ++i) {
            if (i < win_start || i - win_start >= 4u)
                continue;
            auto* const slot = g_item_source.slots + static_cast<std::size_t>(i - win_start) * 0x30u;
            std::memcpy(slot + 0x18u, &fake_path, sizeof(fake_path));
            std::memcpy(slot + 0x20u, &prefab, sizeof(prefab));
        }
    }
}

void fake_item_source_bind(
    void* src_plus_8,
    uint32_t global_index,
    uint32_t slot_index,
    uint32_t list_index,
    uint32_t prefab_type)
{
    ++g_item_source.bind_calls;
    g_item_source.last_bind_src = src_plus_8;
    g_item_source.last_bind_global = global_index;
    g_item_source.last_bind_slot = slot_index;
    g_item_source.last_bind_list = list_index;
    g_item_source.last_bind_prefab = prefab_type;
}

void fake_item_source_reset(void* src_plus_8, uint32_t new_count, int32_t scroll_mode)
{
    ++g_item_source.reset_calls;
    g_item_source.last_reset_src = src_plus_8;
    g_item_source.last_reset_count = new_count;
    g_item_source.last_reset_mode = scroll_mode;
    auto* const base = static_cast<uint8_t*>(src_plus_8) + 8u;
    const uint32_t zero = 0u;
    std::memcpy(base + 0x118u, &zero, sizeof(zero));
    std::memcpy(base + 0x11Cu, &new_count, sizeof(new_count));
    std::memcpy(base + 0x128u, &new_count, sizeof(new_count));
    game_ui_phone_item_source_request(base, 0u, new_count);
}

bool test_phone_contacts_item_source_sync()
{
    reset_fake();
    g_item_source = {};
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    runtime.phone_symbols_ok = true;
    runtime.phone_contact_symbols_ok = true;
    runtime.phone_item_source_symbols_ok = true;
    runtime.game.phone_item_source_bind = &fake_item_source_bind;
    runtime.game.phone_item_source_reset = &fake_item_source_reset;
    game_ui_phone_item_source_original().store(
        reinterpret_cast<void*>(&fake_item_source_orig_request), std::memory_order_release);
    game_ui_set_phone_ready(runtime, true);
    game_ui_set_phone_contacts_ready(runtime, true);
    game_ui_set_phone_item_source_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    alignas(8) uint8_t contacts[0x98]{};
    alignas(8) uint8_t contacts_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t stock_array[0x68]{};
    alignas(8) uint8_t wrapper[0x20]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t row[0x28]{};
    alignas(8) uint8_t row_class[0x80]{};
    alignas(8) uint8_t item_source[0x240]{};
    alignas(8) uint8_t slots[4 * 0x30]{};
    const auto store = [](uint8_t* base, std::size_t offset, auto value) {
        std::memcpy(base + offset, &value, sizeof(value));
    };

    store(contacts, 0u, &contacts_class[0]);
    store(contacts_class, 0x18u, 0x3EE8D224u);
    store(contacts, 0x10u, 0xF462DF36u);
    store(contacts, 0x40u, &list[0]);
    store(contacts, 0x78u, &item_source[0]);
    store(list, 8u, &stock_array[0]);
    store(list, 0x10u, 1u);
    store(stock_array, 8u, 1u);
    store(stock_array, 0xCu, 8u);
    store(stock_array, 0x20u, &wrapper_class[0]);
    store(stock_array, 0x28u, &wrapper[0]);
    store(wrapper, 0u, &wrapper_class[0]);
    store(wrapper, 8u, &row[0]);
    store(wrapper, 0x10u, uint64_t{0x56});
    store(row, 0u, &row_class[0]);
    store(row_class, 0x18u, 0xAD18E33Au);
    store(row, 8u, 42u);
    store(row, 0xCu, 0x8C36CF96u);
    store(row, 0x18u, uint64_t{123});

    store(item_source, 0x08u, runtime.image_base + 0x06625680ull);
    store(item_source, 0x10u, runtime.image_base + 0x066256B0ull);
    uint8_t* const base = item_source + 0x10u;
    g_item_source.base = base;
    g_item_source.slots = slots;
    store(base, 0x104u, 4u);
    store(base, 0x108u, &slots[0]);
    store(base, 0x118u, 0u);
    store(base, 0x11Cu, 1u);
    store(base, 0x124u, int32_t{0});
    store(base, 0x128u, 1u);
    store(slots, 0x18u, uint64_t{0x100000ull});
    store(slots, 0x20u, uint32_t{0x12345678u});

    runtime.phone_contacts_obj.store(reinterpret_cast<uint64_t>(contacts),
                                     std::memory_order_release);
    const uint64_t young = 1u, old = 1u, cards = 1u;
    runtime.game.phone_young_base = &young;
    runtime.game.phone_old_base = &old;
    runtime.game.phone_cards = &cards;

    struct PeekCell {
        uint64_t* args;
        uint64_t* result;
        uint32_t flags = 0u;
    };
    std::atomic<void*> original{reinterpret_cast<void*>(+[](void* raw) {
        auto* cell = static_cast<PeekCell*>(raw);
        *cell->result = 0u;
    })};
    uint32_t event[6]{};
    const auto tick_peek = [&]() {
        uint64_t args[]{0xC44A10D7u, reinterpret_cast<uint64_t>(&event)};
        PeekCell cell{args, args};
        game_ui_phone_peek_message(&cell, &original);
    };

    uint32_t id = 0u;
    CHECK(api->phone_contact_add(api->ctx, 0u, "The Broker", nullptr, 0u, &id) == VISE_OK);
    tick_peek();

    CHECK(g_item_source.reset_calls == 1u);
    CHECK(g_item_source.last_reset_src == item_source + 8u);
    CHECK(g_item_source.last_reset_count == 2u);
    CHECK(g_item_source.last_reset_mode == 0);
    CHECK(g_item_source.orig_request_calls == 1u);
    CHECK(g_item_source.last_orig_start == 0u);
    CHECK(g_item_source.last_orig_end == 2u);
    CHECK(g_item_source.bind_calls == 0u);

    // A second tick with total_count already synced must not reset again.
    tick_peek();
    CHECK(g_item_source.reset_calls == 1u);

    // If the script delegate leaves a custom slot unbound, fallback binds it with 0x8C36CF96.
    std::memset(slots, 0, sizeof(slots));
    game_ui_phone_item_source_original().store(
        reinterpret_cast<void*>(+[](void*, uint32_t, uint32_t) {}), std::memory_order_release);
    store(base, 0x118u, 1u);
    store(base, 0x11Cu, 2u);
    game_ui_phone_item_source_request(base, 1u, 2u);
    CHECK(g_item_source.bind_calls == 1u);
    CHECK(g_item_source.last_bind_global == 1u);
    CHECK(g_item_source.last_bind_slot == 0u);
    CHECK(g_item_source.last_bind_list == 0u);
    CHECK(g_item_source.last_bind_prefab == 0x8C36CF96u);
    game_ui_phone_item_source_original().store(
        reinterpret_cast<void*>(&fake_item_source_orig_request), std::memory_order_release);

    // Removing the contact shrinks the item source back to 1.
    CHECK(api->phone_contact_remove(api->ctx, id) == VISE_OK);
    tick_peek();
    CHECK(g_item_source.reset_calls == 2u);
    CHECK(g_item_source.last_reset_count == 1u);
    CHECK(g_item_source.orig_request_calls == 2u);
    CHECK(g_item_source.last_orig_end == 1u);
    CHECK(g_item_source.bind_calls == 1u);

    game_ui_phone_item_source_original().store(nullptr, std::memory_order_release);
    game_ui_set_phone_item_source_ready(runtime, false);
    game_ui_set_phone_contacts_ready(runtime, false);
    game_ui_set_phone_ready(runtime, false);
    game_ui_text_reset();
    return true;
}

bool test_phone_contacts_callable()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    uint32_t id = 7u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", nullptr, &id) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(id == 0u);
    CHECK(api->phone_contact_callable_remove(api->ctx, 1u) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_contact_callable_clear(api->ctx) == VISE_ERR_NOT_SUPPORTED);
    CHECK(api->phone_contact_callable_choose(api->ctx, 1u, 0) == VISE_ERR_NOT_SUPPORTED);
    vise_gameui_phone_contact_event_v1 missing{};
    missing.size = static_cast<uint32_t>(sizeof(missing));
    CHECK(api->phone_contact_callable_poll(api->ctx, 1u, &missing) == VISE_ERR_NOT_SUPPORTED);
    missing.size = 4u;
    CHECK(api->phone_contact_callable_poll(api->ctx, 1u, &missing) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_callable_poll(api->ctx, 1u, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", nullptr, nullptr) ==
          VISE_ERR_INVALID_ARG);

    runtime.phone_symbols_ok = true;
    runtime.phone_contact_symbols_ok = true;
    game_ui_set_phone_ready(runtime, true);
    game_ui_set_phone_contacts_ready(runtime, true);

    vise_gameui_phone_contact_opts_v1 bad{};
    bad.size = 4u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", &bad, &id) == VISE_ERR_INVALID_ARG);
    const char* empty_choice[] = {""};
    bad.size = static_cast<uint32_t>(sizeof(bad));
    bad.choices = empty_choice;
    bad.choice_count = 1u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", &bad, &id) == VISE_ERR_INVALID_ARG);
    const std::string long_choice(64u, 'a');
    const char* long_choices[] = {long_choice.c_str()};
    bad.choices = long_choices;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", &bad, &id) == VISE_ERR_INVALID_ARG);
    bad.choices = nullptr;
    bad.choice_count = 1u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", &bad, &id) == VISE_ERR_INVALID_ARG);

    vise_gameui_phone_contact_opts_v1 sized{};
    sized.size = 0u;
    sized.choice_count = 99u;
    sized.arm_call = 0;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Temp", &sized, &id) == VISE_OK);
    CHECK(id != 0u);
    CHECK(api->phone_contact_callable_remove(api->ctx, id) == VISE_OK);

    alignas(8) uint8_t contacts[0x98]{};
    alignas(8) uint8_t contacts_class[0x80]{};
    alignas(8) uint8_t main_list[0x20]{};
    alignas(8) uint8_t all_list[0x20]{};
    alignas(8) uint8_t main_array[0x40]{};
    alignas(8) uint8_t all_array[0x40]{};
    alignas(8) uint8_t main_wrapper[0x20]{};
    alignas(8) uint8_t all_wrapper[0x20]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t main_row[0x28]{};
    alignas(8) uint8_t all_row[0x28]{};
    alignas(8) uint8_t row_class[0x80]{};
    const auto store = [](uint8_t* base, std::size_t offset, auto value) {
        std::memcpy(base + offset, &value, sizeof(value));
    };
    const auto read32 = [](const uint8_t* base, std::size_t offset) {
        uint32_t value = 0u;
        std::memcpy(&value, base + offset, sizeof(value));
        return value;
    };
    const auto read_ptr = [](const uint8_t* base, std::size_t offset) {
        uint8_t* value = nullptr;
        std::memcpy(&value, base + offset, sizeof(value));
        return value;
    };
    const auto fill_list = [&](uint8_t* list, uint8_t* array, uint8_t* wrapper, uint8_t* row) {
        store(list, 8u, array);
        store(list, 0x10u, 1u);
        store(array, 8u, 1u);
        store(array, 0xCu, 4u);
        store(array, 0x20u, &wrapper_class[0]);
        store(array, 0x28u, wrapper);
        store(wrapper, 0u, &wrapper_class[0]);
        store(wrapper, 8u, row);
        store(wrapper, 0x10u, uint64_t{0x56});
        store(row, 0u, &row_class[0]);
        store(row, 8u, 42u);
        store(row, 0xCu, 0x8C36CF96u);
        store(row, 0x18u, uint64_t{123});
    };
    store(contacts, 0u, &contacts_class[0]);
    store(contacts_class, 0x18u, 0x3EE8D224u);
    store(contacts, 0x10u, 0xF462DF36u);
    store(contacts, 0x38u, &main_list[0]);
    store(contacts, 0x40u, &all_list[0]);
    store(row_class, 0x18u, 0xAD18E33Au);
    fill_list(main_list, main_array, main_wrapper, main_row);
    fill_list(all_list, all_array, all_wrapper, all_row);
    runtime.phone_contacts_obj.store(reinterpret_cast<uint64_t>(contacts), std::memory_order_release);
    const uint64_t young = 1u, old = 1u, cards = 1u;
    runtime.game.phone_young_base = &young;
    runtime.game.phone_old_base = &old;
    runtime.game.phone_cards = &cards;

    struct PeekCell {
        uint64_t* args;
        uint64_t* result;
        uint32_t flags = 0u;
    };
    std::atomic<void*> original{reinterpret_cast<void*>(+[](void* raw) {
        auto* cell = static_cast<PeekCell*>(raw);
        *cell->result = g_fake.phone_peek_has_event ? 1u : 0u;
    })};
    constexpr uint32_t select = 0xB841988Cu;
    constexpr uint32_t call_hash = 0x6273D2EDu;
    struct Event {
        uint32_t type;
        uint32_t index;
        uint32_t hash;
        uint32_t unused;
        uint64_t extra;
    };
    const auto peek = [&](bool has_event, Event& event) {
        g_fake.phone_peek_has_event = has_event;
        uint64_t args[]{0xC44A10D7u, reinterpret_cast<uint64_t>(&event)};
        PeekCell cell{args, args};
        game_ui_phone_peek_message(&cell, &original);
        return args[0];
    };
    int controller_calls = 0;
    const auto stock_controller = [&](const Event& event) {
        const bool live = event.type == select || event.hash == call_hash;
        if (!live)
            return false;
        ++controller_calls;
        return true;
    };

    const char* choices[] = {"Answer", "Decline"};
    vise_gameui_phone_contact_opts_v1 opts{};
    opts.size = static_cast<uint32_t>(sizeof(opts));
    opts.subtitle = "Night desk";
    opts.icon_key = 77u;
    opts.choices = choices;
    opts.choice_count = 2u;
    opts.arm_call = 1;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Diana", &opts, &id) == VISE_OK);
    const uint32_t diana = id;
    Event event{};
    CHECK(peek(false, event) == 0u);
    CHECK(read32(main_list, 0x10u) == 2u && read32(all_list, 0x10u) == 2u);
    auto* main_custom = read_ptr(read_ptr(main_array, 0x30u), 8u);
    auto* all_custom = read_ptr(read_ptr(all_array, 0x30u), 8u);
    CHECK(main_custom && all_custom);
    CHECK(read32(main_custom, 8u) == diana && read32(all_custom, 8u) == diana);
    CHECK(read32(main_custom, 0x10u) == game_ui_text_add("Diana"));
    CHECK(read32(all_custom, 0x10u) == game_ui_text_add("Diana"));
    CHECK(read32(main_custom, 0x18u) == 77u && read32(all_custom, 0x18u) == 77u);
    CHECK(runtime.phone_callable_selected == 0u);

    event = Event{select, 1u, call_hash, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == 0u && event.index == 0u);
    CHECK(!stock_controller(event) && controller_calls == 0);
    CHECK(runtime.phone_callable_selected == 0u);
    CHECK(runtime.phone_call.id == GameUiRuntime::first_phone_call_id);
    CHECK(runtime.phone_call.state == VISE_GAMEUI_PHONE_CALL_RINGING);
    CHECK(runtime.phone_call.caller_label_hash == game_ui_text_add("Diana"));
    CHECK(runtime.phone_call.status_label_hash == game_ui_text_add("Night desk"));
    CHECK(runtime.phone_call.icon_key == 77u);
    vise_gameui_phone_contact_event_v1 polled{};
    polled.size = 0u;
    CHECK(api->phone_contact_callable_poll(api->ctx, diana, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_CALL);
    CHECK(polled.contact_id == diana && polled.choice == -1);
    CHECK(polled.call_id == GameUiRuntime::first_phone_call_id);

    event = Event{select, 3u, call_hash, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == 0u);
    CHECK(!stock_controller(event) && controller_calls == 0);
    CHECK(runtime.phone_callable_selected == 0u);
    CHECK(runtime.phone_call.id == GameUiRuntime::first_phone_call_id);
    polled = {};
    polled.size = static_cast<uint32_t>(sizeof(polled));
    CHECK(api->phone_contact_callable_poll(api->ctx, diana, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_CALL);
    CHECK(polled.call_id == GameUiRuntime::first_phone_call_id);

    event = Event{select, 0u, call_hash, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == select && event.hash == call_hash);
    CHECK(stock_controller(event) && controller_calls == 1);

    uint32_t called = 9u;
    event = Event{select, 1u, diana, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == diana);
    CHECK(api->phone_contact_poll(api->ctx, diana, &called) == VISE_OK && called == 0u);
    CHECK(runtime.phone_callable_selected == diana);
    polled = {};
    polled.size = static_cast<uint32_t>(sizeof(polled));
    CHECK(api->phone_contact_callable_poll(api->ctx, diana, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_SELECT);
    CHECK(polled.call_id == GameUiRuntime::first_phone_call_id);
    CHECK(runtime.phone_call.id == polled.call_id);

    const int calls_before = controller_calls;
    event = Event{select, 99u, call_hash, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == 0u);
    CHECK(!stock_controller(event) && controller_calls == calls_before);
    polled = {};
    CHECK(api->phone_contact_callable_poll(api->ctx, diana, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_CALL);

    event = Event{select, 0u, 42u, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == select && event.hash == 42u);
    CHECK(runtime.phone_callable_selected == 0u);

    CHECK(api->phone_contact_callable_choose(api->ctx, diana, 1) == VISE_OK);
    CHECK(controller_calls == calls_before);
    polled = {};
    CHECK(api->phone_contact_callable_poll(api->ctx, diana, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_CHOICE);
    CHECK(polled.choice == 1 && polled.call_id == GameUiRuntime::first_phone_call_id);
    CHECK(api->phone_contact_callable_choose(api->ctx, diana, 8) == VISE_ERR_INVALID_ARG);

    CHECK(api->phone_call_update(api->ctx, runtime.phone_call.id, nullptr, "On the way", 0u, 0u, -1) ==
          VISE_ERR_UNAVAILABLE);
    CHECK(runtime.phone_call.status_label_hash == game_ui_text_add("On the way"));
    CHECK(runtime.phone_call.state == VISE_GAMEUI_PHONE_CALL_RINGING);
    CHECK(api->phone_call_end(api->ctx, GameUiRuntime::first_phone_call_id) == VISE_OK);
    CHECK(runtime.phone_call.state == VISE_GAMEUI_PHONE_CALL_ENDED);
    CHECK(runtime.phone_call.id == 0u);

    const int removed_before = g_fake.phone_removed_calls;
    CHECK(api->phone_contact_callable_remove(api->ctx, diana) == VISE_OK);
    CHECK(peek(false, event) == 0u);
    CHECK(read32(main_list, 0x10u) == 1u && read32(all_list, 0x10u) == 1u);
    CHECK(g_fake.phone_removed_calls == removed_before + 2);

    opts.arm_call = 1;
    opts.subtitle = nullptr;
    opts.choice_count = 0u;
    opts.choices = nullptr;
    uint32_t ada = 0u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Ada", &opts, &ada) == VISE_OK);
    opts.arm_call = 0;
    uint32_t bea = 0u;
    CHECK(api->phone_contact_callable_add(api->ctx, 0u, "Bea", &opts, &bea) == VISE_OK);
    CHECK(peek(false, event) == 0u);
    CHECK(peek(false, event) == 0u);
    CHECK(read32(main_list, 0x10u) == 3u && read32(all_list, 0x10u) == 3u);
    const uint32_t live_before = runtime.phone_call.id;
    event = Event{select, 2u, bea, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == 0u && event.hash == bea);
    CHECK(runtime.phone_call.id == live_before);
    polled = {};
    CHECK(api->phone_contact_callable_poll(api->ctx, bea, &polled) == VISE_OK);
    CHECK(polled.kind == VISE_GAMEUI_PHONE_CONTACT_EVENT_SELECT && polled.call_id == 0u);

    CHECK(api->phone_contact_callable_clear(api->ctx) == VISE_OK);
    for (int step = 0; step < 8 && (read32(main_list, 0x10u) > 1u || read32(all_list, 0x10u) > 1u); ++step)
        CHECK(peek(false, event) == 0u);
    CHECK(read32(main_list, 0x10u) == 1u && read32(all_list, 0x10u) == 1u);

    uint32_t legacy = 0u;
    CHECK(api->phone_contact_add(api->ctx, 0u, "Handler", nullptr, 412u, &legacy) == VISE_OK);
    CHECK(peek(false, event) == 0u);
    CHECK(read32(main_list, 0x10u) == 2u && read32(all_list, 0x10u) == 2u);
    event = Event{select, 1u, call_hash, 0u, 0u};
    CHECK(peek(true, event) == 1u && event.type == select && event.hash == call_hash);
    CHECK(stock_controller(event) && controller_calls == calls_before + 1);
    CHECK(runtime.phone_callable_selected == 0u);

    game_ui_set_phone_contacts_ready(runtime, false);
    game_ui_set_phone_ready(runtime, false);
    game_ui_text_reset();
    return true;
}

bool test_pause_settings_validation()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    runtime.settings_symbols_ok = true;
    game_ui_set_override_ready(runtime, false);
    game_ui_set_pause_ready(runtime, true);
    game_ui_set_settings_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->available == 1u);
    uint32_t id = 0u;

    CHECK(api->pause_row_add(api->ctx, nullptr, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_add(api->ctx, "", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_add(api->ctx, "bad\nlabel", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_add(api->ctx, "Row 1", &id) == VISE_OK);
    const uint32_t first = id;
    CHECK(api->pause_row_add(api->ctx, "Row 1", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_add(api->ctx, "Row 2", &id) == VISE_OK);
    CHECK(api->pause_row_add(api->ctx, "Row 3", &id) == VISE_OK);
    CHECK(api->pause_row_add(api->ctx, "Row 4", &id) == VISE_OK);
    CHECK(api->pause_row_add(api->ctx, "Row 5", &id) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(api->pause_row_remove(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_remove(api->ctx, first) == VISE_OK);
    CHECK(api->pause_row_remove(api->ctx, first) == VISE_ERR_NOT_FOUND);
    g_fake.thread_ok = false;
    CHECK(api->pause_row_add(api->ctx, "Row 5", &id) == VISE_ERR_UNAVAILABLE);
    g_fake.thread_ok = true;

    CHECK(api->settings_section_add(api->ctx, nullptr, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_section_add(api->ctx, "", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_section_add(api->ctx, "VISE", &id) == VISE_OK);
    uint32_t section = id;
    CHECK(api->settings_section_add(api->ctx, "Another", &id) == VISE_OK);
    CHECK(id != section);
    section = id;
    CHECK(api->settings_row_add(api->ctx, section + 1u, "Bad section", &id) ==
          VISE_ERR_NOT_FOUND);
    CHECK(api->settings_row_add_ex(api->ctx, section, "Row", 1, 0, &id) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(api->settings_row_add_ex(api->ctx, section, "Row", 0, 2, &id) ==
          VISE_ERR_INVALID_ARG);
    for (int i = 0; i < 8; ++i) {
        char label[32] = {};
        std::snprintf(label, sizeof(label), "Setting %d", i);
        CHECK(api->settings_row_add(api->ctx, section, label, &id) == VISE_OK);
        if (i == 0)
            CHECK(api->settings_row_poll(api->ctx, id, nullptr, nullptr) ==
                  VISE_ERR_INVALID_ARG);
    }
    CHECK(api->settings_row_add(api->ctx, section, "Overflow", &id) ==
          VISE_ERR_OUT_OF_MEMORY);

    int32_t value = -1;
    int32_t changed = -1;
    CHECK(api->settings_row_poll(api->ctx, 999999u, &value, &changed) == VISE_ERR_NOT_FOUND);
    CHECK(api->settings_row_remove(api->ctx, 999999u) == VISE_ERR_NOT_FOUND);
    CHECK(api->settings_section_remove(api->ctx, section) == VISE_OK);
    CHECK(api->settings_row_add(api->ctx, section, "Gone", &id) == VISE_ERR_NOT_FOUND);

    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status);
    CHECK(std::strstr(status, "pause/settings=ready") != nullptr);
    game_ui_set_settings_ready(runtime, false);
    CHECK(std::strstr(runtime.status_text.data(), "pause=ready; settings=") != nullptr);
    runtime.pause_symbols_ok = false;
    runtime.settings_symbols_ok = false;
    game_ui_set_pause_ready(runtime, false);
    game_ui_set_settings_ready(runtime, false);
    CHECK(std::strstr(runtime.status_text.data(), "pause/settings=not_supported") != nullptr);
    return true;
}

bool test_settings_value_change_and_section_count()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    runtime.settings_symbols_ok = true;
    runtime.image_base = 0x140000000ull;
    game_ui_set_override_ready(runtime, false);
    game_ui_set_pause_ready(runtime, true);
    game_ui_set_settings_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    uint32_t section = 0u;
    uint32_t row = 0u;
    CHECK(api->settings_section_add(api->ctx, "LARP", &section) == VISE_OK);
    CHECK(api->settings_row_add(api->ctx, section, "Green mode", &row) == VISE_OK);

    game_ui_settings_hook_install(
        nullptr,
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&fake_settings_value_change)));
    int32_t value = -1;
    int32_t changed = -1;
    CHECK(api->settings_row_poll(api->ctx, row, &value, &changed) == VISE_OK);
    CHECK(value == 0 && changed == 0);
    runtime.settings_values[0] = 1u;
    game_ui_settings_value_change(nullptr, &runtime.settings_values[0]);
    CHECK(g_ps.settings_original_changes == 0);
    CHECK(api->settings_row_poll(api->ctx, row, &value, &changed) == VISE_OK);
    CHECK(value == 1 && changed == 1);
    CHECK(api->settings_row_poll(api->ctx, row, &value, &changed) == VISE_OK);
    CHECK(changed == 0);
    uint8_t foreign = 1u;
    game_ui_settings_value_change(nullptr, &foreign);
    CHECK(g_ps.settings_original_changes == 1);

    // A fake Settings rows object with one Visual Effects bool row (the
    // reference source) and a Display tab selected.
    alignas(8) std::array<uint8_t, 0x300> rows{};
    alignas(8) std::array<uint8_t, 0x20> visual{};
    alignas(8) std::array<uint8_t, 0x20> ours{};
    alignas(8) std::array<uint8_t, 0x80> visual_row{};
    void* visual_rows[1] = {visual_row.data()};
    void* our_rows[8] = {};
    g_ps.our_section = ours.data();
    const auto put32 = [](void* base, std::size_t offset, uint32_t v) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
    };
    const auto putptr = [](void* base, std::size_t offset, void* v) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
    };
    put32(rows.data(), 0x22Cu, 0x8CB118F1u);
    put32(rows.data(), 0x21Cu, 1u);
    putptr(rows.data(), 0x220u, visual.data());
    put32(visual.data(), 0x10u, 0x96851F91u);
    put32(visual.data(), 0x4u, 1u);
    putptr(visual.data(), 0x8u, &visual_rows[0]);
    putptr(visual_row.data(), 0x0u,
           reinterpret_cast<void*>(0x140000000ull + 0x61CAE80ull));
    std::memcpy(visual_row.data() + 0x40u, &g_ps.settings_reference[0], 0x18u);
    putptr(ours.data(), 0x8u, &our_rows[0]);
    game_ui_settings_hook_install(
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&fake_settings_count)),
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&fake_settings_value_change)));

    uint32_t count = 0u;
    const int result = game_ui_settings_section_count(rows.data(), &count);
    CHECK(result == 11);
    CHECK(count == 11u);
    CHECK(g_ps.settings_count_calls == 1);
    CHECK(g_ps.settings_maker_calls == 1);
    CHECK(g_ps.settings_refresh_calls == 1);
    CHECK(g_ps.settings_labels_calls == 1);
    CHECK(g_ps.settings_section_find_calls == 1);
    CHECK(read_u32_test(ours.data(), 0x4u) == 1u);
    CHECK(our_rows[0] == g_ps.settings_row.data());
    CHECK(read_u32_test(g_ps.settings_row.data(), 0x1Cu) != 0u);
    CHECK(read_u32_test(g_ps.settings_row.data(), 0x20u) == 0u);
    CHECK(g_ps.settings_row[0x69u] == 1u);
    const void* bound = nullptr;
    std::memcpy(&bound, g_ps.settings_reference.data() + 0x10u, sizeof(bound));
    CHECK(bound == &runtime.settings_values[0]);
    return true;
}

bool test_pause_parser_detour()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    runtime.pause_ready = true;
    game_ui_set_override_ready(runtime, false);
    const auto* api = make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    int warnings = 0;
    runtime.log = [](void* user, const char*) noexcept { ++*static_cast<int*>(user); };
    runtime.log_user = &warnings;

    // The title forwards the same UI hooks before any rows have been registered.
    auto* const unreadable = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u));
    game_ui_pause_parse_array(nullptr, unreadable, nullptr);
    game_ui_pause_attach(nullptr, unreadable, 0u);
    game_ui_pause_send(unreadable, unreadable);
    CHECK(game_ui_pause_route(nullptr, unreadable) == 7);
    CHECK(g_ps.pause_parse_calls == 1 && g_ps.pause_attach_calls == 1 &&
          g_ps.pause_send_calls == 1 && g_ps.pause_route_calls == 1);
    CHECK(runtime.pause_ready.load() && warnings == 0);

    uint32_t id = 0u;
    CHECK(api->pause_row_add(api->ctx, "LARP", &id) == VISE_OK);

    alignas(8) std::array<uint8_t, 0x68> source{};
    std::array<std::array<uint8_t, 0x68>, 7> children{};
    // Each row/stack child needs at least three leaf children; the shape check
    // counts them by walking +0x48/+0x30, not a fixed count offset.
    std::array<std::array<std::array<uint8_t, 0x40>, 3>, 7> leaves{};
    const auto putptr = [](void* base, std::size_t offset, void* v) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
    };
    for (std::size_t i = 0; i + 1u < children.size(); ++i) {
        putptr(children[i].data(), 0x30u, children[i + 1u].data());
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        putptr(children[i].data(), 0x48u, leaves[i][0].data());
        for (std::size_t j = 0; j + 1u < leaves[i].size(); ++j)
            putptr(leaves[i][j].data(), 0x30u, leaves[i][j + 1u].data());
    }
    putptr(source.data(), 0x48u, children[0].data());
    // The list is the Children array of a stack panel item (its parent, +0x28).
    alignas(8) std::array<uint8_t, 0x68> item{};
    putptr(source.data(), 0x28u, item.data());

    for (int i = 0; i < 1400; ++i)
        game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_parse_calls == 1401);
    CHECK(g_ps.pause_copies == 1);
    CHECK(g_ps.pause_inserts == 1);
    CHECK(warnings == 0);
    CHECK(api->pause_row_remove(api->ctx, id) == VISE_OK);
    CHECK(api->pause_row_add(api->ctx, "LARP", &id) == VISE_OK);
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_inserts == 1);

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
    runtime.game.pause_copy_element = [](void*) -> void* {
#if defined(_WIN32)
        const volatile uintptr_t unreadable_address = 0u;
        return *reinterpret_cast<void* const volatile*>(unreadable_address);
#else
        std::raise(SIGSEGV);
        return nullptr;
#endif
    };
    // A real fault still warns at warn, but is suppressed by the configured error threshold.
    auto fault_sources = std::array{source, source};
    std::size_t next_source = 0u;
    for (const auto* const ini : {"log_level = warn", "log_level = error"}) {
        const auto config = parse_core_config(ini);
        CHECK(config.ok);
        runtime.min_log_level.store(config.config.min_log_level);
        game_ui_pause_parse_array(nullptr, fault_sources[next_source++].data(), nullptr);
        CHECK(!runtime.pause_ready.load());
        CHECK(warnings == 1);
        game_ui_set_pause_ready(runtime, true);
    }
#endif
    set_fake_pause_trampolines(false);
    return true;
}

// A screen the title loads at boot has a rage__fwuiGrid whose Children array also has
// seven children ending in a stack panel. It is not the pause list: a row copied into it
// doubled the phone home's app-name pill. Only a stack panel item's list gets rows.
bool test_pause_parser_grid_look_alike()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    std::vector<std::string> logs;
    runtime.log = [](void* user, const char* text) noexcept {
        try {
            static_cast<std::vector<std::string>*>(user)->emplace_back(text ? text : "");
        } catch (...) {
        }
    };
    runtime.log_user = &logs;
    runtime.pause_symbols_ok = true;
    runtime.pause_ready = true;
    game_ui_set_override_ready(runtime, false);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;
    CHECK(api->pause_row_add(api->ctx, "LARP", &id) == VISE_OK);
    set_fake_pause_trampolines(true);
    const auto putptr = [](void* base, std::size_t offset, void* v) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
    };

    // Two lists of the pause list's shape: seven children with three leaves each, the
    // seventh a stack panel (the fake calls every element one but the grid).
    struct List {
        alignas(8) std::array<uint8_t, 0x68> source{};
        std::array<std::array<uint8_t, 0x68>, 7> children{};
        std::array<std::array<std::array<uint8_t, 0x40>, 3>, 7> leaves{};
    };
    std::array<List, 2> lists{};
    for (auto& list : lists) {
        for (std::size_t i = 0; i < list.children.size(); ++i) {
            if (i + 1u < list.children.size())
                putptr(list.children[i].data(), 0x30u, list.children[i + 1u].data());
            putptr(list.children[i].data(), 0x48u, list.leaves[i][0].data());
            for (std::size_t j = 0; j + 1u < list.leaves[i].size(); ++j)
                putptr(list.leaves[i][j].data(), 0x30u, list.leaves[i][j + 1u].data());
        }
        putptr(list.source.data(), 0x48u, list.children[0].data());
    }

    // The first is the Children array of a grid item, the second of no item at all.
    alignas(8) std::array<uint8_t, 0x68> grid{};
    g_ps.grid_element = grid.data();
    putptr(lists[0].source.data(), 0x28u, grid.data());
    game_ui_pause_parse_array(nullptr, lists[0].source.data(), nullptr);
    game_ui_pause_parse_array(nullptr, lists[1].source.data(), nullptr);

    // Both were read by the title as they are: nothing copied, nothing inserted.
    CHECK(g_ps.pause_parse_calls == 2);
    CHECK(g_ps.pause_copies == 0 && g_ps.pause_inserts == 0);
    CHECK(runtime.pause_source_next.load() == 0u);
    CHECK(runtime.pause_ready.load());
    bool reported = false;
    for (const auto& line : logs)
        reported = reported || line.find("left alone") != std::string::npos;
    CHECK(reported);

    // The same list in a stack panel item is the pause list.
    alignas(8) std::array<uint8_t, 0x68> stack{};
    putptr(lists[1].source.data(), 0x28u, stack.data());
    game_ui_pause_parse_array(nullptr, lists[1].source.data(), nullptr);
    CHECK(g_ps.pause_parse_calls == 3);
    CHECK(g_ps.pause_copies == 1 && g_ps.pause_inserts == 1);
    CHECK(runtime.pause_source_next.load() == 1u);
    CHECK(api->pause_row_remove(api->ctx, id) == VISE_OK);
    set_fake_pause_trampolines(false);
    g_ps.grid_element = nullptr;
    return true;
}

// The parser the detour sits on is the title's general array reader, so it is also handed
// arrays of plain values. Those have no child nodes: +0x50 holds the raw bytes and +0x58
// their size (flag 0x20 at +0x1A). The bytes are not node pointers, and a node that is not
// a layout source must not be followed into unmapped memory.
bool test_pause_parser_other_arrays()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    runtime.pause_ready = true;
    game_ui_set_override_ready(runtime, false);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;
    CHECK(api->pause_row_add(api->ctx, "LARP", &id) == VISE_OK);
    set_fake_pause_trampolines(true);
    int warnings = 0;
    runtime.log = [](void* user, const char*) noexcept { ++*static_cast<int*>(user); };
    runtime.log_user = &warnings;
    const auto putptr = [](void* base, std::size_t offset, void* v) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
    };

    // An array of plain values, for each size the detour looks at (6..9; 7 is the pause
    // list's child count).
    alignas(8) std::array<uint8_t, 0x80> bytes{};
    bytes.fill(0xFFu);
    int parsed = 0;
    for (uint32_t size = 6u; size <= 9u; ++size) {
        alignas(8) std::array<uint8_t, 0x68> values{};
        values[0x1Au] = 0x20u;
        putptr(values.data(), 0x50u, bytes.data());
        std::memcpy(values.data() + 0x58u, &size, sizeof(size));
        game_ui_pause_parse_array(nullptr, values.data(), nullptr);
        CHECK(g_ps.pause_parse_calls == ++parsed);
    }

    // A node whose child link does not point at a node.
    alignas(8) std::array<uint8_t, 0x68> stray{};
    putptr(stray.data(), 0x48u, reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u)));
    game_ui_pause_parse_array(nullptr, stray.data(), nullptr);
    CHECK(g_ps.pause_parse_calls == ++parsed);

    // A chain of child nodes that leaves the nodes part way: the fourth child's sibling
    // link does not point at a node. Counting the children has to follow that link.
    alignas(8) std::array<uint8_t, 0x68> source{};
    std::array<std::array<uint8_t, 0x68>, 4> children{};
    std::array<std::array<uint8_t, 0x40>, 4> leaves{};
    for (std::size_t i = 0; i < children.size(); ++i) {
        putptr(children[i].data(), 0x48u, leaves[i].data());
        if (i + 1u < children.size())
            putptr(children[i].data(), 0x30u, children[i + 1u].data());
    }
    putptr(children.back().data(), 0x30u,
           reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u)));
    putptr(source.data(), 0x48u, children[0].data());
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_parse_calls == ++parsed);

    // Unrelated six-child layouts used to warn on every parse, even with no fault.
    std::array<std::array<uint8_t, 0x68>, 2> extra_children{};
    putptr(children.back().data(), 0x30u, extra_children.front().data());
    putptr(extra_children.front().data(), 0x30u, extra_children.back().data());
    for (int i = 0; i < 1400; ++i)
        game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_parse_calls == parsed + 1400);

    // None of them is the pause list, and the pause rows stay on.
    CHECK(g_ps.pause_copies == 0 && g_ps.pause_inserts == 0);
    CHECK(warnings == 0);
    CHECK(runtime.pause_ready.load());
    set_fake_pause_trampolines(false);
    return true;
}

bool test_pause_visibility_predicate()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    (void)make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    // Live 1.0.2.1 (read from memory in game): the image slot at 0x0999ABD8
    // holds a pointer to the HUD screen manager, whose 16-byte entries are at
    // +0x20 and their u16 count at +0x28.
    alignas(8) std::array<uint8_t, 0x40> slot{};
    alignas(8) std::array<uint8_t, 0x40> manager{};
    alignas(8) std::array<uint8_t, 0x10> entry{};
    alignas(8) std::array<uint8_t, 0x48> component{};
    runtime.image_base = reinterpret_cast<uintptr_t>(slot.data()) - 0x0999ABD8u;
    const uint16_t one = 1u;
    const uint32_t pause_hash = 0x01C46AD2u;
    void* manager_pointer = manager.data();
    void* entries = entry.data();
    void* widget = component.data();
    std::memcpy(slot.data(), &manager_pointer, sizeof(manager_pointer));
    std::memcpy(manager.data() + 0x20u, &entries, sizeof(entries));
    std::memcpy(manager.data() + 0x28u, &one, sizeof(one));
    std::memcpy(entry.data(), &pause_hash, sizeof(pause_hash));
    std::memcpy(entry.data() + 8u, &widget, sizeof(widget));
    const auto probe = [&]() {
        (void)game_ui_pause_route(nullptr, nullptr);
        return runtime.pause_open;
    };
    CHECK(!probe()); // Component state must be 2.
    component[0x3Au] = 2u;
    CHECK(probe());
    component[0x38u] = 1u;
    CHECK(!probe());
    component[0x38u] = 0u;
    for (uint32_t visibility = 0u; visibility < 8u; ++visibility) {
        std::memcpy(component.data() + 0x34u, &visibility, sizeof(visibility));
        CHECK(probe() == ((visibility & 2u) != 0u || (visibility & 1u) == 0u));
    }
    // The bytes read in game: the screen's own hash at +0x30, visibility 0x188,
    // hidden 0, and state 1 during play, 2 with the pause menu shown.
    const uint64_t live_hash_visibility = 0x0000018801C46AD2ull;
    std::memcpy(component.data() + 0x30u, &live_hash_visibility, sizeof(live_hash_visibility));
    component[0x3Au] = 1u;
    CHECK(!probe());
    component[0x3Au] = 2u;
    CHECK(probe());
    // 0x052295A0's own +0x1C/+0x20/+0x22 count from component +0x18 (vtable
    // slot +0x28, 0x04DF8430, returns this + 0x18): read from the table's
    // pointer they do not gate visibility.
    component[0x3Au] = 1u;
    component[0x22u] = 2u;
    CHECK(!probe());
    component[0x20u] = 0x80u;
    component[0x3Au] = 2u;
    CHECK(probe());
    component[0x20u] = 0u;
    // The slot holds the manager's pointer: a table laid out at the slot itself
    // is not read (its component would pass the old offsets).
    void* const no_manager = nullptr;
    std::memcpy(slot.data(), &no_manager, sizeof(no_manager));
    std::memcpy(slot.data() + 0x20u, &entries, sizeof(entries));
    std::memcpy(slot.data() + 0x28u, &one, sizeof(one));
    CHECK(!probe());
    std::memcpy(slot.data(), &manager_pointer, sizeof(manager_pointer));
    CHECK(probe());
    component[0x22u] = 0u;
    entry[0] ^= 1u;
    CHECK(!probe());
    entry[0] ^= 1u;
    widget = nullptr;
    std::memcpy(entry.data() + 8u, &widget, sizeof(widget));
    CHECK(!probe());
    manager[0x28u] = 0u;
    CHECK(!probe());
    const uint16_t excessive = 513u;
    std::memcpy(manager.data() + 0x28u, &excessive, sizeof(excessive));
    CHECK(!probe());
#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
    runtime.image_base = 0x1000u;
    CHECK(!probe()); // Unreadable screen table fails closed.
#endif
    runtime.image_base = 0u;
    CHECK(!probe());
    set_fake_pause_trampolines(false);
    return true;
}

// Accept on a plugin row and on a script row through VISE's own visibility
// reading of the screen table (no pause_is_open stand-in). With the table
// misread, every row's Accept fell through to the cloned stock row (#344).
bool test_pause_accept_with_screen_table()
{
    reset_fake();
    game_ui_page_events_reset();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    alignas(8) std::array<uint8_t, 0x40> slot{};
    alignas(8) std::array<uint8_t, 0x40> manager{};
    alignas(8) std::array<uint8_t, 0x10> entry{};
    alignas(8) std::array<uint8_t, 0x48> component{};
    runtime.image_base = reinterpret_cast<uintptr_t>(slot.data()) - 0x0999ABD8u;
    const uint16_t one = 1u;
    const uint32_t pause_hash = 0x01C46AD2u;
    void* manager_pointer = manager.data();
    void* entries = entry.data();
    void* screen = component.data();
    std::memcpy(slot.data(), &manager_pointer, sizeof(manager_pointer));
    std::memcpy(manager.data() + 0x20u, &entries, sizeof(entries));
    std::memcpy(manager.data() + 0x28u, &one, sizeof(one));
    std::memcpy(entry.data(), &pause_hash, sizeof(pause_hash));
    std::memcpy(entry.data() + 8u, &screen, sizeof(screen));
    const uint64_t live_hash_visibility = 0x0000018801C46AD2ull;
    std::memcpy(component.data() + 0x30u, &live_hash_visibility, sizeof(live_hash_visibility));
    const auto show_pause_menu = [&](bool shown) {
        component[0x3Au] = static_cast<uint8_t>(shown ? 2u : 1u);
    };
    show_pause_menu(false);

    runtime.pause_symbols_ok = true;
    runtime.page_ready = true;
    game_ui_set_pause_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    uint32_t plugin_row = 0u;
    CHECK(game_ui_pause_plugin_row_add(runtime, "Plugin row", &plugin_row) == VISE_OK);
    uint32_t script_row = 0u;
    CHECK(api->pause_row_add(api->ctx, "Script row", &script_row) == VISE_OK);
    CHECK(runtime.pause_rows[0].id == plugin_row && runtime.pause_rows[1].id == script_row);

    struct Harness {
        uint32_t row = 0u;
        int selects = 0;
    } harness{plugin_row, 0};
    game_ui_set_pause_callbacks(
        runtime,
        [](void* user, uint32_t row_id) noexcept -> int32_t {
            auto& h = *static_cast<Harness*>(user);
            if (row_id != h.row)
                return 0;
            ++h.selects;
            return 1;
        },
        nullptr, nullptr, &harness);

    alignas(8) std::array<uint8_t, 0x200> plugin_widget{};
    alignas(8) std::array<uint8_t, 0x200> script_widget{};
    void* row_vtable = reinterpret_cast<void*>(static_cast<uintptr_t>(
        runtime.image_base + 0x6310470u));
    std::memcpy(plugin_widget.data(), &row_vtable, sizeof(row_vtable));
    std::memcpy(script_widget.data(), &row_vtable, sizeof(row_vtable));
    const auto attach = [&]() {
        runtime.pause_rows[0].widget = plugin_widget.data();
        runtime.pause_rows[1].widget = script_widget.data();
    };
    const auto message = [&](uint32_t rva) { return runtime.image_base + rva; };
    uint64_t focus = message(0x6317300u);
    uint64_t accept = message(0x6318160u);
    uint64_t navigate = message(0x63179F0u); // the Down press's event in game
    alignas(8) std::array<uint8_t, 0x38> router{};
    const uint32_t binding_counts[3] = {2u, 2u, 1u}; // as read in game
    std::memcpy(router.data() + 0x0Cu, &binding_counts[0], sizeof(uint32_t));
    std::memcpy(router.data() + 0x1Cu, &binding_counts[1], sizeof(uint32_t));
    std::memcpy(router.data() + 0x2Cu, &binding_counts[2], sizeof(uint32_t));
    // In game the pause list's router delivers a row's focus inside its own
    // dispatch of the navigation event, and the Accept comes through it too.
    // While it moves focus its second binding list reads 0: (2,0,1) at
    // FocusGained, (2,2,1) again once the dispatch returns and at the Accept.
    g_ps.rebind_on_focus = true;
    const auto focus_row = [&](void* widget) {
        g_ps.focus_widget = widget;
        g_ps.focus_message = &focus;
        (void)game_ui_pause_route(router.data(), &navigate);
    };

    // Shown: the plugin row's Accept reaches on_select and is consumed.
    show_pause_menu(true);
    attach();
    focus_row(plugin_widget.data());
    CHECK(runtime.pause_open && runtime.pause_focus_live && runtime.pause_focused == 0);
    CHECK((runtime.pause_router_counts == std::array<uint32_t, 3>{2u, 2u, 1u}));
    CHECK(runtime.pause_router == router.data() && !runtime.pause_router_stamp_pending);
    const int routed = g_ps.pause_route_calls;
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(harness.selects == 1 && g_ps.pause_route_calls == routed);

    // The same router address bound for another list (the Settings page's
    // router read (10,2,1) in game) is not the focus's router any more.
    focus_row(plugin_widget.data());
    const uint32_t other_list = 10u;
    std::memcpy(router.data() + 0x0Cu, &other_list, sizeof(other_list));
    CHECK(game_ui_pause_route(router.data(), &accept) == 7);
    CHECK(harness.selects == 1 && runtime.pause_focused == -1);
    std::memcpy(router.data() + 0x0Cu, &binding_counts[0], sizeof(uint32_t));

    // Shown: the script row's Accept opens its page instead of the stock row's.
    focus_row(script_widget.data());
    CHECK(runtime.pause_focused == 1 && runtime.pause_focus_live);
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(g_fake.page_push_calls == 1 && runtime.pause_rows[1].page != 0u);
    CHECK(harness.selects == 1);
    CHECK(api->pause_row_remove(api->ctx, script_row) == VISE_OK);
    game_ui_page_events_reset();

    // During play (state 1) the same presses go to the game, and focus is not kept.
    show_pause_menu(false);
    attach();
    focus_row(plugin_widget.data());
    CHECK(!runtime.pause_open && runtime.pause_focused == -1 && !runtime.pause_focus_live);
    CHECK(game_ui_pause_route(router.data(), &accept) == 7);
    CHECK(harness.selects == 1);

    // Shown again: a fresh focus arms Accept once more.
    show_pause_menu(true);
    attach();
    focus_row(plugin_widget.data());
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(harness.selects == 2);

    // A route call nested in the router's own dispatch, made while the list is
    // still empty, leaves the stamp to that dispatch: (2,2,1) once it returns.
    g_ps.reenter_route_event = &navigate;
    focus_row(plugin_widget.data());
    g_ps.reenter_route_event = nullptr;
    CHECK((runtime.pause_router_counts == std::array<uint32_t, 3>{2u, 2u, 1u}));
    CHECK(runtime.pause_router == router.data() && !runtime.pause_router_stamp_pending);
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(harness.selects == 3);

    std::array<std::array<uint8_t, 0x200>, 2> extra_widgets{};
    std::array<uint32_t, 2> extra_ids{};
    for (std::size_t i = 0u; i < extra_widgets.size(); ++i) {
        CHECK(game_ui_pause_plugin_row_add(runtime, i == 0u ? "Other mod settings" : "Another mod settings", &extra_ids[i]) == VISE_OK);
        std::memcpy(extra_widgets[i].data(), &row_vtable, sizeof(row_vtable));
        // The script row was removed, so these occupy slots 1 and 2.
        runtime.pause_rows[i + 1u].widget = extra_widgets[i].data();
    }
    const auto select_unhandled = [](void* user, uint32_t row_id) noexcept -> int32_t {
        *static_cast<uint32_t*>(user) = row_id;
        return 0;
    };
    uint32_t selected_id = 0u;
    game_ui_set_pause_callbacks(runtime, select_unhandled, nullptr, nullptr, &selected_id);
    for (std::size_t i = 0u; i < extra_widgets.size(); ++i) {
        *reinterpret_cast<uint32_t*>(plugin_widget.data() + 0x148u) = 0x2000u;
        for (auto& widget : extra_widgets)
            *reinterpret_cast<uint32_t*>(widget.data() + 0x148u) = 0x2000u;
        focus_row(extra_widgets[i].data());
        CHECK(runtime.pause_focused == static_cast<int32_t>(i + 1u));
        CHECK(read_u32_test(plugin_widget.data(), 0x148u) == 0u &&
              read_u32_test(extra_widgets[1u - i].data(), 0x148u) == 0u);
        const int before = g_ps.pause_route_calls;
        CHECK(game_ui_pause_route(router.data(), &accept) == 1);
        CHECK(selected_id == extra_ids[i] && g_ps.pause_route_calls == before);
        game_ui_pause_send(plugin_widget.data(), &focus); // late loss for another row follows
        uint64_t lost = message(0x6317340u);
        game_ui_pause_send(extra_widgets[i].data(), &lost);
        CHECK(runtime.pause_focused == 0);
    }
    game_ui_set_pause_callbacks(runtime, nullptr, nullptr, nullptr, nullptr);
    const int before = g_ps.pause_route_calls;
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(g_ps.pause_route_calls == before);

    game_ui_set_pause_callbacks(runtime, nullptr, nullptr, nullptr, nullptr);
    set_fake_pause_trampolines(false);
    return true;
}

bool test_pause_luau_router_gate()
{
    reset_fake();
    game_ui_page_events_reset();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    runtime.pause_symbols_ok = true;
    runtime.page_ready = true;
    runtime.game.pause_is_open = [] { return g_ps.pause_visible; };
    game_ui_set_pause_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    uint32_t id = 0u;
    CHECK(api->pause_row_add(api->ctx, "Script row", &id) == VISE_OK);
    alignas(8) std::array<uint8_t, 0x200> row{};
    alignas(8) std::array<uint8_t, 0x38> router{};
    alignas(8) std::array<uint8_t, 0x38> phone{};
    void* vtable = reinterpret_cast<void*>(static_cast<uintptr_t>(
        runtime.image_base + 0x6310470u));
    std::memcpy(row.data(), &vtable, sizeof(vtable));
    runtime.pause_rows[0].widget = row.data();
    const auto message = [&](uint32_t rva) {
        return runtime.image_base + rva;
    };
    uint64_t focus = message(0x6317300u);
    uint64_t accept = message(0x6318160u);
    const auto refocus = [&]() {
        g_ps.focus_widget = row.data();
        g_ps.focus_message = &focus;
        (void)game_ui_pause_route(router.data(), nullptr);
    };
    refocus();
    CHECK(runtime.pause_focus_live);
    CHECK(game_ui_pause_route(phone.data(), &accept) == 7);
    CHECK(g_fake.page_push_calls == 0 && runtime.pause_focused == -1);
    refocus();
    g_ps.pause_visible = false;
    CHECK(game_ui_pause_route(router.data(), &accept) == 7);
    CHECK(g_fake.page_push_calls == 0 && !runtime.pause_router);
    g_ps.pause_visible = true;
    runtime.pause_rows[0].widget = row.data();
    refocus();
    CHECK(game_ui_pause_route(router.data(), &accept) == 1);
    CHECK(g_fake.page_push_calls == 1 && runtime.pause_rows[0].page != 0u);
    CHECK(api->pause_row_remove(api->ctx, id) == VISE_OK);
    game_ui_page_events_reset();
    set_fake_pause_trampolines(false);
    return true;
}

bool test_pause_stock_icons()
{
    for (uint32_t stock = 0u; stock <= 5u; ++stock) {
        reset_fake();
        GameUiRuntime runtime{};
        configure_runtime(runtime, nullptr);
        runtime.image_base = 0x140000000ull;
        runtime.pause_symbols_ok = true;
        game_ui_set_pause_ready(runtime, true);
        (void)make_game_ui_api(runtime);
        set_fake_pause_trampolines(true);
        uint32_t id = 99u;
        CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Icon row", VISE_PAUSE_ICON_KEY,
            0u, 0u, &id) == VISE_ERR_NOT_SUPPORTED && id == 0u);
        CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Icon row", VISE_PAUSE_ICON_NONE,
            0u, 0u, &id) == VISE_ERR_NOT_SUPPORTED && id == 0u);
        CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Icon row", VISE_PAUSE_ICON_STOCK,
            6u, 0u, &id) == VISE_ERR_INVALID_ARG && id == 0u);
        CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Icon row", VISE_PAUSE_ICON_STOCK,
            stock, 0u, nullptr) == VISE_ERR_INVALID_ARG);
        CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Icon row", VISE_PAUSE_ICON_STOCK,
            stock, 0u, &id) == VISE_OK);
        CHECK(runtime.pause_rows[0].icon_index == stock);
        const auto putptr = [](void* base, std::size_t offset, void* value) {
            std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
        };
        const auto put32 = [](void* base, std::size_t offset, uint32_t value) {
            std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
        };
        std::array<uint8_t, 0x68> source{};
        std::array<std::array<uint8_t, 0x68>, 7> elements{};
        std::array<std::array<uint8_t, 0x68>, 7> leaves{};
        for (std::size_t i = 0u; i < elements.size(); ++i) {
            putptr(elements[i].data(), 0x48u, leaves[i].data());
            if (i + 1u < elements.size())
                putptr(elements[i].data(), 0x30u, elements[i + 1u].data());
        }
        putptr(source.data(), 0x48u, elements[0].data());
        alignas(8) std::array<uint8_t, 0x68> item{};
        putptr(source.data(), 0x28u, item.data());
        game_ui_pause_parse_array(nullptr, source.data(), nullptr);
        game_ui_pause_parse_array(nullptr, source.data(), nullptr);
        CHECK(g_ps.pause_copies == 1 && g_ps.pause_inserts == 1);
        CHECK(g_ps.pause_copy_sources[0] == elements[stock].data());

        // The runtime tree contains six stock rows and our clone, with several
        // text nodes. Only hashes also found on the chosen template are replaced.
        alignas(8) std::array<uint8_t, 0x200> panel{};
        std::array<std::array<uint8_t, 0x200>, 7> rows{};
        std::array<std::array<std::array<uint8_t, 0x200>, 3>, 7> text{};
        std::array<void*, 7> row_pointers{};
        std::array<std::array<void*, 3>, 7> text_pointers{};
        std::array<uint32_t, 6> titles{};
        for (std::size_t i = 0u; i < titles.size(); ++i)
            titles[i] = i == 5u ? 0x2226FB22u : 0x12340000u + static_cast<uint32_t>(i);
        const auto vtable = [&](uint32_t rva) {
            return reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base + rva));
        };
        for (std::size_t i = 0u; i < rows.size(); ++i) {
            row_pointers[i] = rows[i].data();
            putptr(rows[i].data(), 0u, vtable(0x6310470u));
            put32(rows[i].data(), 0x16Cu, 3u);
            putptr(rows[i].data(), 0x170u, text_pointers[i].data());
            const uint32_t index = i == 6u ? stock : static_cast<uint32_t>(i);
            for (std::size_t j = 0u; j < text[i].size(); ++j) {
                text_pointers[i][j] = text[i][j].data();
                putptr(text[i][j].data(), 0u, vtable(j == 1u ? 0x61A38E0u : 0x61A2C90u));
                const uint32_t hash = j == 0u ? titles[index] :
                    (j == 1u ? 0x43210000u + index : (i == 6u ? 0xBADu : 0xABCu));
                put32(text[i][j].data(), 0x198u, hash);
                putptr(text[i][j].data(), 0x190u, &panel);
            }
        }
        putptr(panel.data(), 0u, vtable(0x631AD00u));
        put32(panel.data(), 0x16Cu, static_cast<uint32_t>(rows.size()));
        putptr(panel.data(), 0x170u, row_pointers.data());
        put32(rows[6].data(), 0x148u, 0xA0002001u);
        game_ui_pause_attach(nullptr, panel.data(), 0u);
        CHECK(runtime.pause_ready.load() && runtime.pause_rows[0].widget == rows[6].data());
        CHECK(read_u32_test(text[6][0].data(), 0x198u) == runtime.pause_rows[0].label);
        CHECK(read_u32_test(text[6][1].data(), 0x198u) == runtime.pause_rows[0].label);
        CHECK(read_u32_test(text[6][2].data(), 0x198u) == 0xBADu);
        CHECK(read_u32_test(rows[6].data(), 0x148u) == 0xA0000001u);
        void* resolved = &panel;
        std::memcpy(&resolved, text[6][0].data() + 0x190u, sizeof(resolved));
        CHECK(resolved == nullptr);
        for (std::size_t i = 0u; i < titles.size(); ++i)
            CHECK(read_u32_test(text[i][0].data(), 0x198u) == titles[i]);
        CHECK(game_ui_pause_plugin_row_remove(runtime, id) == VISE_OK);
        set_fake_pause_trampolines(false);
    }
    return true;
}

bool test_pause_identity_and_snapshot()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    runtime.pause_symbols_ok = true;
    game_ui_set_pause_ready(runtime, true);
    (void)make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    uint32_t quit = 0u, game = 0u, settings = 0u;
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Quit", VISE_PAUSE_ICON_STOCK, 1u, 0u, &quit) == VISE_OK);
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Game", VISE_PAUSE_ICON_STOCK, 1u, 0u, &game) == VISE_OK);
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Settings", VISE_PAUSE_ICON_DEFAULT,
                                               5u, 0u, &settings) == VISE_OK);
    const uint32_t game_label = runtime.pause_rows[1].label;
    const auto putptr = [](void* base, std::size_t offset, void* value) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
    };
    const auto put32 = [](void* base, std::size_t offset, uint32_t value) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
    };
    const auto put64 = [](void* base, std::size_t offset, uint64_t value) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
    };
    std::array<uint8_t, 0x68> source{};
    std::array<std::array<uint8_t, 0x68>, 7> elements{};
    std::array<std::array<uint8_t, 0x68>, 7> leaves{};
    std::array<std::array<char, 64>, 7> names{};
    const char* stock_names[] = {"PREFAB_List_Item_Map", "PREFAB_List_Item_Game",
                                 "PREFAB_List_Item_Offers", "PREFAB_List_Item_Help",
                                 "PREFAB_List_Item_PhotoMode", "PREFAB_List_Item_Settings", "Stack"};
    static char name_tag[] = "Name";
    for (std::size_t i = 0; i < elements.size(); ++i) {
        putptr(elements[i].data(), 0x48u, leaves[i].data());
        if (i + 1u < elements.size()) putptr(elements[i].data(), 0x30u, elements[i + 1u].data());
        std::snprintf(names[i].data(), names[i].size(), "%s", stock_names[i]);
        putptr(leaves[i].data(), 0u, name_tag);
        putptr(leaves[i].data(), 0x50u, names[i].data());
        leaves[i][0x1au] = 0x20u;
        put32(leaves[i].data(), 0x58u, static_cast<uint32_t>(std::strlen(names[i].data()) + 2u));
        put32(leaves[i].data(), 0x5cu, static_cast<uint32_t>(names[i].size()));
    }
    putptr(source.data(), 0x48u, elements[0].data());
    std::array<uint8_t, 0x68> parent{};
    putptr(source.data(), 0x28u, parent.data());
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_copies == 3 && g_ps.pause_inserts == 3);
    CHECK(g_ps.pause_copy_sources[0] == elements[1].data());
    CHECK(g_ps.pause_copy_sources[1] == elements[1].data());
    CHECK(g_ps.pause_copy_sources[2] == elements[5].data());
    CHECK(std::strcmp(g_ps.pause_copy_names[0].data(), stock_names[5]) != 0);
    CHECK(std::strcmp(g_ps.pause_copy_names[1].data(), stock_names[5]) != 0);
    CHECK(std::strcmp(g_ps.pause_copy_names[1].data(), g_ps.pause_copy_names[2].data()) != 0);
    CHECK(runtime.pause_build.valid && runtime.pause_build.count == 3u);
    CHECK(game_ui_pause_plugin_row_remove(runtime, game) == VISE_OK);
    uint32_t newcomer = 0u;
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Newcomer", VISE_PAUSE_ICON_DEFAULT,
                                               5u, 0u, &newcomer) == VISE_OK);

    std::array<uint8_t, 0x200> panel{};
    std::array<std::array<uint8_t, 0x200>, 9> rows{};
    std::array<std::array<uint8_t, 0x200>, 9> labels{};
    std::array<std::array<std::array<uint8_t, 0x1a0>, 2>, 9> icons{};
    std::array<void*, 9> row_pointers{};
    std::array<std::array<void*, 3>, 9> children{};
    const auto vtable = [&](uint32_t rva) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base + rva));
    };
    for (std::size_t i = 0; i < rows.size(); ++i) {
        row_pointers[i] = rows[i].data();
        putptr(rows[i].data(), 0u, vtable(0x6310470u));
        put32(rows[i].data(), 0x16cu, 3u);
        putptr(rows[i].data(), 0x170u, children[i].data());
        children[i][0] = labels[i].data();
        putptr(labels[i].data(), 0u, vtable(0x61A2C90u));
        const auto source_index = i >= 6u ? (i < 8u ? 1u : 5u) : i;
        put32(labels[i].data(), 0x198u, source_index == 5u ? 0x2226FB22u : 0x12340000u + static_cast<uint32_t>(source_index));
        for (std::size_t j = 0; j < 2; ++j) {
            children[i][j + 1u] = icons[i][j].data();
            putptr(icons[i][j].data(), 0u, vtable(0x619DBA0u));
            put64(icons[i][j].data(), 0x188u, 0xF12C8D5E71C5119Bull);
            put32(icons[i][j].data(), 0x190u, source_index == 1u
                ? (j == 0u ? 0x49F450F8u : 0x93D02962u)
                : (j == 0u ? 0xEEEF2841u : 0xB832F9A3u));
        }
    }
    putptr(panel.data(), 0u, vtable(0x631AD00u));
    put32(panel.data(), 0x16cu, 9u);
    putptr(panel.data(), 0x170u, row_pointers.data());
    game_ui_pause_attach(nullptr, panel.data(), 0u);
    CHECK(runtime.pause_rows[1].widget == nullptr);
    CHECK(runtime.pause_rows[2].widget == rows[8].data());
    CHECK(runtime.pause_rows[0].widget == rows[6].data());
    CHECK(read_u32_test(labels[7].data(), 0x198u) == game_label);
    CHECK(!runtime.pause_build.valid);
    CHECK(read_u32_test(icons[6][0].data(), 0x190u) == 0x49F450F8u);
    CHECK(read_u32_test(icons[7][0].data(), 0x190u) == 0x49F450F8u);
    CHECK(read_u32_test(icons[8][0].data(), 0x190u) == 0xEEEF2841u);
    CHECK(std::strcmp(names[1].data(), stock_names[1]) == 0);
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(runtime.pause_build.valid && runtime.pause_build.count == 3u);
    CHECK(runtime.pause_build.rows[0].id == quit && runtime.pause_build.rows[1].id == settings &&
          runtime.pause_build.rows[2].id == newcomer); // reused slot still appends last
    CHECK(runtime.pause_build.rows[0].icon_index == 1u && runtime.pause_build.rows[1].icon_index == 5u);
    put32(panel.data(), 0x16cu, 6u);
    game_ui_pause_attach(nullptr, panel.data(), 0u);
    CHECK(!runtime.pause_rows[0].widget && !runtime.pause_rows[2].widget);
    set_fake_pause_trampolines(false);
    return true;
}

bool test_pause_empty_snapshot()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    game_ui_set_pause_ready(runtime, true);
    (void)make_game_ui_api(runtime);
    set_fake_pause_trampolines(true);
    alignas(8) std::array<uint8_t, 0x68> source{};
    std::array<std::array<uint8_t, 0x68>, 7> children{};
    std::array<std::array<std::array<uint8_t, 0x40>, 3>, 7> leaves{};
    const auto putptr = [](void* base, std::size_t offset, void* value) {
        std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
    };
    for (std::size_t i = 0u; i < children.size(); ++i) {
        putptr(children[i].data(), 0x48u, leaves[i][0].data());
        if (i + 1u < children.size())
            putptr(children[i].data(), 0x30u, children[i + 1u].data());
        for (std::size_t j = 0u; j + 1u < leaves[i].size(); ++j)
            putptr(leaves[i][j].data(), 0x30u, leaves[i][j + 1u].data());
    }
    putptr(source.data(), 0x48u, children[0].data());
    std::array<uint8_t, 0x68> parent{};
    putptr(source.data(), 0x28u, parent.data());
    uint32_t id = 0u;
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "Removed", VISE_PAUSE_ICON_DEFAULT,
                                               5u, 0u, &id) == VISE_OK);
    CHECK(game_ui_pause_plugin_row_remove(runtime, id) == VISE_OK);
    // Simulate a removal between the parser's atomic gate and its mutex-protected snapshot.
    runtime.pause_active_rows.store(1u, std::memory_order_release);
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_copies == 0 && g_ps.pause_inserts == 0);
    CHECK(!runtime.pause_build.valid && runtime.pause_build.count == 0u);
    runtime.pause_active_rows.store(0u, std::memory_order_release);
    CHECK(game_ui_pause_plugin_row_add_ex(runtime, "New", VISE_PAUSE_ICON_DEFAULT,
                                               5u, 0u, &id) == VISE_OK);
    game_ui_pause_parse_array(nullptr, source.data(), nullptr);
    CHECK(g_ps.pause_copies == 1 && g_ps.pause_inserts == 1);
    CHECK(runtime.pause_build.valid && runtime.pause_build.count == 1u);
    set_fake_pause_trampolines(false);
    return true;
}

// SET_MISSION_FLAG's setter, laid out as 1.0.2.1 has it, with the flag after it.
bool test_mission_flag_get()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    int32_t on = -1;
    CHECK(api->mission_flag_get(api->ctx, nullptr) == VISE_ERR_INVALID_ARG);
    runtime.image_base = 0u;
    CHECK(api->mission_flag_get(api->ctx, &on) == VISE_ERR_UNAVAILABLE);

    alignas(16) std::array<uint8_t, 48> code{};
    const uint8_t setter[15] = {0x38, 0x0D, 0, 0, 0, 0, 0x74, 0x06, 0x88, 0x0D, 0, 0, 0, 0, 0xC3};
    std::memcpy(code.data(), setter, sizeof(setter));
    const int32_t cmp_disp = 32 - 6;  // rip after the cmp
    const int32_t mov_disp = 32 - 14; // rip after the mov
    std::memcpy(code.data() + 2u, &cmp_disp, sizeof(cmp_disp));
    std::memcpy(code.data() + 10u, &mov_disp, sizeof(mov_disp));
    runtime.image_base = reinterpret_cast<uintptr_t>(code.data()) - 0x3E95DE0u;
    CHECK(api->mission_flag_get(api->ctx, &on) == VISE_OK && on == 0);
    code[32] = 1u;
    CHECK(api->mission_flag_get(api->ctx, &on) == VISE_OK && on == 1);

    // Displacements that disagree, or other code: not this build.
    const int32_t other_disp = mov_disp + 1;
    std::memcpy(code.data() + 10u, &other_disp, sizeof(other_disp));
    CHECK(api->mission_flag_get(api->ctx, &on) == VISE_ERR_NOT_SUPPORTED && on == 0);
    code[0] = 0x90u;
    CHECK(api->mission_flag_get(api->ctx, &on) == VISE_ERR_NOT_SUPPORTED);
    return true;
}

bool test_phone_app_grid(uint64_t grid_offset)
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t array[0x100]{};
    alignas(8) uint8_t wrappers[3][0x20]{};
    alignas(8) uint8_t items[3][0x30]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t item_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;
    *reinterpret_cast<void**>(home + 8u + grid_offset) = list;
    *reinterpret_cast<void**>(list + 8u) = array;
    *reinterpret_cast<uint32_t*>(list + 0x10u) = 2u;
    *reinterpret_cast<uint32_t*>(list + 0x14u) = 1u;
    // The stock grid's array length equals its used count (the real grid is
    // 14 in room 16); an append must grow it, not refuse on count == length.
    *reinterpret_cast<uint32_t*>(array + 0x8u) = 2u;
    *reinterpret_cast<uint32_t*>(array + 0xCu) = 16u;
    *reinterpret_cast<uint32_t*>(array + 0x10u) = 8u;
    *reinterpret_cast<uint32_t*>(array + 0x14u) = 1u;
    *reinterpret_cast<void**>(array + 0x20u) = wrapper_class;
    *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3300F2B0u;
    *reinterpret_cast<uint32_t*>(item_class + 0x18u) = 0x5E564F80u;
    for (uint32_t i = 0; i < 2u; ++i) {
        *reinterpret_cast<void**>(wrappers[i]) = wrapper_class;
        *reinterpret_cast<void**>(wrappers[i] + 8u) = items[i];
        *reinterpret_cast<void**>(items[i]) = item_class;
        *reinterpret_cast<uint32_t*>(items[i] + 8u) = 0x1000u + i;
        *reinterpret_cast<uint32_t*>(items[i] + 0xCu) = 0x2000u + i;
        *reinterpret_cast<uint64_t*>(items[i] + 0x10u) = 0x3000u + i;
        *reinterpret_cast<void**>(array + 0x28u + i * 8u) = wrappers[i];
    }

    uint64_t args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* cell[1] = {args};
    vise_gameui_phone_grid_v1 grid{};
    CHECK(api->size >= offsetof(vise_gameui_api_v1, phone_grid_snapshot) +
                       sizeof(api->phone_grid_snapshot));
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK);
    CHECK(status && std::strstr(status, "phone_grid_v1=ready") != nullptr);
    CHECK(api->phone_grid_snapshot != nullptr);
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_ERR_INVALID_ARG);
    grid.size = sizeof(grid);
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_ERR_UNAVAILABLE);
    game_ui_phone_register_object(cell, nullptr);
    CHECK(runtime.phone_home.load() == reinterpret_cast<uint64_t>(home) + 8u);
    if (grid_offset == 0x30u) {
        CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_ERR_UNAVAILABLE);
        uint64_t initial_clear[] = {reinterpret_cast<uint64_t>(home) + 8u + grid_offset};
        void* initial_cell[] = {initial_clear};
        *reinterpret_cast<uint32_t*>(list + 0x10u) = 0u;
        *reinterpret_cast<uint32_t*>(array + 0x8u) = 0u;
        *reinterpret_cast<uint32_t*>(array + 0x10u) = 4u;
        game_ui_phone_array_cleared(initial_cell, nullptr);
        CHECK(!runtime.phone_fill_active.load() && runtime.phone_grid_offset.load() == 0x28u);
        *reinterpret_cast<uint32_t*>(array + 0x10u) = 8u;
        *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3233D6B0u; // reminder, not grid
        game_ui_phone_array_cleared(initial_cell, nullptr);
        CHECK(!runtime.phone_fill_active.load() && runtime.phone_grid_offset.load() == 0x28u);
        CHECK(!runtime.phone_disabled.load());
        *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3300F2B0u;
        *reinterpret_cast<uint32_t*>(array + 0xCu) = 0u; // a typed empty array can grow during fill
        game_ui_phone_array_cleared(initial_cell, nullptr);
        CHECK(runtime.phone_fill_active.load() && runtime.phone_grid_offset.load() == grid_offset);
        *reinterpret_cast<uint32_t*>(list + 0x10u) = 2u;
        *reinterpret_cast<uint32_t*>(array + 0x8u) = 2u;
        *reinterpret_cast<uint32_t*>(array + 0xCu) = 16u;
        uint64_t close_fill[] = {0u, 0xA7853678ull, 0u};
        void* close_fill_cell[] = {close_fill};
        game_ui_phone_text_created(close_fill_cell, nullptr);
        CHECK(!runtime.phone_fill_active.load());
    }
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_OK);
    CHECK(grid.count == 2u && grid.list_changes == 1u && grid.focused_index == -1);
    CHECK(grid.inputs_enabled == 0u);
    CHECK(grid.tiles[0].app_id == 0x1000u && grid.tiles[0].label_hash == 0x2000u);
    CHECK(grid.tiles[0].icon_key == 0x3000u && grid.tiles[0].notification_visible == 0u);
    home[8 + 0x40] = home[8 + 0x90] = 1u;
    auto* const selected = reinterpret_cast<uint32_t*>(home + 8u + 0x44u);
    *selected = 0x2001u;
    items[1][0x18] = items[1][0x19] = 1u;
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_OK);
    CHECK(grid.inputs_enabled == 1u && grid.focused_index == 1);
    CHECK(grid.tiles[1].app_id == 0x1001u && grid.tiles[1].label_hash == 0x2001u);
    CHECK(grid.tiles[1].icon_key == 0x3001u && grid.tiles[1].enabled == 1u);
    CHECK(grid.tiles[1].notification_visible == 1u);
    *reinterpret_cast<uint32_t*>(items[0] + 0xCu) = 0x2001u;
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_OK && grid.focused_index == -1);
    *reinterpret_cast<uint32_t*>(items[0] + 0xCu) = 0x2000u;
    home[8 + 0x40] = home[8 + 0x90] = 0u;
    *selected = 0u;
    items[1][0x18] = items[1][0x19] = 0u;

    uint32_t id = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_demo", "VISE", 0xABCull, &id) == VISE_OK);
    CHECK(id != 0u);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 2u); // queued, not allocated

    // The grid clear opens the fill window; the card-count text call ends it.
    uint64_t clear_args[1] = {reinterpret_cast<uint64_t>(home) + 8u + grid_offset};
    void* clear_cell[1] = {clear_args};
    // Nearby fields and invalid alternate lists must never arm the fill window.
    const uint64_t valid_field = clear_args[0];
    clear_args[0] = reinterpret_cast<uint64_t>(home) + 8u + 0x38u;
    game_ui_phone_array_cleared(clear_cell, nullptr);
    CHECK(!runtime.phone_fill_active.load());
    CHECK(runtime.phone_grid_offset.load() == grid_offset);
    clear_args[0] = valid_field;
    game_ui_phone_array_cleared(clear_cell, nullptr);
    CHECK(runtime.phone_grid_offset.load() == grid_offset);
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_ERR_UNAVAILABLE);
    uint64_t text_args[3] = {0u, 0xA7853678ull, 0u};
    void* text_cell[1] = {text_args};
    game_ui_phone_text_created(text_cell, nullptr);

    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 3u);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x14u) == 2u);
    CHECK(*reinterpret_cast<uint32_t*>(array + 0x8u) == 3u);
    auto* const wrapper = *reinterpret_cast<uint8_t**>(array + 0x28u + 2u * 8u);
    CHECK(wrapper != nullptr);
    CHECK(*reinterpret_cast<void**>(wrapper) == wrapper_class);
    auto* const item = *reinterpret_cast<uint8_t**>(wrapper + 8u);
    CHECK(item != nullptr);
    CHECK(*reinterpret_cast<void**>(item) == item_class);
    CHECK(*reinterpret_cast<uint32_t*>(item + 8u) == id);
    CHECK(*reinterpret_cast<uint64_t*>(item + 0x10u) == 0xABCull);
    CHECK(item[0x18u] == 0u);
    CHECK(g_fake.phone_appended_calls == 1);
    CHECK(g_fake.phone_fields.size() >= 5u);
    CHECK(g_fake.phone_fields.back() ==
          reinterpret_cast<uint64_t>(home) + 8u + grid_offset);

    uint32_t opened = 17u;
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_ERR_NOT_SUPPORTED && opened == 0u);
    runtime.phone_event_symbols_ok = true;
    game_ui_set_phone_events_ready(runtime, true);
    const auto peek = +[](uint32_t, void*) -> uint8_t { return 1u; };
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));
    constexpr uint32_t channel = 0xC44A10D7u;
    uint8_t* fields = home + 8u;
    fields[0x40u] = 1u;
    *reinterpret_cast<uint32_t*>(fields + 0x44u) = 111u;
    *reinterpret_cast<uint32_t*>(fields + 0x48u) = 222u;
    const auto launch = [](uint32_t expected_type) {
        uint32_t accept[6] = {0xB841988Cu, 7u, 0xE15DE0A1u};
        return game_ui_phone_event_peek(channel, accept) == 1u &&
               accept[0] == expected_type && accept[1] == 7u && accept[2] == 0xE15DE0A1u;
    };
    CHECK(launch(0xB841988Cu));
    uint32_t focus[6] = {0x984750E7u, 2u, id};
    CHECK(game_ui_phone_event_peek(42u, focus) == 1u && focus[0] == 0x984750E7u);
    CHECK(game_ui_phone_event_peek(channel, focus) == 1u && focus[0] == 0u);
    CHECK(fields[0x90u] == 1u);
    CHECK(*reinterpret_cast<uint32_t*>(fields + 0x44u) ==
          *reinterpret_cast<uint32_t*>(item + 0xCu));
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == 0u);
    CHECK(launch(0u));
    CHECK(api->phone_grid_snapshot(api->ctx, &grid) == VISE_OK);
    CHECK(grid.count == 3u && grid.tiles[2].app_id == id && grid.focused_index == 2);
    // Reading the grid must not consume the pending open event.
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == id);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == 0u);
    uint32_t back[6] = {0xBB5C7348u, 0u, 0xDE4D21CBu};
    CHECK(game_ui_phone_event_peek(channel, back) == 1u && back[0] == 0xBB5C7348u);
    CHECK(*reinterpret_cast<uint32_t*>(fields + 0x44u) == 111u);
    CHECK(*reinterpret_cast<uint32_t*>(fields + 0x48u) == 222u);
    CHECK(fields[0x90u] == 0u);
    CHECK(launch(0xB841988Cu));
    uint32_t focus_again[6] = {0x984750E7u, 2u, id};
    CHECK(game_ui_phone_event_peek(channel, focus_again) == 1u && focus_again[0] == 0u);
    CHECK(launch(0u));
    uint32_t stock_focus[6] = {0x984750E7u, 0u, 0x1000u};
    CHECK(game_ui_phone_event_peek(channel, stock_focus) == 1u && stock_focus[0] == 0x984750E7u);
    CHECK(launch(0xB841988Cu));

    // Remove takes only our item out of the live grid.
    uint32_t focus_removed[6] = {0x984750E7u, 2u, id};
    CHECK(game_ui_phone_event_peek(channel, focus_removed) == 1u && focus_removed[0] == 0u);
    CHECK(api->phone_app_remove(api->ctx, id) == VISE_OK);
    CHECK(fields[0x90u] == 0u);
    CHECK(launch(0xB841988Cu));
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_ERR_NOT_FOUND && opened == 0u);
    game_ui_phone_event_original().store(nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 2u);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x14u) == 3u);
    CHECK(*reinterpret_cast<void**>(array + 0x28u + 2u * 8u) == nullptr);
    CHECK(g_fake.phone_removed_calls == 1);
    CHECK(g_fake.phone_removed_index == 2u);
    CHECK(api->phone_app_remove(api->ctx, id) == VISE_ERR_NOT_FOUND);

    // A missing icon cannot silently copy a stock tile.
    uint32_t stock = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_stock", "Stock", 0u, &stock) == VISE_ERR_INVALID_ARG);
    CHECK(stock == 0u);
    CHECK(api->phone_app_add(api->ctx, "vise_stock", "Stock", 0xB0Cull, &stock) == VISE_OK);
    CHECK(stock != 0u);
    uint64_t clear_stock[1] = {reinterpret_cast<uint64_t>(home) + 8u + grid_offset};
    void* clear_stock_cell[1] = {clear_stock};
    game_ui_phone_array_cleared(clear_stock_cell, nullptr);
    uint64_t text_stock[3] = {0u, 0xB779D600ull, 0u}; // "1 Notification"
    void* text_stock_cell[1] = {text_stock};
    game_ui_phone_text_created(text_stock_cell, nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 3u);
    auto* const stock_wrapper =
        *reinterpret_cast<uint8_t**>(array + 0x28u + 2u * 8u);
    CHECK(stock_wrapper != nullptr);
    auto* const stock_item = *reinterpret_cast<uint8_t**>(stock_wrapper + 8u);
    CHECK(stock_item != nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(stock_item + 8u) == stock);
    CHECK(*reinterpret_cast<uint64_t*>(stock_item + 0x10u) == 0xB0Cull);
    CHECK(stock_item[0x18u] == 0u);                                     // no dot
    CHECK(api->phone_app_remove(api->ctx, stock) == VISE_OK);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 2u);

    // A full storage refuses the append and leaves the app tracked.
    *reinterpret_cast<uint32_t*>(array + 0xCu) = 2u;
    uint32_t second = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_full", "Full", 0xABCu, &second) == VISE_OK);
    uint64_t clear2[1] = {reinterpret_cast<uint64_t>(home) + 8u + grid_offset};
    void* clear2_cell[1] = {clear2};
    game_ui_phone_array_cleared(clear2_cell, nullptr);
    uint64_t text2[3] = {0u, 0xA7853678ull, 0u};
    void* text2_cell[1] = {text2};
    game_ui_phone_text_created(text2_cell, nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 2u);
    CHECK(api->phone_app_remove(api->ctx, second) == VISE_OK);

    // Closed phone: the app is tracked for the next open but not drawn.
    uint64_t close_args[1] = {reinterpret_cast<uint64_t>(home)};
    void* close_cell[1] = {close_args};
    game_ui_phone_unregister_object(close_cell, nullptr);
    uint32_t third = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_later", "Later", 0xABCu, &third) ==
          VISE_ERR_UNAVAILABLE);
    CHECK(third != 0u);

    // A fill opened by the clear survives a new home registering afterwards;
    // the pending app from the closed phone lands in the new home's grid at
    // the fill end. This is the reopen path the game uses.
    alignas(8) uint8_t home2[0x100]{};
    alignas(8) uint8_t list2[0x20]{};
    alignas(8) uint8_t array2[0x100]{};
    alignas(8) uint8_t home3[0x100]{};
    alignas(8) uint8_t list3[0x20]{};
    alignas(8) uint8_t array3[0x100]{};
    for (uint8_t* h : {home2, home3})
        *reinterpret_cast<void**>(h) = home_class;
    *reinterpret_cast<void**>(home2 + 8u + grid_offset) = list2;
    *reinterpret_cast<void**>(home3 + 8u + grid_offset) = list3;
    for (uint8_t* l : {list2, list3}) {
        *reinterpret_cast<void**>(l + 8u) =
            l == list2 ? array2 : array3;
        *reinterpret_cast<uint32_t*>(l + 0x10u) = 2u;
        *reinterpret_cast<uint32_t*>(l + 0x14u) = 1u;
    }
    for (uint8_t* a : {array2, array3}) {
        *reinterpret_cast<uint32_t*>(a + 0x8u) = 2u;
        *reinterpret_cast<uint32_t*>(a + 0xCu) = 16u;
        *reinterpret_cast<uint32_t*>(a + 0x10u) = 8u;
        *reinterpret_cast<uint32_t*>(a + 0x14u) = 1u;
        *reinterpret_cast<void**>(a + 0x20u) = wrapper_class;
        for (uint32_t i = 0; i < 2u; ++i)
            *reinterpret_cast<void**>(a + 0x28u + i * 8u) = wrappers[i];
    }

    uint64_t args2[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home2)};
    void* cell2[1] = {args2};
    game_ui_phone_register_object(cell2, nullptr);
    uint32_t fourth = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_home2", "Home2", 0xABCu, &fourth) == VISE_OK);
    uint64_t clear3[1] = {reinterpret_cast<uint64_t>(home2) + 8u + grid_offset};
    void* clear3_cell[1] = {clear3};
    game_ui_phone_array_cleared(clear3_cell, nullptr);
    uint64_t args3[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home3)};
    void* cell3[1] = {args3};
    game_ui_phone_register_object(cell3, nullptr);
    uint64_t text3[3] = {0u, 0xCC808DDDull, 0u}; // "No Notifications"
    void* text3_cell[1] = {text3};
    game_ui_phone_text_created(text3_cell, nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(list3 + 0x10u) == 4u);
    auto* const landed_third =
        *reinterpret_cast<uint8_t**>(array3 + 0x28u + 2u * 8u);
    auto* const landed_fourth =
        *reinterpret_cast<uint8_t**>(array3 + 0x28u + 3u * 8u);
    CHECK(landed_third != nullptr && landed_fourth != nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(*reinterpret_cast<uint8_t**>(landed_third + 8u) + 8u) ==
          third);
    CHECK(*reinterpret_cast<uint32_t*>(*reinterpret_cast<uint8_t**>(landed_fourth + 8u) + 8u) ==
          fourth);
    CHECK(*reinterpret_cast<uint32_t*>(list2 + 0x10u) == 2u); // old grid untouched
    uint64_t close3[1] = {reinterpret_cast<uint64_t>(home3)};
    void* close3_cell[1] = {close3};
    game_ui_phone_unregister_object(close3_cell, nullptr);

    game_ui_set_phone_ready(runtime, false);
    return true;
}

// A clone tile carries a stock app's id: the phone opens that app from it.
// Its focus and launch go on to the script; the pill keeps our label against
// the script's own writes, and a lock shows the game's "not available" line.
bool test_phone_app_clone()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t array[0x100]{};
    alignas(8) uint8_t wrappers[2][0x20]{};
    alignas(8) uint8_t items[2][0x30]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t item_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;
    *reinterpret_cast<void**>(home + 8u + 0x28u) = list;
    *reinterpret_cast<void**>(list + 8u) = array;
    *reinterpret_cast<uint32_t*>(list + 0x10u) = 2u;
    *reinterpret_cast<uint32_t*>(list + 0x14u) = 1u;
    *reinterpret_cast<uint32_t*>(array + 0x8u) = 2u;
    *reinterpret_cast<uint32_t*>(array + 0xCu) = 16u;
    *reinterpret_cast<uint32_t*>(array + 0x10u) = 8u;
    *reinterpret_cast<uint32_t*>(array + 0x14u) = 1u;
    *reinterpret_cast<void**>(array + 0x20u) = wrapper_class;
    *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3300F2B0u;
    *reinterpret_cast<uint32_t*>(item_class + 0x18u) = 0x5E564F80u;
    constexpr uint32_t stock_id = 0x1001u;
    for (uint32_t i = 0; i < 2u; ++i) {
        *reinterpret_cast<void**>(wrappers[i]) = wrapper_class;
        *reinterpret_cast<void**>(wrappers[i] + 8u) = items[i];
        *reinterpret_cast<void**>(items[i]) = item_class;
        *reinterpret_cast<uint32_t*>(items[i] + 8u) = 0x1000u + i;
        *reinterpret_cast<uint32_t*>(items[i] + 0xCu) = 0x2000u + i;
        *reinterpret_cast<uint64_t*>(items[i] + 0x10u) = 0x3000u + i;
        *reinterpret_cast<void**>(array + 0x28u + i * 8u) = wrappers[i];
    }

    uint64_t args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* cell[1] = {args};
    game_ui_phone_register_object(cell, nullptr);

    uint32_t missing = 0u;
    CHECK(api->phone_app_add_clone(api->ctx, "vise_missing", "Missing", 0xABCull, 0x7777u,
                                   &missing) == VISE_OK);
    CHECK(missing != 0u);
    uint32_t id = 0u;
    CHECK(api->phone_app_add_clone(api->ctx, "vise_clone", "Clone", 0xABCull, stock_id, &id) ==
          VISE_OK);
    CHECK(id != 0u);
    uint32_t other = 0u;
    CHECK(api->phone_app_add_clone(api->ctx, "vise_own", "Own", 0xABCull, id, &other) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->phone_app_add_clone(api->ctx, "vise_twice", "Twice", 0xABCull, stock_id, &other) ==
          VISE_ERR_ALREADY_REGISTERED);

    uint64_t clear_args[1] = {reinterpret_cast<uint64_t>(home) + 8u + 0x28u};
    void* clear_cell[1] = {clear_args};
    game_ui_phone_array_cleared(clear_cell, nullptr);
    uint64_t text_args[3] = {0u, 0xA7853678ull, 0u};
    void* text_cell[1] = {text_args};
    game_ui_phone_text_created(text_cell, nullptr);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 3u);
    CHECK(api->phone_app_remove(api->ctx, missing) == VISE_OK);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 3u);
    auto* const wrapper = *reinterpret_cast<uint8_t**>(array + 0x28u + 2u * 8u);
    CHECK(wrapper != nullptr);
    auto* const item = *reinterpret_cast<uint8_t**>(wrapper + 8u);
    CHECK(*reinterpret_cast<uint32_t*>(item + 8u) == stock_id);
    CHECK(*reinterpret_cast<uint64_t*>(item + 0x10u) == 0xABCull);
    const uint32_t our_label = *reinterpret_cast<uint32_t*>(item + 0xCu);

    runtime.phone_event_symbols_ok = true;
    game_ui_set_phone_events_ready(runtime, true);
    const auto peek = +[](uint32_t, void*) -> uint8_t { return 1u; };
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));
    constexpr uint32_t channel = 0xC44A10D7u;
    uint8_t* fields = home + 8u;
    fields[0x40u] = 1u;
    *reinterpret_cast<uint32_t*>(fields + 0x44u) = 111u;
    *reinterpret_cast<uint32_t*>(fields + 0x48u) = 222u;
    fields[0x98u] = 1u;
    const auto label = [fields] { return *reinterpret_cast<uint32_t*>(fields + 0x44u); };
    const auto script_writes = [fields](uint64_t offset) {
        uint64_t field_args[1] = {reinterpret_cast<uint64_t>(fields) + offset};
        void* field_cell[1] = {field_args};
        game_ui_phone_field_changed(field_cell, nullptr);
    };

    // The stock tile with the same id is not ours.
    uint32_t stock_focus[6] = {0x984750E7u, 1u, stock_id};
    CHECK(game_ui_phone_event_peek(channel, stock_focus) == 1u && stock_focus[0] == 0x984750E7u);
    CHECK(label() == 111u);

    vise_gameui_phone_app_v1 selected{};
    CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_OK);
    CHECK(!selected.custom && selected.id == stock_id && selected.slot == 1u);

    // Our tile: the event goes on to the script, the pill names our app.
    uint32_t focus[6] = {0x984750E7u, 2u, stock_id};
    CHECK(game_ui_phone_event_peek(channel, focus) == 1u && focus[0] == 0x984750E7u);
    CHECK(label() == our_label && fields[0x90u] == 1u);
    CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_OK);
    CHECK(selected.custom && selected.id == id && selected.tile_id == stock_id &&
          selected.label_hash == our_label && selected.slot == 2u);
    CHECK(api->phone_open_app(api->ctx, id, nullptr) == VISE_ERR_NOT_SUPPORTED);
    // The script names the stock app it found; ours goes back.
    *reinterpret_cast<uint32_t*>(fields + 0x44u) = 333u;
    script_writes(0x44u);
    CHECK(label() == our_label);

    // A launch opens the stock app and is reported too.
    uint32_t accept[6] = {0xB841988Cu, 7u, 0xE15DE0A1u};
    // Both peeks pass through to the script, but the clone gets one notification.
    CHECK(game_ui_phone_event_peek(channel, accept) == 1u && accept[0] == 0xB841988Cu);
    CHECK(game_ui_phone_event_peek(channel, accept) == 1u && accept[0] == 0xB841988Cu);
    uint32_t opened = 0u;
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == id);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == 0u);

    // Once the app has handled the notification, another Accept is new
    // even if the script reuses the buffer without reporting an empty peek.
    CHECK(game_ui_phone_event_peek(channel, accept) == 1u && accept[0] == 0xB841988Cu);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == id);

    // A different input index in the same buffer is a distinct record.
    accept[1] = 8u;
    CHECK(game_ui_phone_event_peek(channel, accept) == 1u && accept[0] == 0xB841988Cu);
    accept[1] = 9u;
    CHECK(game_ui_phone_event_peek(channel, accept) == 1u && accept[0] == 0xB841988Cu);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == id);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == id);
    CHECK(api->phone_app_poll(api->ctx, id, &opened) == VISE_OK && opened == 0u);

    // Leaving our tile gives the pill the script's last words back.
    uint32_t lost[6] = {0xDA4D50F6u, 2u, stock_id};
    CHECK(game_ui_phone_event_peek(channel, lost) == 1u);
    CHECK(label() == 333u);
    script_writes(0x44u);
    CHECK(label() == 333u);

    // Locked: the lock line, and the app shown as not available.
    CHECK(api->phone_app_lock(api->ctx, id, 1) == VISE_OK);
    CHECK(api->phone_app_lock(api->ctx, 0x7777u, 1) == VISE_ERR_NOT_FOUND);
    uint32_t focus_locked[6] = {0x984750E7u, 2u, stock_id};
    CHECK(game_ui_phone_event_peek(channel, focus_locked) == 1u);
    CHECK(label() == 0x29A913F4u && *reinterpret_cast<uint32_t*>(fields + 0x48u) == 0xFF4552BEu);
    CHECK(fields[0x98u] == 0u);
    fields[0x98u] = 1u;
    script_writes(0x98u);
    CHECK(fields[0x98u] == 0u);
    uint32_t back[6] = {0xBB5C7348u, 0u, 0xDE4D21CBu};
    CHECK(game_ui_phone_event_peek(channel, back) == 1u);
    CHECK(label() == 333u && fields[0x98u] == 1u);
    game_ui_phone_event_original().store(nullptr);

    // A name update is queued. Removing the app still finds the landed tile,
    // even if the source tile changed before the grid rebuild.
    uint32_t updated = 0u;
    CHECK(api->phone_app_add_clone(api->ctx, "vise_clone", "Updated", 0xABCull, 0x1000u,
                                   &updated) == VISE_OK);
    CHECK(updated == id);
    *reinterpret_cast<uint32_t*>(items[1] + 8u) = 0x1002u;
    CHECK(api->phone_app_remove(api->ctx, id) == VISE_OK);
    CHECK(*reinterpret_cast<uint32_t*>(list + 0x10u) == 2u);
    CHECK(*reinterpret_cast<void**>(array + 0x28u + 1u * 8u) == wrappers[1]);
    CHECK(*reinterpret_cast<void**>(array + 0x28u + 2u * 8u) == nullptr);
    CHECK(g_fake.phone_removed_index == 2u);
    return true;
}

bool test_phone_stored_messages()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t count = 99u;
    CHECK(api->phone_messages(api->ctx, nullptr, 0u, &count) == VISE_ERR_NOT_SUPPORTED);
    CHECK(count == 0u);
    std::array<uint64_t, 64> heap{};
    std::array<uint64_t, 3> owner_class{0u, 0u, text_message_save_owner_type};
    std::array<uint64_t, 3> slot_class{0u, 0u, text_message_save_type};
    std::array<uint64_t, 10> threads{0xABC, 0u, 0xABC, 0u, uint64_t{2u} << 32u,
                                     0xDEF, 0u, 0xDEF, 0u, (uint64_t{1u} << 32u) | 2u};
    std::array<uint64_t, 4> tables{(uint64_t{3u} << 32u) | 7u, 0u,
                                   reinterpret_cast<uint64_t>(threads.data()), 2u};
    uint64_t root = reinterpret_cast<uint64_t>(tables.data());
    uint64_t base = reinterpret_cast<uint64_t>(heap.data());
    runtime.phone_messages = {reinterpret_cast<uint64_t>(&root), reinterpret_cast<uint64_t>(&base),
                              0x12340000u, +[](uint64_t, std::size_t) noexcept -> std::size_t {
                                  return 64u * sizeof(uint64_t);
                              }};
    heap[0] = reinterpret_cast<uint64_t>(owner_class.data());
    heap[1] = 7u;
    heap[2] = reinterpret_cast<uint64_t>(&heap[8]);
    heap[8] = runtime.phone_messages.array_type;
    heap[9] = (uint64_t{3u} << 32u) | 3u;
    heap[10] = 8u;
    heap[12] = reinterpret_cast<uint64_t>(slot_class.data());
    heap[13] = (uint64_t{text_message_shown_state} << 32u) | 0xFFEEDDCCu;
    heap[15] = (uint64_t{2u} << 32u) | 0x1234u;
    const auto saved = heap;
    vise_gameui_phone_message_v1 rows[2]{};
    CHECK(api->phone_messages(api->ctx, nullptr, 0u, &count) == VISE_OK && count == 2u);
    CHECK(api->phone_messages(api->ctx, rows, 1u, &count) == VISE_ERR_OUT_OF_MEMORY && count == 2u);
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_OK && count == 2u);
    CHECK(rows[0].slot == 0u && rows[0].message_hash == 0xFFEEDDCCu &&
          rows[0].state == text_message_shown_state);
    CHECK(rows[1].slot == 2u && rows[1].message_hash == 0x1234u && rows[1].state == 2u);
    CHECK(rows[0].thread_hash == 0xABCu && rows[1].thread_hash == 0xDEFu);
    CHECK(heap == saved);
    threads[9] = uint64_t{1u} << 32u; // overlapping runs
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE);
    threads[9] |= 2u;
    heap[10] = 4u;
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE && !count);
    heap = saved;
    heap[1] = 6u;
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE);
    heap = saved;
    slot_class[2] = 0u;
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE);
    slot_class[2] = text_message_save_type;
    std::copy_n(heap.begin(), 3u, heap.begin() + 24);
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE);
    heap = saved;
    g_fake.script_ok = false;
    CHECK(api->phone_messages(api->ctx, rows, 2u, &count) == VISE_ERR_UNAVAILABLE);
    return true;
}

bool test_phone_app_multipage()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    runtime.phone_event_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    game_ui_set_phone_events_ready(runtime, true);
    const auto peek = +[](uint32_t, void* ev) -> uint8_t {
        if (!ev)
            return 0u;
        return *static_cast<const uint32_t*>(ev) != 0u ? 1u : 0u;
    };
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));
    const auto* api = make_game_ui_api(runtime);

    constexpr uint32_t channel = 0xC44A10D7u;
    constexpr uint32_t grid_room = 16u;
    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t array[0x200]{};
    alignas(8) uint8_t wrappers[16][0x20]{};
    alignas(8) uint8_t items[16][0x30]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t item_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;
    *reinterpret_cast<void**>(home + 8u + 0x28u) = list;
    *reinterpret_cast<void**>(list + 8u) = array;
    *reinterpret_cast<void**>(array + 0x20u) = wrapper_class;
    *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3300F2B0u;
    *reinterpret_cast<uint32_t*>(item_class + 0x18u) = 0x5E564F80u;
    uint8_t* fields = home + 8u;
    fields[0x40u] = 1u;
    *reinterpret_cast<uint32_t*>(fields + 0x44u) = 111u;
    *reinterpret_cast<uint32_t*>(fields + 0x48u) = 222u;
    fields[0x98u] = 1u;

    auto reset_stock_grid = [&](uint32_t stock_count) {
        g_fake.phone_pool_used = 0u;
        std::memset(array + 0x28u, 0, grid_room * 8u);
        *reinterpret_cast<uint32_t*>(list + 0x10u) = stock_count;
        *reinterpret_cast<uint32_t*>(list + 0x14u) = 1u;
        *reinterpret_cast<uint32_t*>(array + 0x8u) = stock_count;
        *reinterpret_cast<uint32_t*>(array + 0xCu) = grid_room;
        *reinterpret_cast<uint32_t*>(array + 0x10u) = 8u;
        *reinterpret_cast<uint32_t*>(array + 0x14u) = 1u;
        for (uint32_t i = 0u; i < stock_count; ++i) {
            *reinterpret_cast<void**>(wrappers[i]) = wrapper_class;
            *reinterpret_cast<void**>(wrappers[i] + 8u) = items[i];
            *reinterpret_cast<void**>(items[i]) = item_class;
            *reinterpret_cast<uint32_t*>(items[i] + 8u) = 0x1000u + i;
            *reinterpret_cast<uint32_t*>(items[i] + 0xCu) = 0x2000u + i;
            *reinterpret_cast<uint64_t*>(items[i] + 0x10u) = 0x3000u + i;
            *reinterpret_cast<void**>(array + 0x28u + i * 8u) = wrappers[i];
        }
    };
    auto trigger_fill = [&]() {
        uint64_t clear_args[1] = {reinterpret_cast<uint64_t>(home) + 8u + 0x28u};
        void* clear_cell[1] = {clear_args};
        game_ui_phone_array_cleared(clear_cell, nullptr);
        uint64_t text_args[3] = {0u, 0xA7853678ull, 0u};
        void* text_cell[1] = {text_args};
        game_ui_phone_text_created(text_cell, nullptr);
    };
    auto grid_count = [&]() -> uint32_t { return *reinterpret_cast<uint32_t*>(list + 0x10u); };
    auto tile_item = [&](uint32_t idx) -> uint8_t* {
        auto* const w = *reinterpret_cast<uint8_t**>(array + 0x28u + idx * 8u);
        return w ? *reinterpret_cast<uint8_t**>(w + 8u) : nullptr;
    };
    auto tile_id = [&](uint32_t idx) -> uint32_t {
        uint8_t* const it = tile_item(idx);
        return it ? *reinterpret_cast<uint32_t*>(it + 8u) : 0u;
    };
    auto tile_label = [&](uint32_t idx) -> uint32_t {
        uint8_t* const it = tile_item(idx);
        return it ? *reinterpret_cast<uint32_t*>(it + 0xCu) : 0u;
    };
    auto tile_icon = [&](uint32_t idx) -> uint64_t {
        uint8_t* const it = tile_item(idx);
        return it ? *reinterpret_cast<uint64_t*>(it + 0x10u) : 0u;
    };
    auto lookup_text = [](uint32_t hash) -> std::string {
        void* const entry = game_ui_text_lookup_entry(hash);
        if (!entry)
            return {};
        const auto* const text =
            *reinterpret_cast<const char* const*>(static_cast<const uint8_t*>(entry) + 8u);
        return text ? std::string(text) : std::string{};
    };
    auto focus_tile = [&](uint32_t idx, uint32_t id) -> bool {
        uint32_t ev[6] = {0x984750E7u, idx, id};
        return game_ui_phone_event_peek(channel, ev) == 1u && ev[0] == 0u;
    };
    auto drain_empty_peek = [&]() {
        uint32_t empty[6] = {};
        (void)game_ui_phone_event_peek(channel, empty);
    };
    auto launch_focused = [&]() -> bool {
        uint32_t ev[6] = {0xB841988Cu, 0u, 0xE15DE0A1u};
        const bool ok = game_ui_phone_event_peek(channel, ev) == 1u && ev[0] == 0u;
        drain_empty_peek();
        return ok;
    };

    reset_stock_grid(12u); // 4 free slots in room 16
    uint64_t reg_args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* reg_cell[1] = {reg_args};
    game_ui_phone_register_object(reg_cell, nullptr);

    // 1. <= single-page capacity (4 apps in 4 free slots): identical to single-page mode, no pager.
    std::vector<uint32_t> ids;
    for (uint32_t i = 0u; i < 4u; ++i) {
        char name[32] = {};
        char label[32] = {};
        std::snprintf(name, sizeof(name), "app_%u", i);
        std::snprintf(label, sizeof(label), "App %u", i);
        uint32_t id = 0u;
        CHECK(api->phone_app_add(api->ctx, name, label, 0xA000ull + i, &id) == VISE_OK);
        CHECK(id != 0u && id != phone_pager_app_id);
        ids.push_back(id);
    }
    trigger_fill();
    CHECK(grid_count() == 16u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        CHECK(tile_id(12u + i) == ids[i]);
        CHECK(tile_icon(12u + i) == 0xA000ull + i);
        CHECK(tile_id(12u + i) != phone_pager_app_id);
    }
    CHECK(focus_tile(14u, ids[2]));
    CHECK(launch_focused());
    uint32_t opened = 0u;
    CHECK(api->phone_app_poll(api->ctx, ids[2], &opened) == VISE_OK && opened == ids[2]);

    // 2. > single-page capacity: add 6 more apps (10 total -> 4 pages of 3,3,3,1 + pager).
    for (uint32_t i = 4u; i < 10u; ++i) {
        char name[32] = {};
        char label[32] = {};
        std::snprintf(name, sizeof(name), "app_%u", i);
        std::snprintf(label, sizeof(label), "App %u", i);
        uint32_t id = 0u;
        CHECK(api->phone_app_add(api->ctx, name, label, 0xA000ull + i, &id) == VISE_OK);
        ids.push_back(id);
    }
    reset_stock_grid(12u);
    trigger_fill();
    CHECK(grid_count() == 16u);
    const uint32_t pool_after_fill = g_fake.phone_pool_used;
    // Page 1: [Pager("Next Page (2/4)"), app_0, app_1, app_2]
    CHECK(tile_id(12u) == phone_pager_app_id);
    CHECK(tile_icon(12u) != 0u);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (2/4)");
    CHECK(tile_id(13u) == ids[0] && tile_id(14u) == ids[1] && tile_id(15u) == ids[2]);
    // Set a notification dot on app_1 and lock app_1 to verify preservation across page cycles.
    tile_item(14u)[0x18u] = 1u;
    CHECK(api->phone_app_lock(api->ctx, ids[1], 1) == VISE_OK);

    // Focus pager, click through Page 1 -> 2 -> 3 -> 4 -> 1 with ZERO VM allocations!
    CHECK(focus_tile(12u, phone_pager_app_id));
    CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "Next Page (2/4)");
    {
        // Regression (#377): a redundant focus event on the pager tile emitted
        // during a page swap must not clear phone_accept and let a replayed
        // Accept record advance the page multiple times from a single click.
        uint32_t ev[6] = {0xB841988Cu, 0u, 0xE15DE0A1u};
        CHECK(game_ui_phone_event_peek(channel, ev) == 1u && ev[0] == 0u);
        CHECK(focus_tile(12u, phone_pager_app_id));
        ev[0] = 0xB841988Cu;
        CHECK(game_ui_phone_event_peek(channel, ev) == 1u && ev[0] == 0u);
        CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "Next Page (3/4)");
        drain_empty_peek();
    }
    CHECK(g_fake.phone_pool_used == pool_after_fill);
    CHECK(grid_count() == 16u);
    CHECK(tile_id(12u) == phone_pager_app_id);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (3/4)");
    CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "Next Page (3/4)");
    CHECK(tile_id(13u) == ids[3] && tile_id(14u) == ids[4] && tile_id(15u) == ids[5]);
    CHECK(tile_icon(14u) == 0xA004ull);
    // Launch app_4 on Page 2; ensure only app_4 receives the event.
    CHECK(focus_tile(14u, ids[4]));
    CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "App 4");
    CHECK(launch_focused());
    CHECK(api->phone_app_poll(api->ctx, ids[4], &opened) == VISE_OK && opened == ids[4]);
    CHECK(api->phone_app_poll(api->ctx, ids[1], &opened) == VISE_OK && opened == 0u);

    // Advance to Page 3 -> Page 4 (partial page: 1 pager + 1 app = 14 tiles total, no blank tiles)
    CHECK(focus_tile(12u, phone_pager_app_id));
    CHECK(launch_focused()); // -> Page 3
    CHECK(grid_count() == 16u);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (4/4)");
    CHECK(tile_id(13u) == ids[6] && tile_id(14u) == ids[7] && tile_id(15u) == ids[8]);

    CHECK(launch_focused()); // -> Page 4 (partial!)
    CHECK(g_fake.phone_pool_used == pool_after_fill);
    CHECK(grid_count() == 14u);
    CHECK(tile_id(12u) == phone_pager_app_id);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (1/4)");
    CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "Next Page (1/4)");
    CHECK(tile_id(13u) == ids[9] && tile_icon(13u) == 0xA009ull);
    CHECK(focus_tile(13u, ids[9]));
    CHECK(launch_focused());
    CHECK(api->phone_app_poll(api->ctx, ids[9], &opened) == VISE_OK && opened == ids[9]);

    // Wrap Page 4 -> Page 1 and verify app_1 dot + lock + icon + label were preserved.
    CHECK(focus_tile(12u, phone_pager_app_id));
    CHECK(launch_focused()); // -> Page 1
    CHECK(g_fake.phone_pool_used == pool_after_fill);
    CHECK(grid_count() == 16u);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (2/4)");
    CHECK(tile_id(13u) == ids[0] && tile_id(14u) == ids[1] && tile_id(15u) == ids[2]);
    CHECK(tile_item(14u)[0x18u] == 1u); // dot preserved!
    CHECK(focus_tile(14u, ids[1]));
    CHECK(*reinterpret_cast<uint32_t*>(fields + 0x44u) == 0x29A913F4u); // lock preserved!
    CHECK(fields[0x98u] == 0u);

    // 3. Removing the sole app on the last page clamps active page back to Page 3 cleanly.
    CHECK(focus_tile(12u, phone_pager_app_id));
    CHECK(launch_focused()); // Page 2
    CHECK(launch_focused()); // Page 3
    CHECK(launch_focused()); // Page 4 (ids[9] only)
    CHECK(grid_count() == 14u);
    CHECK(api->phone_app_remove(api->ctx, ids[9]) == VISE_OK);
    CHECK(g_fake.phone_pool_used == pool_after_fill);
    CHECK(grid_count() == 16u); // clamped to full Page 3 (ids[6..8])
    CHECK(tile_id(12u) == phone_pager_app_id);
    CHECK(lookup_text(tile_label(12u)) == "Next Page (1/3)");
    CHECK(lookup_text(*reinterpret_cast<uint32_t*>(fields + 0x44u)) == "Next Page (1/3)");
    CHECK(tile_id(13u) == ids[6] && tile_id(14u) == ids[7] && tile_id(15u) == ids[8]);

    // 4. Removing apps back within single-page capacity (4 apps) collapses pager completely.
    CHECK(api->phone_app_remove(api->ctx, ids[1]) == VISE_OK); // 8 left
    CHECK(api->phone_app_remove(api->ctx, ids[3]) == VISE_OK); // 7 left
    CHECK(api->phone_app_remove(api->ctx, ids[5]) == VISE_OK); // 6 left
    CHECK(api->phone_app_remove(api->ctx, ids[7]) == VISE_OK); // 5 left (still paged)
    CHECK(tile_id(12u) == phone_pager_app_id);
    CHECK(api->phone_app_remove(api->ctx, ids[8]) == VISE_OK); // 4 left -> collapses!
    CHECK(grid_count() == 16u);
    CHECK(tile_id(12u) == ids[0]);
    CHECK(tile_id(13u) == ids[2]);
    CHECK(tile_id(14u) == ids[4]);
    CHECK(tile_id(15u) == ids[6]);
    CHECK(*reinterpret_cast<uint32_t*>(fields + 0x44u) == 111u); // pager focus restored!

    // Deterministic registration order after remove + add: new app goes at the end.
    CHECK(api->phone_app_remove(api->ctx, ids[2]) == VISE_OK); // 3 left: 0, 4, 6
    CHECK(grid_count() == 15u);
    uint32_t newcomer = 0u;
    CHECK(api->phone_app_add(api->ctx, "app_new", "Newcomer", 0xBEEFull, &newcomer) == VISE_OK);
    reset_stock_grid(12u);
    trigger_fill();
    CHECK(grid_count() == 16u);
    CHECK(tile_id(12u) == ids[0] && tile_id(13u) == ids[4] && tile_id(14u) == ids[6] &&
          tile_id(15u) == newcomer);

    // Issue #335 regression: 14 stock tiles, 16-slot grid (2 free slots), 4 custom apps.
    // Two duplicate Accept peeks on the same script record without an empty peek between them
    // must advance only ONE page (1 -> 2 -> 3 -> 4 -> 1), never skipping pages 2 and 4.
    reset_stock_grid(14u);
    trigger_fill();
    CHECK(grid_count() == 16u);
    CHECK(tile_id(14u) == phone_pager_app_id);
    CHECK(tile_id(15u) == ids[0]);
    // A second peek of a tile Accept must not leave a pending launch
    // for the old app when the player advances the page.
    CHECK(focus_tile(15u, ids[0]));
    uint32_t tap[6] = {0xB841988Cu, 0u, 0xE15DE0A1u};
    CHECK(game_ui_phone_event_peek(channel, tap) == 1u && tap[0] == 0u);
    tap[0] = 0xB841988Cu;
    CHECK(game_ui_phone_event_peek(channel, tap) == 1u && tap[0] == 0u);
    drain_empty_peek();
    CHECK(api->phone_app_poll(api->ctx, ids[0], &opened) == VISE_OK && opened == ids[0]);
    CHECK(api->phone_app_poll(api->ctx, ids[0], &opened) == VISE_OK && opened == 0u);

    // The same record after a queue drain is a new tap.
    tap[0] = 0xB841988Cu;
    CHECK(game_ui_phone_event_peek(channel, tap) == 1u && tap[0] == 0u);
    drain_empty_peek();
    CHECK(api->phone_app_poll(api->ctx, ids[0], &opened) == VISE_OK && opened == ids[0]);

    CHECK(focus_tile(14u, phone_pager_app_id));
    const uint32_t expected_order[4] = {ids[4], ids[6], newcomer, ids[0]};
    for (uint32_t step = 0u; step < 4u; ++step) {
        uint32_t dup_ev[6] = {0xB841988Cu, 0u, 0xE15DE0A1u};
        CHECK(game_ui_phone_event_peek(channel, dup_ev) == 1u && dup_ev[0] == 0u);
        // Immediate duplicate Accept in the same record before queue drains must be ignored.
        dup_ev[0] = 0xB841988Cu;
        dup_ev[2] = 0xE15DE0A1u;
        CHECK(game_ui_phone_event_peek(channel, dup_ev) == 1u && dup_ev[0] == 0u);
        CHECK(tile_id(15u) == expected_order[step]);
        CHECK(api->phone_app_poll(api->ctx, ids[0], &opened) == VISE_OK && opened == 0u);
        drain_empty_peek();
    }

    // 5. Tight late-game grid (14 stock apps in room 16 -> 2 free slots -> page_size = 1).
    uint32_t extra_a = 0u;
    CHECK(api->phone_app_add(api->ctx, "app_extra", "Extra", 0xC001ull, &extra_a) == VISE_OK);
    reset_stock_grid(14u); // 2 free slots, 5 apps -> 5 pages of 1 app + pager
    trigger_fill();
    CHECK(grid_count() == 16u);
    const std::array<uint32_t, 5> expected5 = {ids[0], ids[4], ids[6], newcomer, extra_a};
    CHECK(focus_tile(14u, phone_pager_app_id));
    for (uint32_t p = 0u; p < 5u; ++p) {
        CHECK(tile_id(14u) == phone_pager_app_id);
        CHECK(tile_id(15u) == expected5[p]);
        CHECK(launch_focused());
    }
    CHECK(tile_id(15u) == expected5[0]); // wrapped cleanly to page 1

    // 6. Capacity cap (32 custom apps max, 33rd returns OUT_OF_MEMORY) + pager id safety.
    CHECK(api->phone_app_remove(api->ctx, phone_pager_app_id) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_app_poll(api->ctx, phone_pager_app_id, &opened) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_app_lock(api->ctx, phone_pager_app_id, 1) == VISE_ERR_NOT_FOUND);
    uint32_t bad_clone = 0u;
    CHECK(api->phone_app_add_clone(api->ctx, "bad_pager_clone", "Bad", 0xAAull,
                                   phone_pager_app_id, &bad_clone) == VISE_ERR_INVALID_ARG);
    std::vector<uint32_t> all_ids = {ids[0], ids[4], ids[6], newcomer, extra_a};
    for (std::size_t i = all_ids.size(); i < phone_max_apps; ++i) {
        char name[32] = {};
        char label[32] = {};
        std::snprintf(name, sizeof(name), "cap_%zu", i);
        std::snprintf(label, sizeof(label), "Cap %zu", i);
        uint32_t id = 0u;
        CHECK(api->phone_app_add(api->ctx, name, label, 0xD000ull + i, &id) == VISE_OK);
        CHECK(id != 0u && id != phone_pager_app_id);
        all_ids.push_back(id);
    }
    uint32_t overflow_id = 0u;
    CHECK(api->phone_app_add(api->ctx, "cap_overflow", "Overflow", 0xE000ull, &overflow_id) ==
          VISE_ERR_OUT_OF_MEMORY);
    CHECK(overflow_id == 0u);
    // Walk all 11 pages (32 apps with 4 free slots -> page_size 3: 10*3 + 2).
    reset_stock_grid(12u);
    trigger_fill();
    CHECK(focus_tile(12u, phone_pager_app_id));
    std::size_t seen = 0u;
    for (uint32_t p = 0u; p < 11u; ++p) {
        const uint32_t expected_apps = p < 10u ? 3u : 2u;
        CHECK(grid_count() == 12u + 1u + expected_apps);
        for (uint32_t k = 0u; k < expected_apps; ++k) {
            CHECK(tile_id(13u + k) == all_ids[seen]);
            ++seen;
        }
        CHECK(launch_focused());
    }
    CHECK(seen == phone_max_apps);
    CHECK(tile_id(13u) == all_ids[0]); // wrapped cleanly to page 1

    vise_gameui_phone_home_v1 snapshot{};
    vise_gameui_phone_app_v1 selected{};
    CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_OK);
    CHECK(snapshot.overflow_mode == VISE_GAMEUI_PHONE_OVERFLOW_PAGER && snapshot.free_slots == 4u);
    CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_OK);
    CHECK(selected.id == phone_pager_app_id && selected.slot == 12u);

    // One free wrapper must serve every registered app without another allocation.
    for (const uint32_t total : {32u, 10u, 3u, 2u, 1u}) {
        while (all_ids.size() > total) {
            CHECK(api->phone_app_remove(api->ctx, all_ids.back()) == VISE_OK);
            all_ids.pop_back();
        }
        reset_stock_grid(15u);
        items[1][0x19u] = 1u;
        trigger_fill();
        const uint32_t fixed = g_fake.phone_pool_used;
        CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_ERR_NOT_FOUND);
        uint32_t stock[6] = {0x984750E7u, 1u, 0x1001u};
        CHECK(game_ui_phone_event_peek(channel, stock) && stock[0] == 0x984750E7u);
        CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_OK);
        CHECK(selected.id == 0x1001u && !selected.custom && selected.slot == 1u &&
              selected.label_hash == 0x2001u && !selected.locked && !selected.display_name[0]);
        CHECK(api->phone_open_app(api->ctx, selected.id, nullptr) == VISE_ERR_NOT_SUPPORTED);
        CHECK(api->phone_open_app(api->ctx, all_ids.back(), nullptr) == VISE_OK);
        CHECK(api->phone_app_poll(api->ctx, all_ids.back(), &opened) == VISE_OK &&
              opened == all_ids.back());
        tile_item(15u)[0x18u] = 1u;
        for (uint32_t i = 0u; i < total; ++i) {
            CHECK(grid_count() == 16u && tile_id(15u) == all_ids[i]);
            CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_OK);
            CHECK(snapshot.free_slots == 1u && snapshot.page_count == total &&
                  snapshot.page_index == i && snapshot.count == 16u);
            CHECK(snapshot.overflow_mode == (total == 1u ? VISE_GAMEUI_PHONE_OVERFLOW_NONE :
                                                            VISE_GAMEUI_PHONE_OVERFLOW_CYCLE));
            CHECK(snapshot.apps[0].locked && !snapshot.apps[1].locked);
            CHECK(snapshot.apps[15].custom && snapshot.apps[15].id == all_ids[i]);
            CHECK(focus_tile(15u, all_ids[i]));
            CHECK(focus_tile(15u, all_ids[i]));
            CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_OK);
            CHECK(selected.slot == 15u && selected.id == all_ids[i] && selected.custom);
            CHECK(lookup_text(tile_label(15u)) == selected.display_name);
            CHECK(launch_focused());
            uint32_t lost[6] = {0xDA4D50F6u, 15u, all_ids[i]};
            CHECK(game_ui_phone_event_peek(channel, lost));
            CHECK(game_ui_phone_event_peek(channel, lost));
            CHECK(api->phone_selected_app(api->ctx, &selected) == VISE_ERR_NOT_FOUND);
            CHECK(api->phone_app_poll(api->ctx, all_ids[i], &opened) == VISE_OK &&
                  opened == all_ids[i]);
            CHECK(api->phone_app_poll(api->ctx, all_ids[i], &opened) == VISE_OK && !opened);
            CHECK(g_fake.phone_pool_used == fixed);
        }
        CHECK(tile_id(15u) == all_ids.front() && tile_item(15u)[0x18u] == 1u);
    }
    uint32_t added = 0u;
    CHECK(api->phone_app_add(api->ctx, "last", "Last", 0x1122u, &added) == VISE_OK);
    CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_OK && snapshot.page_count == 2u);
    CHECK(api->phone_open_app(api->ctx, 0u, "last") == VISE_OK);
    CHECK(api->phone_app_poll(api->ctx, added, &opened) == VISE_OK && opened == added);
    CHECK(api->phone_app_lock(api->ctx, added, 1) == VISE_OK);
    CHECK(api->phone_open_app(api->ctx, added, nullptr) == VISE_ERR_UNAVAILABLE);
    CHECK(focus_tile(15u, all_ids.front()));
    uint32_t other[6] = {0x984750E7u, 1u, 0x1001u};
    CHECK(game_ui_phone_event_peek(channel, other) && tile_id(15u) == added);
    CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_OK);
    CHECK(snapshot.apps[15].slot == 15u && snapshot.apps[15].locked);
    CHECK(api->phone_app_remove(api->ctx, added) == VISE_OK);
    CHECK(tile_id(15u) == all_ids.front());
    CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_OK && snapshot.page_count == 1u);
    CHECK(api->phone_open_app(api->ctx, added, nullptr) == VISE_ERR_NOT_FOUND);
    fields[0x40u] = 0u;
    CHECK(api->phone_open_app(api->ctx, all_ids.front(), nullptr) == VISE_ERR_UNAVAILABLE);
    *reinterpret_cast<uint32_t*>(list + 0x10u) = 17u;
    CHECK(api->phone_home_apps(api->ctx, &snapshot) == VISE_ERR_UNAVAILABLE && !snapshot.count);

    game_ui_phone_event_original().store(nullptr);
    game_ui_set_phone_ready(runtime, false);
    return true;
}

// Words of a stock screen's data object: a watched label is found where the
// script writes it, shown as another label, and rows a save lacks are shown.
bool test_text_override()
{
    reset_fake();
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->size >= offsetof(vise_gameui_api_v1, text_override) + sizeof api->text_override);
    CHECK(api->text_override != nullptr);
    static_assert(offsetof(vise_gameui_api_v1, text_override) >
                  offsetof(vise_gameui_api_v1, phone_contact_callable_choose));
    runtime.game.text_exists = &fake_title_has_station;
    game_ui_set_text_ready(runtime, true);

    constexpr uint32_t title = 0x12345678u; // the fake title has words under it
    CHECK(api->text_set(api->ctx, title, "Police") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_override(api->ctx, 0u, "Police") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_override(api->ctx, 0x4C415251u, "Police") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_override(api->ctx, title, "") == VISE_ERR_INVALID_ARG);
    CHECK(api->text_override(api->ctx, title, "Police") == VISE_OK);
    CHECK(game_ui_text_is_ours(title));
    const char* words = set_text_words(title);
    CHECK(words && std::strcmp(words, "Police") == 0);
    CHECK(api->text_override(api->ctx, title, "Fire") == VISE_OK);
    words = set_text_words(title);
    CHECK(words && std::strcmp(words, "Fire") == 0);
    // Cleared, the title's own words are served again.
    CHECK(api->text_clear(api->ctx, title) == VISE_OK);
    CHECK(!game_ui_text_is_ours(title));
    CHECK(api->text_clear(api->ctx, title) == VISE_ERR_NOT_FOUND);

    game_ui_text_reset();
    return true;
}

bool test_phone_select_watch()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->size >= offsetof(vise_gameui_api_v1, phone_select_poll) +
                       sizeof api->phone_select_poll);
    CHECK(api->phone_select_watch != nullptr && api->phone_select_poll != nullptr);

    constexpr uint32_t channel = 0xC44A10D7u;
    constexpr uint32_t select = 0xB841988Cu;
    constexpr uint32_t wallpaper = 0xE4985CC2u;
    constexpr uint32_t ringtone = 0x9493EF99u;
    uint32_t count = 7u;
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 1) == VISE_ERR_NOT_SUPPORTED);
    runtime.phone_event_symbols_ok = true;
    game_ui_set_phone_events_ready(runtime, true);
    const auto peek = +[](uint32_t, void*) -> uint8_t { return 1u; };
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));

    CHECK(api->phone_select_watch(api->ctx, 0u, 1) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, &count) == VISE_ERR_NOT_FOUND && count == 0u);
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 0) == VISE_ERR_NOT_FOUND);

    // Nothing watched: a Settings press reaches the script untouched.
    uint32_t free_press[3] = {select, 0u, wallpaper};
    CHECK(game_ui_phone_event_peek(channel, free_press) == 1u && free_press[0] == select);

    CHECK(api->phone_select_watch(api->ctx, wallpaper, 1) == VISE_OK);
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 1) == VISE_OK); // a second hold
    uint32_t press[3] = {select, 0u, wallpaper};
    CHECK(game_ui_phone_event_peek(channel, press) == 1u && press[0] == 0u);
    // The same record presented again before the queue moves on counts once.
    press[0] = select;
    CHECK(game_ui_phone_event_peek(channel, press) == 1u && press[0] == 0u);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, &count) == VISE_OK && count == 1u);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, &count) == VISE_OK && count == 0u);
    // An empty read ends the press; the next one counts again.
    game_ui_phone_event_original().store(
        reinterpret_cast<void*>(+[](uint32_t, void*) -> uint8_t { return 0u; }));
    uint32_t none[3] = {};
    CHECK(game_ui_phone_event_peek(channel, none) == 0u);
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));
    press[0] = select;
    CHECK(game_ui_phone_event_peek(channel, press) == 1u && press[0] == 0u);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, &count) == VISE_OK && count == 1u);

    // Other rows, other channels and other event types pass.
    uint32_t other[3] = {select, 1u, ringtone};
    CHECK(game_ui_phone_event_peek(channel, other) == 1u && other[0] == select);
    uint32_t elsewhere[3] = {select, 0u, wallpaper};
    CHECK(game_ui_phone_event_peek(42u, elsewhere) == 1u && elsewhere[0] == select);
    uint32_t focus[3] = {0x984750E7u, 0u, wallpaper};
    CHECK(game_ui_phone_event_peek(channel, focus) == 1u && focus[0] == 0x984750E7u);

    // Each hold needs its own off; then presses pass again.
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 0) == VISE_OK);
    press[0] = select;
    CHECK(game_ui_phone_event_peek(channel, press) == 1u && press[0] == 0u);
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 0) == VISE_OK);
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 0) == VISE_ERR_NOT_FOUND);
    press[0] = select;
    CHECK(game_ui_phone_event_peek(channel, press) == 1u && press[0] == select);

    // At most 16 hashes.
    for (uint32_t i = 0u; i < 16u; ++i)
        CHECK(api->phone_select_watch(api->ctx, 0x1000u + i, 1) == VISE_OK);
    CHECK(api->phone_select_watch(api->ctx, 0x2000u, 1) == VISE_ERR_OUT_OF_MEMORY);
    for (uint32_t i = 0u; i < 16u; ++i)
        CHECK(api->phone_select_watch(api->ctx, 0x1000u + i, 0) == VISE_OK);
    CHECK(runtime.phone_select_watch_count.load() == 0u);
    game_ui_phone_event_original().store(nullptr);

    // The game's own path: the script's peek native, record in script storage.
    struct PeekCell {
        uint64_t* args;
        uint64_t* result;
        uint32_t flags = 0u;
    };
    static bool has_event = false;
    std::atomic<void*> original{reinterpret_cast<void*>(+[](void* raw) {
        auto* cell = static_cast<PeekCell*>(raw);
        *cell->result = has_event ? 1u : 0u;
    })};
    const auto native_peek = [&](bool present, uint32_t* record) {
        has_event = present;
        uint64_t args[]{channel, reinterpret_cast<uint64_t>(record)};
        PeekCell cell{args, args};
        game_ui_phone_peek_message(&cell, &original);
    };
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 1) == VISE_OK);
    uint32_t record[4] = {select, 0u, wallpaper, 0u};
    native_peek(true, record);
    CHECK(record[0] == 0u);
    record[0] = select;
    native_peek(true, record); // the same record again: one press
    CHECK(record[0] == 0u);
    native_peek(false, record); // the queue is empty
    record[0] = select;
    native_peek(true, record);
    CHECK(record[0] == 0u);
    CHECK(api->phone_select_poll(api->ctx, wallpaper, &count) == VISE_OK && count == 2u);
    uint32_t ring[4] = {select, 1u, ringtone, 0u};
    native_peek(true, ring);
    CHECK(ring[0] == select);
    CHECK(api->phone_select_watch(api->ctx, wallpaper, 0) == VISE_OK);
    record[0] = select;
    native_peek(true, record);
    CHECK(record[0] == select);
    return true;
}

bool test_phone_label_watch_show_rows()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;
    uint64_t args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* cell[1] = {args};
    game_ui_phone_register_object(cell, nullptr);

    constexpr uint32_t row_label = 0xC0FFEE01u;
    constexpr uint32_t ours = 0xC0FFEE02u;
    CHECK(api->phone_label_watch(api->ctx, 0u, 1) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_label_watch(api->ctx, row_label, 1) == VISE_OK);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_UNAVAILABLE); // not seen yet
    CHECK(api->phone_label_rows(api->ctx, 0xBADu, 1) == VISE_ERR_NOT_FOUND);

    // The screen's data object: section and first-row bools at +0x48/+0x49,
    // the first row's label at +0x50 behind a 2-byte field the notify names.
    alignas(8) uint8_t screen[0x80]{};
    std::memcpy(screen + 0x50u, &row_label, sizeof(row_label));
    const auto notify = [](uint64_t field) {
        uint64_t field_args[1] = {field};
        void* field_cell[1] = {field_args};
        game_ui_phone_field_changed(field_cell, nullptr);
    };
    const auto at = [&](std::size_t offset) { return reinterpret_cast<uint64_t>(screen) + offset; };

    // While no app of ours has the focus, the home's pill label is a field like any other.
    constexpr uint32_t pill_label = 0xC0FFEE03u;
    uint8_t* const home_fields = home + 8u;
    CHECK(api->phone_label_watch(api->ctx, pill_label, 1) == VISE_OK);
    std::memcpy(home_fields + 0x44u, &pill_label, sizeof(pill_label));
    notify(reinterpret_cast<uint64_t>(home_fields + 0x44u));
    CHECK(api->phone_label_show(api->ctx, pill_label, ours) == VISE_OK);
    CHECK(*reinterpret_cast<uint32_t*>(home_fields + 0x44u) == ours);
    CHECK(api->phone_label_show(api->ctx, pill_label, pill_label) == VISE_OK);
    CHECK(api->phone_label_watch(api->ctx, pill_label, 0) == VISE_OK);

    notify(at(0x4Eu));
    const auto read_label = [&]() {
        uint32_t value = 0u;
        std::memcpy(&value, screen + 0x50u, sizeof(value));
        return value;
    };

    std::size_t before = g_fake.phone_fields.size();
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_OK);
    CHECK(read_label() == ours);
    CHECK(g_fake.phone_fields.size() == before + 2u); // the label's field and the notified one
    CHECK(g_fake.phone_fields[before] == at(0x50u) && g_fake.phone_fields[before + 1u] == at(0x4Eu));
    CHECK(api->phone_label_show(api->ctx, row_label, row_label) == VISE_OK);
    CHECK(read_label() == row_label);

    // Rows: both bytes set and notified.
    const auto fields_since = [&](std::size_t from) {
        return std::vector<uint64_t>(g_fake.phone_fields.begin() + static_cast<std::ptrdiff_t>(from),
                                     g_fake.phone_fields.end());
    };
    before = g_fake.phone_fields.size();
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u && screen[0x4Au] == 0u);
    CHECK((fields_since(before) == std::vector<uint64_t>{at(0x48u), at(0x49u)}));
    // The script writes its 0 again: ours goes back and is notified.
    screen[0x48u] = 0u;
    before = g_fake.phone_fields.size();
    notify(at(0x48u));
    CHECK(screen[0x48u] == 1u);
    CHECK((fields_since(before) == std::vector<uint64_t>{at(0x48u)}));
    // The script writes a 1 (the player got the plug-in): kept for later, no write.
    screen[0x49u] = 1u;
    before = g_fake.phone_fields.size();
    notify(at(0x49u));
    CHECK(g_fake.phone_fields.size() == before);
    // Asked again: nothing to write, the saved values stay.
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    CHECK(g_fake.phone_fields.size() == before);
    // Off: the script's values back, notified where they changed.
    CHECK(api->phone_label_rows(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);
    CHECK((fields_since(before) == std::vector<uint64_t>{at(0x48u)}));

    // Row only (2): the section's byte reads 0, the row's 1; the script's 1 for
    // the section is put back to 0; 1 switches the header back on; off restores.
    screen[0x48u] = 1u;
    screen[0x49u] = 0u;
    before = g_fake.phone_fields.size();
    CHECK(api->phone_label_rows(api->ctx, row_label, 2) == VISE_OK);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);
    CHECK((fields_since(before) == std::vector<uint64_t>{at(0x48u), at(0x49u)}));
    screen[0x48u] = 1u;
    notify(at(0x48u));
    CHECK(screen[0x48u] == 0u);
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u);
    CHECK(api->phone_label_rows(api->ctx, row_label, 2) == VISE_OK);
    CHECK(screen[0x48u] == 0u);
    CHECK(api->phone_label_rows(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 0u);
    screen[0x48u] = 0u;
    screen[0x49u] = 1u;

    // A notified byte is forced back only while both bytes are bools.
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    screen[0x49u] = 2u;
    screen[0x48u] = 0u;
    before = g_fake.phone_fields.size();
    notify(at(0x48u));
    CHECK(screen[0x48u] == 0u && g_fake.phone_fields.size() == before);
    // A repeat request on no bools is refused and keeps what it put back later.
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_ERR_NOT_SUPPORTED);
    screen[0x48u] = 1u;
    screen[0x49u] = 1u;
    CHECK(api->phone_label_rows(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);

    // Off the script thread: no live write.
    g_fake.thread_ok = false;
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_UNAVAILABLE);
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_ERR_UNAVAILABLE);
    g_fake.thread_ok = true;
    CHECK(screen[0x48u] == 0u && read_label() == row_label);

    // Another label's request leaves the active rows alone.
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u);
    CHECK(api->phone_label_rows(api->ctx, 0xBADu, 1) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_label_rows(api->ctx, 0xBADu, 0) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_label_rows(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);

    // A failed notify is no refused layout; off still puts the byte back.
    runtime.game.phone_notify_field = nullptr;
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_ERR_INTERNAL);
    CHECK(screen[0x48u] == 1u);
    CHECK(api->phone_label_rows(api->ctx, row_label, 0) == VISE_ERR_INTERNAL);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);
    runtime.game.phone_notify_field = &fake_phone_notify_field;

    // No bools there: refused and not armed for the next build.
    screen[0x48u] = 2u;
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_ERR_NOT_SUPPORTED);
    screen[0x48u] = 0u;
    notify(at(0x4Eu));
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 1u);

    // The label moved away: a notified byte is not forced back, but the
    // script's value is kept, and the forced other byte is not taken for one.
    screen[0x49u] = 0u;
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u);
    const uint32_t moved = 0x0BADF00Du;
    std::memcpy(screen + 0x50u, &moved, sizeof(moved));
    screen[0x48u] = 0u;
    notify(at(0x48u));
    CHECK(screen[0x48u] == 0u);
    std::memcpy(screen + 0x50u, &row_label, sizeof(row_label));
    notify(at(0x4Eu));
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u);

    // Two holders: the first to let go keeps the watch; the last puts the rows back.
    CHECK(api->phone_label_watch(api->ctx, row_label, 1) == VISE_OK);
    CHECK(api->phone_label_watch(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 1u);
    CHECK(api->phone_label_show(api->ctx, row_label, row_label) == VISE_OK);
    CHECK(api->phone_label_watch(api->ctx, row_label, 0) == VISE_OK);
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 0u);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_NOT_FOUND);

    // The last holder lets go off the script thread: the hold is gone, the
    // rows stay and the status says so.
    CHECK(api->phone_label_watch(api->ctx, row_label, 1) == VISE_OK);
    notify(at(0x4Eu));
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    g_fake.thread_ok = false;
    CHECK(api->phone_label_watch(api->ctx, row_label, 0) == VISE_ERR_UNAVAILABLE);
    g_fake.thread_ok = true;
    CHECK(screen[0x48u] == 1u && screen[0x49u] == 1u);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_NOT_FOUND);
    // And when putting them back fails: the hold is gone too.
    screen[0x48u] = 0u;
    screen[0x49u] = 0u;
    CHECK(api->phone_label_watch(api->ctx, row_label, 1) == VISE_OK);
    notify(at(0x4Eu));
    CHECK(api->phone_label_rows(api->ctx, row_label, 1) == VISE_OK);
    runtime.game.phone_notify_field = nullptr;
    CHECK(api->phone_label_watch(api->ctx, row_label, 0) == VISE_ERR_INTERNAL);
    runtime.game.phone_notify_field = &fake_phone_notify_field;
    CHECK(screen[0x48u] == 0u && screen[0x49u] == 0u);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_NOT_FOUND);

    // Another home registers without an unregister: found fields are forgotten.
    CHECK(api->phone_label_watch(api->ctx, row_label, 1) == VISE_OK);
    notify(at(0x4Eu));
    CHECK(api->phone_label_show(api->ctx, row_label, row_label) == VISE_OK);
    alignas(8) uint8_t home2[0x100]{};
    *reinterpret_cast<void**>(home2) = home_class;
    uint64_t args2[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home2)};
    void* cell2[1] = {args2};
    game_ui_phone_register_object(cell2, nullptr);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_UNAVAILABLE);
    CHECK(read_label() == row_label);
    notify(at(0x4Eu));

    // Another value in the field: the object moved, nothing is written.
    const uint32_t other = 0x12345678u;
    std::memcpy(screen + 0x50u, &other, sizeof(other));
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_UNAVAILABLE);
    CHECK(read_label() == other);
    CHECK(api->phone_label_watch(api->ctx, row_label, 0) == VISE_OK);
    CHECK(api->phone_label_show(api->ctx, row_label, ours) == VISE_ERR_NOT_FOUND);
    return true;
}

bool test_phone_wallpaper()
{
    reset_fake();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original), nullptr, nullptr);
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    // A home object the script registered: class pointer at +0, fields +8.
    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;

    // Before the phone opens the key is kept and the call succeeds.
    CHECK(api->phone_wallpaper_set(api->ctx, 0x1122334455667788ull) == VISE_OK);
    CHECK(runtime.phone_wallpaper.load() == 0x1122334455667788ull);

    uint64_t args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* cell[1] = {args};
    game_ui_phone_register_object(cell, nullptr);
    CHECK(runtime.phone_home.load() == reinterpret_cast<uint64_t>(home) + 8u);
    CHECK(api->phone_wallpaper_set(api->ctx, 0x1122334455667788ull) == VISE_OK);
    uint64_t written = 0u;
    std::memcpy(&written, home + 8u + 0x50u, sizeof(written));
    CHECK(written == 0x1122334455667788ull);
    CHECK(!g_fake.phone_fields.empty());
    CHECK(g_fake.phone_fields.back() ==
          reinterpret_cast<uint64_t>(home) + 8u + 0x50u);

    // The script writes its own key at each open; the notify hook puts ours
    // back after the script's notification.
    const uint64_t title_key = 0xC58E8A5D46542B25ull;
    std::memcpy(home + 8u + 0x50u, &title_key, sizeof(title_key));
    const auto before = g_fake.phone_fields.size();
    uint64_t field_args[1] = {reinterpret_cast<uint64_t>(home) + 8u + 0x50u};
    void* field_cell[1] = {field_args};
    game_ui_phone_field_changed(field_cell, nullptr);
    CHECK(g_fake.phone_fields.size() == before + 1u);
    std::memcpy(&written, home + 8u + 0x50u, sizeof(written));
    CHECK(written == 0x1122334455667788ull);

    // Close: the home object goes away; the key stays for the next open.
    uint64_t close_args[1] = {reinterpret_cast<uint64_t>(home)};
    void* close_cell[1] = {close_args};
    game_ui_phone_unregister_object(close_cell, nullptr);
    CHECK(runtime.phone_home.load() == 0u);
    CHECK(api->phone_wallpaper_set(api->ctx, 0x99ull) == VISE_OK);
    CHECK(runtime.phone_wallpaper.load() == 0x99ull);

    game_ui_set_phone_ready(runtime, false);
    return true;
}

bool test_phone_call_screen()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    // Before phone hooks are ready: call_show refuses with NOT_SUPPORTED,
    // while lock-free call_state succeeds with honest idle/can_launch=0.
    uint32_t id = 0xDEADBEEFu;
    CHECK(api->phone_call_show(api->ctx, "The Handler", "Incoming Call", 0u, 0u,
                               VISE_GAMEUI_PHONE_CALL_RINGING, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(id == 0u);
    vise_gameui_phone_call_info_t info{};
    info.size = sizeof(info);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_IDLE && info.active_id == 0u &&
          info.screen_registered == 0u && info.applied == 0u && info.can_launch == 0u);

    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original), nullptr, nullptr);
    game_ui_set_phone_ready(runtime, true);

    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status != nullptr);
    CHECK(std::string_view(status).find("phone_call_screen=ready") != std::string_view::npos);

    // Armed before UiCallScreen registers: returns UNAVAILABLE with valid armed id.
    constexpr uint64_t icon_key = 0x1122334455667788ull;
    constexpr uint64_t bg_key = 0x8877665544332211ull;
    CHECK(api->phone_call_show(api->ctx, "The Handler", "Incoming Call", icon_key, bg_key,
                               VISE_GAMEUI_PHONE_CALL_RINGING, &id) == VISE_ERR_UNAVAILABLE);
    CHECK(id != 0u);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_RINGING && info.active_id == id &&
          info.screen_registered == 0u && info.applied == 0u && info.is_on_call == 0u &&
          info.can_launch == 0u);

    // Build a fake UiCallScreen VM object: class ptr at +0, VM fields at +8.
    alignas(8) uint8_t call_screen[0x100]{};
    alignas(8) uint8_t call_class[0x80]{};
    *reinterpret_cast<void**>(call_screen) = call_class;
    *reinterpret_cast<uint32_t*>(call_class + 0x18u) = 0x15D17818u;
    const uint32_t stock_caller = 0x11112222u;
    const uint32_t stock_status = 0x33334444u;
    const uint64_t stock_icon = 0xAAAA0000BBBB0001ull;
    const uint64_t stock_bg = 0xCCCC0000DDDD0002ull;
    std::memcpy(call_screen + 8u + 0x30u, &stock_caller, sizeof(stock_caller));
    std::memcpy(call_screen + 8u + 0x38u, &stock_status, sizeof(stock_status));
    std::memcpy(call_screen + 8u + 0x40u, &stock_icon, sizeof(stock_icon));
    std::memcpy(call_screen + 8u + 0x48u, &stock_bg, sizeof(stock_bg));
    call_screen[8u + 0x50u] = 1u; // stock initially 1 so ringing writes 0

    // Register UiCallScreen -> armed override applies immediately and notifies.
    uint64_t reg_args[2] = {0xDD4396C6ull, reinterpret_cast<uint64_t>(call_screen)};
    void* reg_cell[1] = {reg_args};
    g_fake.phone_fields.clear();
    game_ui_phone_register_object(reg_cell, nullptr);
    CHECK(runtime.phone_call_screen.load() == reinterpret_cast<uint64_t>(call_screen) + 8u);

    uint32_t applied_caller = 0u;
    uint32_t applied_status = 0u;
    uint64_t applied_icon = 0u;
    uint64_t applied_bg = 0u;
    std::memcpy(&applied_caller, call_screen + 8u + 0x30u, sizeof(applied_caller));
    std::memcpy(&applied_status, call_screen + 8u + 0x38u, sizeof(applied_status));
    std::memcpy(&applied_icon, call_screen + 8u + 0x40u, sizeof(applied_icon));
    std::memcpy(&applied_bg, call_screen + 8u + 0x48u, sizeof(applied_bg));
    CHECK(game_ui_text_is_ours(applied_caller));
    CHECK(game_ui_text_is_ours(applied_status));
    CHECK(applied_icon == icon_key);
    CHECK(applied_bg == bg_key);
    CHECK(call_screen[8u + 0x50u] == 0u);
    CHECK(g_fake.phone_fields.size() == 5u);

    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_RINGING && info.active_id == id &&
          info.screen_registered == 1u && info.applied == 1u && info.is_on_call == 0u);

    // Script overwrites caller label and notifies -> VISE restores its override and records new stock value.
    const uint32_t script_caller2 = 0x55556666u;
    std::memcpy(call_screen + 8u + 0x30u, &script_caller2, sizeof(script_caller2));
    uint64_t fld_args[1] = {reinterpret_cast<uint64_t>(call_screen) + 8u + 0x30u};
    void* fld_cell[1] = {fld_args};
    const auto notifies_before = g_fake.phone_fields.size();
    game_ui_phone_field_changed(fld_cell, nullptr);
    CHECK(g_fake.phone_fields.size() == notifies_before + 1u);
    uint32_t after_notify_caller = 0u;
    std::memcpy(&after_notify_caller, call_screen + 8u + 0x30u, sizeof(after_notify_caller));
    CHECK(after_notify_caller == applied_caller);

    // Live update: transition to CONNECTED, change status text.
    CHECK(api->phone_call_update(api->ctx, id, nullptr, "00:04", 0u, 0u,
                                 VISE_GAMEUI_PHONE_CALL_CONNECTED) == VISE_OK);
    uint32_t updated_status = 0u;
    std::memcpy(&updated_status, call_screen + 8u + 0x38u, sizeof(updated_status));
    CHECK(game_ui_text_is_ours(updated_status) && updated_status != applied_status);
    CHECK(call_screen[8u + 0x50u] == 1u);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_CONNECTED && info.is_on_call == 1u &&
          info.applied == 1u);

    // End call: restores saved script values (including script_caller2 written during override).
    CHECK(api->phone_call_end(api->ctx, id) == VISE_OK);
    uint32_t restored_caller = 0u;
    uint32_t restored_status = 0u;
    uint64_t restored_icon = 0u;
    uint64_t restored_bg = 0u;
    std::memcpy(&restored_caller, call_screen + 8u + 0x30u, sizeof(restored_caller));
    std::memcpy(&restored_status, call_screen + 8u + 0x38u, sizeof(restored_status));
    std::memcpy(&restored_icon, call_screen + 8u + 0x40u, sizeof(restored_icon));
    std::memcpy(&restored_bg, call_screen + 8u + 0x48u, sizeof(restored_bg));
    CHECK(restored_caller == script_caller2);
    CHECK(restored_status == stock_status);
    CHECK(restored_icon == stock_icon);
    CHECK(restored_bg == stock_bg);
    CHECK(call_screen[8u + 0x50u] == 1u);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_ENDED && info.active_id == 0u &&
          info.applied == 0u && info.screen_registered == 1u);

    // Start another live call, then unregister UiCallScreen -> transitions to ENDED.
    uint32_t id2 = 0u;
    CHECK(api->phone_call_show(api->ctx, "Fixer", "Ringing...", 0u, 0u,
                               VISE_GAMEUI_PHONE_CALL_RINGING, &id2) == VISE_OK);
    CHECK(id2 != 0u && id2 != id);
    uint64_t unreg_args[1] = {reinterpret_cast<uint64_t>(call_screen)};
    void* unreg_cell[1] = {unreg_args};
    game_ui_phone_unregister_object(unreg_cell, nullptr);
    CHECK(runtime.phone_call_screen.load() == 0u);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    CHECK(info.state == VISE_GAMEUI_PHONE_CALL_ENDED && info.active_id == 0u &&
          info.screen_registered == 0u && info.applied == 0u);

    game_ui_set_phone_ready(runtime, false);
    return true;
}

bool test_phone_call_screen_gc_guard_and_validation()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original), nullptr, nullptr);
    game_ui_set_phone_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    // Validation checks.
    uint32_t id = 0x123u;
    CHECK(api->phone_call_show(nullptr, "A", "", 0u, 0u, VISE_GAMEUI_PHONE_CALL_RINGING, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(id == 0u);
    CHECK(api->phone_call_show(api->ctx, "", "", 0u, 0u, VISE_GAMEUI_PHONE_CALL_RINGING, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->phone_call_show(api->ctx, "Bad\nCaller", "", 0u, 0u,
                               VISE_GAMEUI_PHONE_CALL_RINGING, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_call_show(api->ctx, "Caller", "Bad\tStatus", 0u, 0u,
                               VISE_GAMEUI_PHONE_CALL_RINGING, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_call_show(api->ctx, "Caller", "", 0u, 0u, VISE_GAMEUI_PHONE_CALL_IDLE, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->phone_call_update(api->ctx, 0u, "A", nullptr, 0u, 0u, -1) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_call_update(api->ctx, 99u, "A", nullptr, 0u, 0u, -1) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_call_end(api->ctx, 99u) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_call_end(api->ctx, 0u) == VISE_OK);

    vise_gameui_phone_call_info_t bad_info{};
    bad_info.size = 4u;
    CHECK(api->phone_call_state(api->ctx, &bad_info) == VISE_ERR_INVALID_ARG);

    // Off-script-thread gate: mutations return UNAVAILABLE, call_state stays lock-free OK.
    g_fake.thread_ok = false;
    CHECK(api->phone_call_show(api->ctx, "Caller", "", 0u, 0u, VISE_GAMEUI_PHONE_CALL_RINGING,
                               &id) == VISE_ERR_UNAVAILABLE);
    CHECK(api->phone_call_end(api->ctx, 0u) == VISE_ERR_UNAVAILABLE);
    vise_gameui_phone_call_info_t info{};
    info.size = sizeof(info);
    CHECK(api->phone_call_state(api->ctx, &info) == VISE_OK);
    g_fake.thread_ok = true;

    // Wrong class hash on UiCallScreen registration is ignored.
    alignas(8) uint8_t bad_screen[0x100]{};
    alignas(8) uint8_t bad_class[0x80]{};
    *reinterpret_cast<void**>(bad_screen) = bad_class;
    *reinterpret_cast<uint32_t*>(bad_class + 0x18u) = 0xDEADBEEFu;
    uint64_t bad_reg[2] = {0xDD4396C6ull, reinterpret_cast<uint64_t>(bad_screen)};
    void* bad_cell[1] = {bad_reg};
    game_ui_phone_register_object(bad_cell, nullptr);
    CHECK(runtime.phone_call_screen.load() == 0u);

    // GC heap pointer safety guard: 64-bit heap pointer in label slots must NEVER be clobbered.
    alignas(8) uint8_t call_screen[0x100]{};
    alignas(8) uint8_t call_class[0x80]{};
    *reinterpret_cast<void**>(call_screen) = call_class;
    *reinterpret_cast<uint32_t*>(call_class + 0x18u) = 0x15D17818u;
    const uint64_t gc_ref_caller = 0x00007FF712345678ull;
    const uint64_t gc_ref_status = 0x00007FF787654321ull;
    std::memcpy(call_screen + 8u + 0x30u, &gc_ref_caller, sizeof(gc_ref_caller));
    std::memcpy(call_screen + 8u + 0x38u, &gc_ref_status, sizeof(gc_ref_status));
    call_screen[8u + 0x50u] = 0u;
    uint64_t reg_args[2] = {0xDD4396C6ull, reinterpret_cast<uint64_t>(call_screen)};
    void* reg_cell[1] = {reg_args};
    game_ui_phone_register_object(reg_cell, nullptr);

    CHECK(api->phone_call_show(api->ctx, "Safe Caller", "Connected", 0u, 0u,
                               VISE_GAMEUI_PHONE_CALL_CONNECTED, &id) == VISE_OK);
    uint64_t after_caller = 0u;
    uint64_t after_status = 0u;
    std::memcpy(&after_caller, call_screen + 8u + 0x30u, sizeof(after_caller));
    std::memcpy(&after_status, call_screen + 8u + 0x38u, sizeof(after_status));
    CHECK(after_caller == gc_ref_caller);
    CHECK(after_status == gc_ref_status);
    CHECK(call_screen[8u + 0x50u] == 1u);

    game_ui_set_phone_ready(runtime, false);
    return true;
}

struct FakeRadio {
    // Exercise byte-addressed radio fields with a deliberately misaligned object.
    alignas(void*) uint8_t padding = 0u;
    uint8_t object[0x20]{};
    uint8_t storage[0x100]{};
};
static_assert(offsetof(FakeRadio, object) == 1u);

FakeRadio g_fake_radio;

struct FakeRadioRegistry {
    std::array<uint8_t, 0x1000> manager{};
    std::array<void*, 141> table{};
    std::array<std::array<uint8_t, 0x380>, 141> stations{};
    std::array<std::array<uint8_t, 80>, 141> metadata{};
    std::array<std::array<uint8_t, 0x660>, 4> created_stations{};
    std::array<std::array<uint8_t, 80>, 4> created_metadata{};
    void* manager_ptr = nullptr;
    int metadata_used = 0;
    int stations_used = 0;
};

FakeRadioRegistry g_registry;

void* fake_radio_alloc(uint64_t size)
{
    if (size == 80u && g_registry.metadata_used < 4) {
        return g_registry.created_metadata[static_cast<std::size_t>(g_registry.metadata_used++)]
            .data();
    }
    if (size == 0x660u && g_registry.stations_used < 4) {
        return g_registry.created_stations[static_cast<std::size_t>(g_registry.stations_used++)]
            .data();
    }
    return nullptr;
}

void* fake_radio_ctor(void* station, const void* descriptor)
{
    std::memcpy(static_cast<uint8_t*>(station) + 0x360u, &descriptor, sizeof(descriptor));
    return station;
}

void fake_radio_init(void*)
{
}

void reset_registry()
{
    g_registry = FakeRadioRegistry{};
    g_registry.manager_ptr = g_registry.manager.data();
    for (std::size_t i = 0u; i < g_registry.table.size(); ++i) {
        auto* const station = g_registry.stations[i].data();
        auto* const metadata = g_registry.metadata[i].data();
        metadata[0] = 0x10u;
        const uint32_t flags = 0u;
        const uint32_t key = 0x1000u + static_cast<uint32_t>(i);
        const uint32_t order = 22000u + static_cast<uint32_t>(i);
        std::memcpy(metadata + 1u, &flags, sizeof(flags));
        std::memcpy(metadata + 8u, &key, sizeof(key));
        std::memcpy(metadata + 12u, &order, sizeof(order));
        std::memcpy(station + 0x360u, &metadata, sizeof(metadata));
        g_registry.table[i] = station;
    }
    std::memcpy(g_registry.manager.data() + 0x40u, g_registry.table.data(),
                g_registry.table.size() * sizeof(void*));
    const uint32_t count = 141u;
    const uint32_t unlocked = 22u;
    std::memcpy(g_registry.manager.data() + 0x840u, &count, sizeof(count));
    std::memcpy(g_registry.manager.data() + 0x964u, &unlocked, sizeof(unlocked));
}

void fake_radio_parser(void*, void* storage_field)
{
    auto* const object = reinterpret_cast<uint8_t*>(
        reinterpret_cast<uintptr_t>(storage_field) - 8u);
    const uint64_t vtable = 0x140000000ull + 0x61DA110ull;
    std::memcpy(object, &vtable, sizeof(vtable));
    uint8_t* const storage = g_fake_radio.storage;
    const uint16_t count = 2u;
    std::memcpy(object + 8u, &storage, sizeof(storage));
    std::memcpy(object + 0x10u, &count, sizeof(count));
    std::memcpy(object + 0x12u, &count, sizeof(count));
    std::memset(g_fake_radio.storage, 0, sizeof(g_fake_radio.storage));
    for (uint32_t i = 0; i < 2u; ++i) {
        uint32_t station = 0x11110000u + i;
        uint32_t display = 0x22220000u + i;
        std::memcpy(g_fake_radio.storage + i * 0x18u, &station, sizeof(station));
        std::memcpy(g_fake_radio.storage + i * 0x18u + 4u, &display, sizeof(display));
    }
}

bool test_radio()
{
    reset_fake();
    reset_registry();
    g_fake_radio = FakeRadio{};
    game_ui_text_reset();
    GameUiRuntime runtime{}; configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    runtime.radio_symbols_ok = true;
    runtime.radio_registry_ok = true;
    runtime.page_ready = true; // text hook serves our display name
    runtime.game.radio_manager_global = &g_registry.manager_ptr;
    runtime.game.radio_station_alloc = &fake_radio_alloc;
    runtime.game.radio_station_ctor = &fake_radio_ctor;
    runtime.game.radio_station_init = &fake_radio_init;
    game_ui_set_override_ready(runtime, false); // sets the active runtime pointer
    game_ui_radio_hook_install(reinterpret_cast<void*>(&fake_radio_parser));
    game_ui_set_radio_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    // The parser fills the title table; the hook caches it and appends ours.
    game_ui_radio_parser(nullptr, g_fake_radio.object + 8u);
    uint32_t id = 0u;
    CHECK(api->radio_station_add(api->ctx, "VISE Radio", 0u, &id) == VISE_OK);
    CHECK(id != 0u);
    uint16_t listed = 0u;
    std::memcpy(&listed, g_fake_radio.object + 0x10u, sizeof(listed));
    CHECK(listed == 3u);
    uint8_t* storage = nullptr;
    std::memcpy(&storage, g_fake_radio.object + 8u, sizeof(storage));
    uint32_t display = 0u;
    std::memcpy(&display, storage + 2u * 0x18u + 4u, sizeof(display));
    CHECK(display == game_ui_text_add("VISE Radio"));

    // The registry replace is what the wheel draws: a visible slot replaced,
    // count and unlocked unchanged (the mod's proven scheme).
    CHECK(g_registry.stations_used == 1);
    uint32_t count = 0u;
    uint32_t unlocked = 0u;
    std::memcpy(&count, g_registry.manager.data() + 0x840u, sizeof(count));
    std::memcpy(&unlocked, g_registry.manager.data() + 0x964u, sizeof(unlocked));
    CHECK(count == 141u);
    CHECK(unlocked == 22u);
    void* published_station = nullptr;
    std::memcpy(&published_station, g_registry.manager.data() + 0x40u + 20u * sizeof(void*),
                sizeof(published_station));
    CHECK(published_station == g_registry.created_stations[0].data());
    const void* metadata = nullptr;
    std::memcpy(&metadata, static_cast<const uint8_t*>(published_station) + 0x360u,
                sizeof(metadata));
    uint32_t key = 0u;
    std::memcpy(&key, static_cast<const uint8_t*>(metadata) + 8u, sizeof(key));
    // The registry slot keeps the stock key (slot 20 -> 0x1014 in the fake
    // table); the label is relabelled separately.
    CHECK(key == 0x1014u);

    // A second station takes the next visible slot, not the same one.
    uint32_t second_id = 0u;
    CHECK(api->radio_station_add(api->ctx, "VISE Radio 2", 0u, &second_id) == VISE_OK);
    std::memcpy(&published_station, g_registry.manager.data() + 0x40u + 19u * sizeof(void*),
                sizeof(published_station));
    CHECK(published_station == g_registry.created_stations[1].data());

    CHECK(api->radio_tile_set(api->ctx, id, 0u) == VISE_OK);
    CHECK(api->radio_station_remove(api->ctx, id) == VISE_OK);
    CHECK(api->radio_station_remove(api->ctx, second_id) == VISE_OK);
    std::memcpy(&listed, g_fake_radio.object + 0x10u, sizeof(listed));
    CHECK(listed == 2u);

    CHECK(api->radio_station_add(api->ctx, "", 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->radio_station_remove(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->radio_tile_set(api->ctx, 0u, 0u) == VISE_ERR_INVALID_ARG);

    // A count mismatch is refused before any write.
    const uint32_t wrong_count = 140u;
    std::memcpy(g_registry.manager.data() + 0x840u, &wrong_count, sizeof(wrong_count));
    CHECK(api->radio_station_add(api->ctx, "Refused", 0u, &id) == VISE_ERR_NOT_SUPPORTED);
    CHECK(id == 0u);
    std::memcpy(&unlocked, g_registry.manager.data() + 0x964u, sizeof(unlocked));
    CHECK(unlocked == 22u);

    game_ui_set_radio_ready(runtime, false);
    return true;
}

bool g_clear_message_should_fail = false;

vise_status_t fake_clear_message_toggle(void*, NativeCallContext&) noexcept
{
    return g_clear_message_should_fail ? VISE_ERR_INTERNAL : VISE_OK;
}

bool g_radio_null_storage = false;

void fake_radio_parser_null_storage(void*, void* storage_field)
{
    auto* const object = static_cast<uint8_t*>(storage_field) - 8u;
    const uint64_t vtable = 0x140000000ull + 0x61DA110ull;
    std::memcpy(object, &vtable, sizeof(vtable));
    uint8_t* const storage = g_radio_null_storage ? nullptr : g_fake_radio.storage;
    const uint16_t count = 2u;
    std::memcpy(object + 8u, &storage, sizeof(storage));
    std::memcpy(object + 0x10u, &count, sizeof(count));
    std::memcpy(object + 0x12u, &count, sizeof(count));
}

void* fake_allocate_fail(uint64_t)
{
    return nullptr;
}

bool test_null_ctx_and_out_param_zeroing()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    const char* status = "stale";
    CHECK(api->status(nullptr, &status) == VISE_ERR_INVALID_ARG);
    CHECK(status == nullptr);

    uint32_t id = 999u;
    CHECK(api->notice_show(nullptr, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u, 0.0f, nullptr, 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->hud_show(nullptr, 4, "T", "B", 0u, 0.0f, nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    int32_t out_i = 99;
    CHECK(api->hud_poll(nullptr, 1u, &out_i) == VISE_ERR_INVALID_ARG);
    CHECK(api->notice_cancel(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_show(nullptr, "x", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_pressed(nullptr, 1u, &out_i) == VISE_ERR_INVALID_ARG);
    CHECK(api->prompt_hide(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->group_show(nullptr, "h", nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->group_poll(nullptr, 1u, &out_i) == VISE_ERR_INVALID_ARG);
    CHECK(api->group_close(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    uint64_t handle = 999u;
    CHECK(api->page_show(nullptr, "h", "b", nullptr, 0u, 0u, 0u, &handle) == VISE_ERR_INVALID_ARG);
    CHECK(api->page_close(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->page_update(nullptr, 1u, "h", "b") == VISE_ERR_INVALID_ARG);
    CHECK(api->page_poll(nullptr, 1u, &out_i) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_add(nullptr, "r", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->pause_row_remove(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_section_add(nullptr, "s", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_section_remove(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_row_add(nullptr, 1u, "r", &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->settings_row_remove(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->radio_station_add(nullptr, "r", 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->radio_station_remove(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->radio_tile_set(nullptr, 1u, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->picture_load(nullptr, "a.png", "a", &handle) == VISE_ERR_INVALID_ARG);
    CHECK(api->picture_release(nullptr, 1u) == VISE_ERR_INVALID_ARG);
    CHECK(api->picture_bind(nullptr, 1u, 1u) == VISE_ERR_INVALID_ARG);

    // Out-parameter zeroing on error paths.
    int32_t slot = 42;
    CHECK(api->page_poll(api->ctx, 0u, &slot) == VISE_ERR_INVALID_ARG);
    CHECK(slot == 0);
    int32_t val = 42;
    int32_t changed = 42;
    CHECK(api->settings_row_poll(api->ctx, 0u, &val, &changed) == VISE_ERR_INVALID_ARG);
    CHECK(val == 0 && changed == 0);

    // Phone stub control-character and length validation + out_id zeroing.
    id = 123u;
    CHECK(api->phone_app_add(api->ctx, "bad\nname", "label", 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(id == 0u);
    id = 123u;
    CHECK(api->phone_reminder_add(api->ctx, "ok", "bad\x7F", &id) == VISE_ERR_INVALID_ARG);
    CHECK(id == 0u);
    id = 123u;
    const std::string too_long(256u, 'x');
    CHECK(api->phone_message_send(api->ctx, too_long.c_str(), "body", &id) == VISE_ERR_INVALID_ARG);
    CHECK(id == 0u);
    return true;
}

bool test_notice_seconds_and_text_bounds()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{};
    configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);
    uint32_t id = 0u;

    // NaN / +Inf / -Inf / > 60.0f rejected.
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u,
                           std::numeric_limits<float>::quiet_NaN(), nullptr, 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u,
                           std::numeric_limits<float>::infinity(), nullptr, 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u,
                           -std::numeric_limits<float>::infinity(), nullptr, 0u, &id) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u, 60.01f, nullptr, 0u,
                           &id) == VISE_ERR_INVALID_ARG);

    // Negative finite falls back to default; exact 60.0f succeeds.
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u, -5.0f, nullptr, 0u,
                           &id) == VISE_OK);
    CHECK(std::fabs(record_value<float>(0x4Cu) - 7.5f) < 0.001f);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "T", "B", 0u, 60.0f, nullptr, 0u,
                           &id) == VISE_OK);
    CHECK(std::fabs(record_value<float>(0x4Cu) - 60.0f) < 0.001f);

    // 255-byte UTF-8 boundary accepted; 256-byte and control bytes rejected.
    const std::string max_text(255u, 'a');
    const std::string over_text(256u, 'a');
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", max_text.c_str(), 0u, 0.0f,
                           nullptr, 0u, &id) == VISE_OK);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", over_text.c_str(), 0u, 0.0f,
                           nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "ctrl\x01" "byte", 0u, 0.0f,
                           nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_TIP, "", "del\x7F" "byte", 0u, 0.0f,
                           nullptr, 0u, &id) == VISE_ERR_INVALID_ARG);

    // Choice answers must NOT create prompts if HUD is unavailable.
    runtime.hud_disabled.store(true, std::memory_order_release);
    const char* answers[] = {"Yes", "No"};
    const int before_begin = g_prompts.begin;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Q", "Body", 0u, 0.0f, answers, 2u,
                           &id) == VISE_ERR_UNAVAILABLE);
    CHECK(g_prompts.begin == before_begin);
    return true;
}

bool test_notice_cancel_preserves_prompts_on_failure()
{
    reset_fake();
    g_clear_message_should_fail = true;
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    // Re-register clear_message_request with our controllable handler.
    NativeRegistry custom_registry;
    g_prompts = {};
    CHECK(custom_registry.register_native(gameui_prompt_register_begin_hash, &fake_prompt_begin) ==
          VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_set_type_hash, &fake_prompt_set_type) ==
          VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_set_control_action_hash,
                                          &fake_prompt_control) == VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_set_standard_mode_hash,
                                          &fake_prompt_standard) == VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_end_registration_hash, &fake_prompt_end) ==
          VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_is_just_pressed_hash,
                                          &fake_prompt_pressed) == VISE_OK);
    CHECK(custom_registry.register_native(gameui_prompt_delete_hash, &fake_prompt_delete) ==
          VISE_OK);
    CHECK(custom_registry.register_native(gameui_clear_message_request_hash,
                                          &fake_clear_message_toggle) == VISE_OK);

    GameUiRuntime runtime{};
    configure_runtime(runtime, &custom_registry);
    const auto* api = make_game_ui_api(runtime);

    const char* answers[] = {"Accept", "Decline"};
    uint32_t id = 0u;
    CHECK(api->notice_show(api->ctx, VISE_GAMEUI_NOTICE_CHOICE, "Offer", "Pick", 0u, 0.0f, answers,
                           2u, &id) == VISE_OK);
    CHECK(g_prompts.begin == 2);
    CHECK(g_prompts.deletes == 0);

    // Failed cancel must NOT delete prompts and must keep the notice tracked.
    CHECK(api->notice_cancel(api->ctx, id) == VISE_ERR_INTERNAL);
    CHECK(g_prompts.deletes == 0);

    // Subsequent successful cancel deletes the 2 prompts cleanly.
    g_clear_message_should_fail = false;
    CHECK(api->notice_cancel(api->ctx, id) == VISE_OK);
    CHECK(g_prompts.deletes == 2);
    CHECK(api->notice_cancel(api->ctx, id) == VISE_ERR_NOT_FOUND);
    return true;
}

bool test_thread_gate_all_surfaces()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{};
    configure_runtime(runtime, &registry);
    runtime.page_symbols_ok = true;
    runtime.pause_symbols_ok = true;
    runtime.settings_symbols_ok = true;
    runtime.radio_symbols_ok = true;
    game_ui_set_pages_ready(runtime, true);
    game_ui_set_pause_ready(runtime, true);
    game_ui_set_settings_ready(runtime, true);
    game_ui_set_radio_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    g_fake.thread_ok = false;
    int32_t out_i = 0;
    int32_t out_c = 0;
    uint32_t id = 0u;
    uint64_t key = 0u;
    CHECK(api->group_close(api->ctx, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->hud_poll(api->ctx, 1u, &out_i) == VISE_ERR_UNAVAILABLE);
    CHECK(api->page_poll(api->ctx, 1u, &out_i) == VISE_ERR_UNAVAILABLE);
    CHECK(api->pause_row_remove(api->ctx, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->settings_row_poll(api->ctx, 1u, &out_i, &out_c) == VISE_ERR_UNAVAILABLE);
    CHECK(api->radio_station_add(api->ctx, "R", 0u, &id) == VISE_ERR_UNAVAILABLE);
    CHECK(api->radio_station_remove(api->ctx, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->radio_tile_set(api->ctx, 1u, 0u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->picture_load(api->ctx, "x.png", "x", &key) == VISE_ERR_UNAVAILABLE);
    CHECK(api->picture_release(api->ctx, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->picture_bind(api->ctx, 1u, 1u) == VISE_ERR_UNAVAILABLE);
    return true;
}

bool test_group_capacity_no_prompt_leak()
{
    reset_fake();
    NativeRegistry registry;
    CHECK(register_fake_prompt_natives(registry));
    GameUiRuntime runtime{};
    configure_runtime(runtime, &registry);
    const auto* api = make_game_ui_api(runtime);

    const char* choices[] = {"One"};
    std::array<uint32_t, 16> ids{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        CHECK(api->group_show(api->ctx, "H", choices, 1u, &ids[i]) == VISE_OK);
    }
    const int begins_before = g_prompts.begin;
    uint32_t overflow_id = 0u;
    CHECK(api->group_show(api->ctx, "H", choices, 1u, &overflow_id) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(overflow_id == 0u);
    CHECK(g_prompts.begin == begins_before);

    for (uint32_t gid : ids)
        CHECK(api->group_close(api->ctx, gid) == VISE_OK);
    return true;
}

bool test_text_hook_fixed_double_buffer_and_no_slot_leaks()
{
    reset_fake();
    game_ui_text_reset();
    constexpr uint32_t kSettingsHash = 0x4D214AACu;

    CHECK(game_ui_text_add_fixed(0x12345678u, "Rejected") == 0u);
    CHECK(game_ui_text_add_fixed(kSettingsHash, "First") == kSettingsHash);
    void* const entry = game_ui_text_lookup_entry(kSettingsHash);
    CHECK(entry != nullptr);
    auto* const* const vtable = *static_cast<void* const* const*>(entry);
    const auto get_text = reinterpret_cast<bool (*)(void*, int, void*)>(vtable[1]);
    char rec1[0x30]{};
    CHECK(get_text(entry, 0, rec1));
    const char* ptr1 = *reinterpret_cast<const char**>(rec1 + 0x18u);
    CHECK(std::strcmp(ptr1, "First") == 0);

    // Updating the fixed hash switches to the alternate buffer cleanly.
    CHECK(game_ui_text_add_fixed(kSettingsHash, "Second") == kSettingsHash);
    char rec2[0x30]{};
    CHECK(get_text(entry, 0, rec2));
    const char* ptr2 = *reinterpret_cast<const char**>(rec2 + 0x18u);
    CHECK(std::strcmp(ptr2, "Second") == 0);
    CHECK(ptr2 != ptr1);

    // Repeated failed pause/settings row additions must not exhaust TextHook's 256 slots.
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.pause_symbols_ok = true;
    runtime.settings_symbols_ok = true;
    game_ui_set_pause_ready(runtime, true);
    game_ui_set_settings_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    uint32_t id = 0u;
    for (int i = 0; i < 4; ++i) {
        const std::string label = "Pause_" + std::to_string(i);
        CHECK(api->pause_row_add(api->ctx, label.c_str(), &id) == VISE_OK);
    }
    for (int i = 0; i < 300; ++i) {
        const std::string label = "OverflowPause_" + std::to_string(i);
        CHECK(api->pause_row_add(api->ctx, label.c_str(), &id) == VISE_ERR_OUT_OF_MEMORY);
    }
    for (int i = 0; i < 300; ++i) {
        const std::string label = "BadSecRow_" + std::to_string(i);
        CHECK(api->settings_row_add(api->ctx, 0xDEADBEEFu, label.c_str(), &id) ==
              VISE_ERR_NOT_FOUND);
    }
    CHECK(game_ui_text_add("StillHasRoom") != 0u);
    game_ui_text_reset();
    return true;
}

bool test_page_body_control_chars_and_newlines()
{
    reset_fake();
    game_ui_text_reset();
    game_ui_page_events_reset();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.page_symbols_ok = true;
    game_ui_set_pages_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);

    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status);
    CHECK(std::strstr(status, "pages=ready") != nullptr);

    const char* buttons[] = {"OK"};
    uint64_t handle = 0u;
    CHECK(api->page_show(api->ctx, "Multi", "Line 1\nLine 2\r\n\tIndented", buttons, 1u, 0u, 0u,
                         &handle) == VISE_OK);
    CHECK(api->page_update(api->ctx, handle, "Multi", "Bad\x01" "body") == VISE_ERR_INVALID_ARG);
    CHECK(api->page_update(api->ctx, handle, "Multi", "Bad\x7F" "body") == VISE_ERR_INVALID_ARG);
    CHECK(api->page_show(api->ctx, "Bad", "Ctrl\x1Bseq", buttons, 1u, 0u, 0u, &handle) ==
          VISE_ERR_INVALID_ARG);
    game_ui_text_reset();
    game_ui_page_events_reset();
    return true;
}

bool test_radio_hardening_null_storage_rollback_and_disabled()
{
    reset_fake();
    reset_registry();
    g_fake_radio = FakeRadio{};
    game_ui_text_reset();

    // Only radio ready -> api->available must be 1 and status must say radio=ready.
    GameUiRuntime runtime{};
    runtime.game = fake_game();
    runtime.game.radio_manager_global = &g_registry.manager_ptr;
    runtime.game.radio_station_alloc = &fake_radio_alloc;
    runtime.game.radio_station_ctor = &fake_radio_ctor;
    runtime.game.radio_station_init = &fake_radio_init;
    runtime.thread_ready = &fake_thread_ready;
    runtime.script_ready = &fake_script_ready;
    runtime.log = &fake_log;
    runtime.image_base = 0x140000000ull;
    runtime.radio_symbols_ok = true;
    runtime.radio_registry_ok = true;
    runtime.page_ready = true;
    game_ui_set_radio_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->available == 1u);
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK && status);
    CHECK(std::strstr(status, "radio=ready") != nullptr);

    // Null storage with count > 0 in radio parser must not crash/UB.
    g_radio_null_storage = true;
    game_ui_radio_hook_install(
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&fake_radio_parser_null_storage)));
    game_ui_radio_parser(nullptr, g_fake_radio.object + 8u);
    CHECK(runtime.radio_title_count == 0u);

    // Restore normal parser & add a station.
    game_ui_radio_hook_install(
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&fake_radio_parser)));
    game_ui_radio_parser(nullptr, g_fake_radio.object + 8u);
    uint32_t id = 0u;
    CHECK(api->radio_station_add(api->ctx, "Hardened FM", 0u, &id) == VISE_OK);
    CHECK(id != 0u);

    // Allocation failure during remove must roll back the station instead of erasing it.
    runtime.game.allocate = &fake_allocate_fail;
    CHECK(api->radio_station_remove(api->ctx, id) == VISE_ERR_INTERNAL);
    runtime.game.allocate = &fake_allocate;
    CHECK(api->radio_station_remove(api->ctx, id) == VISE_OK);

    // radio_disabled must block add, remove, and tile_set.
    runtime.radio_disabled.store(true, std::memory_order_release);
    CHECK(api->radio_station_add(api->ctx, "Off FM", 0u, &id) == VISE_ERR_UNAVAILABLE);
    CHECK(api->radio_station_remove(api->ctx, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(api->radio_tile_set(api->ctx, 1u, 0u) == VISE_ERR_UNAVAILABLE);
    game_ui_set_radio_ready(runtime, false);
    game_ui_text_reset();
    return true;
}

bool test_picture_empty_scripts_dir_rejected()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.scripts_dir.clear();
    const auto* api = make_game_ui_api(runtime);

    const auto image = std::filesystem::current_path() / "vise_empty_dir_test.png";
    {
        std::ofstream out(image, std::ios::binary);
        out << "dummy";
    }
    uint64_t key = 1u;
    CHECK(api->picture_load(api->ctx, "vise_empty_dir_test.png", "test", &key) ==
          VISE_ERR_INVALID_ARG);
    CHECK(key == 0u);

    std::error_code ec;
    std::filesystem::remove(image, ec);
    return true;
}

bool test_picture_package_asset_root()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);

    const auto to_utf8 = [](const std::filesystem::path& path) {
        const auto text = path.u8string();
        return std::string(reinterpret_cast<const char*>(text.data()), text.size());
    };
    const auto base = std::filesystem::temp_directory_path() /
                      "vise-game-ui-package-assets-test";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base / "packages" / "vise_trailer" / "assets", ec);
    std::filesystem::create_directories(base / "packages" / "vise_trailer" / "scripts", ec);

    const auto write_file = [](const std::filesystem::path& path, std::string_view bytes) {
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return static_cast<bool>(out);
    };
    CHECK(write_file(base / "packages" / "vise_trailer" / "assets" / "icon.png", "png"));
    CHECK(write_file(base / "packages" / "vise_trailer" / "scripts" / "main.luau", "--"));
    CHECK(write_file(base / "outside.png", "png"));

    runtime.scripts_dir.clear();
    runtime.packages_dir = to_utf8(base / "packages");

    uint64_t key = 1u;
    const auto icon = base / "packages" / "vise_trailer" / "assets" / "icon.png";
    CHECK(api->picture_load(api->ctx, to_utf8(icon).c_str(), "pkg_icon", &key) ==
          VISE_ERR_NOT_SUPPORTED);
    CHECK(key == 0u);
    CHECK(api->picture_load(api->ctx, "vise_trailer/assets/icon.png", "pkg_icon", &key) ==
          VISE_ERR_NOT_SUPPORTED);

    // Only <id>/assets/... is a package asset root.
    const auto script = base / "packages" / "vise_trailer" / "scripts" / "main.luau";
    CHECK(api->picture_load(api->ctx, to_utf8(script).c_str(), "pkg_script", &key) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->picture_load(api->ctx, to_utf8(base / "outside.png").c_str(), "outside", &key) ==
          VISE_ERR_INVALID_ARG);

    // Flat behavior stays: an absolute path inside scripts_dir is accepted.
    const auto flat = base / "flat";
    std::filesystem::create_directories(flat, ec);
    CHECK(write_file(flat / "flat.png", "png"));
    runtime.scripts_dir = to_utf8(flat);
    runtime.packages_dir.clear();
    CHECK(api->picture_load(api->ctx, to_utf8(flat / "flat.png").c_str(), "flat_abs", &key) ==
          VISE_ERR_NOT_SUPPORTED);

    std::filesystem::remove_all(base, ec);
    return true;
}

bool test_phone_screen_rect_and_open_state()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api != nullptr);
    CHECK(api->phone_is_open != nullptr);
    CHECK(api->phone_screen_rect != nullptr);
    CHECK(api->phone_set_screen_rect != nullptr);

    // Closed by default.
    int32_t open = -1;
    CHECK(api->phone_is_open(api->ctx, &open) == VISE_OK && open == 0);
    CHECK(api->phone_is_open(nullptr, &open) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_is_open(api->ctx, nullptr) == VISE_ERR_INVALID_ARG);

    // Default normalized rect matches calibrated 16:9 values.
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    CHECK(api->phone_screen_rect(api->ctx, &x, &y, &w, &h) == VISE_OK);
    CHECK(x > 0.7f && x < 0.85f);
    CHECK(y > 0.35f && y < 0.55f);
    CHECK(w > 0.1f && w < 0.3f);
    CHECK(h > 0.3f && h < 0.6f);

    // Null output pointers rejected cleanly.
    CHECK(api->phone_screen_rect(api->ctx, nullptr, &y, &w, &h) == VISE_ERR_INVALID_ARG);

    // Out-of-bounds / non-finite screen rects rejected without corrupting state.
    CHECK(api->phone_set_screen_rect(api->ctx, -0.1f, 0.4f, 0.2f, 0.4f) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_set_screen_rect(api->ctx, 0.9f, 0.4f, 0.2f, 0.4f) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_set_screen_rect(api->ctx, 0.5f, 0.5f, 0.0f, 0.4f) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_set_screen_rect(api->ctx, std::numeric_limits<float>::quiet_NaN(),
                                     0.4f, 0.2f, 0.4f) == VISE_ERR_INVALID_ARG);

    // Valid custom ultrawide rect persists across reads (even when off script thread).
    g_fake.thread_ok = false;
    CHECK(api->phone_set_screen_rect(api->ctx, 0.80f, 0.42f, 0.14f, 0.50f) == VISE_OK);
    CHECK(api->phone_screen_rect(api->ctx, &x, &y, &w, &h) == VISE_OK);
    CHECK(std::fabs(x - 0.80f) < 1e-5f);
    CHECK(std::fabs(y - 0.42f) < 1e-5f);
    CHECK(std::fabs(w - 0.14f) < 1e-5f);
    CHECK(std::fabs(h - 0.50f) < 1e-5f);

    // Phone open state tracks runtime.phone_home atomically (safe off script thread).
    runtime.phone_home.store(0x12345678ull, std::memory_order_release);
    CHECK(api->phone_is_open(api->ctx, &open) == VISE_OK && open == 1);
    runtime.phone_home.store(0u, std::memory_order_release);
    CHECK(api->phone_is_open(api->ctx, &open) == VISE_OK && open == 0);
    return true;
}

bool test_phone_lifecycle_and_overlay_interop()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    runtime.phone_event_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);
    game_ui_set_phone_events_ready(runtime, true);
    const auto peek = +[](uint32_t, void*) -> uint8_t { return 1u; };
    game_ui_phone_event_original().store(reinterpret_cast<void*>(peek));

    const auto* api = make_game_ui_api(runtime);
    CHECK(api != nullptr);
    CHECK(api->size >= offsetof(vise_gameui_api_v1, phone_overlay_set) +
                           sizeof(api->phone_overlay_set));
    static_assert(offsetof(vise_gameui_api_v1, phone_screen_state) >
                  offsetof(vise_gameui_api_v1, text_clear));
    static_assert(offsetof(vise_gameui_api_v1, phone_overlay_set) >
                  offsetof(vise_gameui_api_v1, phone_screen_state));
    CHECK(api->phone_screen_state != nullptr);
    CHECK(api->phone_overlay_set != nullptr);
    static_assert(sizeof(vise_gameui_phone_state_v1) == 128u);

    // Argument validation.
    vise_gameui_phone_state_v1 state{};
    CHECK(api->phone_screen_state(nullptr, &state) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_screen_state(api->ctx, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_ERR_INVALID_ARG); // size == 0
    state.size = static_cast<uint32_t>(sizeof(state) - 4u);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_ERR_INVALID_ARG);
    state.size = static_cast<uint32_t>(sizeof(state));

    CHECK(api->phone_overlay_set(nullptr, 1u, 1, "PandaMart") == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_overlay_set(api->ctx, 0u, 1, "PandaMart") == VISE_ERR_INVALID_ARG);
    CHECK(api->phone_overlay_set(api->ctx, 1u, 1, "bad\nlabel") == VISE_ERR_INVALID_ARG);
    const std::string too_long(64u, 'A');
    CHECK(api->phone_overlay_set(api->ctx, 1u, 1, too_long.c_str()) == VISE_ERR_INVALID_ARG);
    // Claiming while closed returns UNAVAILABLE; releasing while idle is idempotent OK.
    CHECK(api->phone_overlay_set(api->ctx, 1u, 1, "PandaMart") == VISE_ERR_UNAVAILABLE);
    CHECK(api->phone_overlay_set(api->ctx, 1u, 0, nullptr) == VISE_OK);

    // Initial closed snapshot.
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 0u && state.home_fill_active == 0u);
    CHECK(state.native_overlay_busy == 0u && state.overlay_token == 0u);
    CHECK(state.focused_app_id == 0u && state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_NONE);
    CHECK(state.focused_tile_id == 0u && state.focused_slot == -1);
    CHECK(state.home_fill_generation == 0u && state.home_clear_generation == 0u &&
          state.home_change_generation == 0u);
    CHECK(state.overlay_label[0] == '\0');

    // Construct a mock home screen with 2 stock tiles.
    alignas(8) uint8_t home[0x100]{};
    alignas(8) uint8_t home2[0x100]{};
    alignas(8) uint8_t home_class[0x80]{};
    alignas(8) uint8_t list[0x20]{};
    alignas(8) uint8_t array[0x100]{};
    alignas(8) uint8_t wrappers[3][0x20]{};
    alignas(8) uint8_t items[3][0x30]{};
    alignas(8) uint8_t wrapper_class[0x80]{};
    alignas(8) uint8_t item_class[0x80]{};
    *reinterpret_cast<void**>(home) = home_class;
    *reinterpret_cast<void**>(home2) = home_class;
    *reinterpret_cast<uint32_t*>(home_class + 0x18u) = 0x910D6A0Fu;
    *reinterpret_cast<void**>(home + 8u + 0x28u) = list;
    *reinterpret_cast<void**>(home2 + 8u + 0x28u) = list;
    *reinterpret_cast<void**>(list + 8u) = array;
    *reinterpret_cast<uint32_t*>(list + 0x10u) = 2u;
    *reinterpret_cast<uint32_t*>(list + 0x14u) = 1u;
    *reinterpret_cast<uint32_t*>(array + 0x8u) = 2u;
    *reinterpret_cast<uint32_t*>(array + 0xCu) = 16u;
    *reinterpret_cast<uint32_t*>(array + 0x10u) = 8u;
    *reinterpret_cast<uint32_t*>(array + 0x14u) = 1u;
    *reinterpret_cast<void**>(array + 0x20u) = wrapper_class;
    *reinterpret_cast<uint32_t*>(wrapper_class + 0x18u) = 0x3300F2B0u;
    *reinterpret_cast<uint32_t*>(item_class + 0x18u) = 0x5E564F80u;
    for (uint32_t i = 0; i < 2u; ++i) {
        *reinterpret_cast<void**>(wrappers[i]) = wrapper_class;
        *reinterpret_cast<void**>(wrappers[i] + 8u) = items[i];
        *reinterpret_cast<void**>(items[i]) = item_class;
        *reinterpret_cast<uint32_t*>(items[i] + 8u) = 0x1000u + i;
        *reinterpret_cast<uint32_t*>(items[i] + 0xCu) = 0x2000u + i;
        *reinterpret_cast<uint64_t*>(items[i] + 0x10u) = 0x3000u + i;
        *reinterpret_cast<void**>(array + 0x28u + i * 8u) = wrappers[i];
    }

    // 1) Home registration transitions home_active 0 -> 1 and bumps home_change_generation.
    uint64_t reg_args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home)};
    void* reg_cell[1] = {reg_args};
    game_ui_phone_register_object(reg_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 1u && state.home_fill_active == 0u);
    CHECK(state.home_clear_generation == 0u && state.home_fill_generation == 0u);
    CHECK(state.home_change_generation == 1u);
    // Duplicate registration of the same home does not spuriously bump generation.
    game_ui_phone_register_object(reg_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_change_generation == 1u);

    // 2) Add custom app, trigger grid clear -> fill cycle.
    uint32_t app_id = 0u;
    CHECK(api->phone_app_add(api->ctx, "vise_folder", "Folder", 0xABCDull, &app_id) == VISE_OK);
    CHECK(app_id != 0u);
    uint64_t clear_args[1] = {reinterpret_cast<uint64_t>(home) + 8u + 0x28u};
    void* clear_cell[1] = {clear_args};
    game_ui_phone_array_cleared(clear_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 1u && state.home_fill_active == 1u);
    CHECK(state.home_clear_generation == 1u && state.home_fill_generation == 0u);
    CHECK(state.home_change_generation == 2u);

    uint64_t text_args[3] = {0u, 0xA7853678ull, 0u};
    void* text_cell[1] = {text_args};
    game_ui_phone_text_created(text_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 1u && state.home_fill_active == 0u);
    CHECK(state.home_clear_generation == 1u && state.home_fill_generation == 1u);
    CHECK(state.home_change_generation == 3u);

    // 3) Focus tracking: stock tile -> VISE custom app -> native overlay -> back to VISE -> none.
    constexpr uint32_t channel = 0xC44A10D7u;
    uint8_t* fields = home + 8u;
    fields[0x40u] = 1u; // enable_inputs = 1
    uint32_t focus_stock[6] = {0x984750E7u, 1u, 0x1001u};
    CHECK(game_ui_phone_event_peek(channel, focus_stock) == 1u);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_STOCK_APP);
    CHECK(state.focused_app_id == 0x1001u && state.focused_tile_id == 0x1001u &&
          state.focused_slot == 1);
    const uint64_t gen_stock = state.home_change_generation;
    CHECK(gen_stock > 3u);

    uint32_t focus_vise[6] = {0x984750E7u, 2u, app_id};
    CHECK(game_ui_phone_event_peek(channel, focus_vise) == 1u && focus_vise[0] == 0u);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_VISE_APP);
    CHECK(state.focused_app_id == app_id && state.focused_tile_id == app_id &&
          state.focused_slot == 2);
    const uint64_t gen_vise = state.home_change_generation;
    CHECK(gen_vise > gen_stock);

    // 4) Explicit native overlay claim & release (also verified off the script thread!).
    g_fake.thread_ok = false;
    constexpr uint32_t pandamart_token = 0x504D0001u;
    CHECK(api->phone_overlay_set(api->ctx, pandamart_token, 1, "PandaMart") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 1u && state.overlay_token == pandamart_token);
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_NATIVE_OVERLAY);
    CHECK(state.focused_app_id == pandamart_token);
    CHECK(state.focused_tile_id == app_id && state.focused_slot == 2);
    CHECK(std::strcmp(state.overlay_label, "PandaMart") == 0);
    const uint64_t gen_overlay = state.home_change_generation;
    CHECK(gen_overlay == gen_vise + 1u);

    // Idempotent repeat does not bump generation; label change does.
    CHECK(api->phone_overlay_set(api->ctx, pandamart_token, 1, "PandaMart") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK &&
          state.home_change_generation == gen_overlay);
    CHECK(api->phone_overlay_set(api->ctx, pandamart_token, 1, "PandaMart Cart") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(std::strcmp(state.overlay_label, "PandaMart Cart") == 0);
    CHECK(state.home_change_generation == gen_overlay + 1u);

    // Wrong non-zero token cannot clobber the active overlay.
    CHECK(api->phone_overlay_set(api->ctx, 0xBAD00001u, 0, nullptr) == VISE_ERR_NOT_FOUND);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK && state.native_overlay_busy == 1u);

    // Matching token releases cleanly and restores underlying VISE focus.
    CHECK(api->phone_overlay_set(api->ctx, pandamart_token, 0, nullptr) == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 0u && state.overlay_token == 0u &&
          state.overlay_label[0] == '\0');
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_VISE_APP &&
          state.focused_app_id == app_id);
    CHECK(state.home_change_generation == gen_overlay + 2u);

    // Token 0 force-releases any active overlay.
    CHECK(api->phone_overlay_set(api->ctx, 0x504D0002u, 1, "OtherMod") == VISE_OK);
    CHECK(api->phone_overlay_set(api->ctx, 0u, 0, nullptr) == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK && state.native_overlay_busy == 0u);
    g_fake.thread_ok = true;

    // Back/exit event clears focus back to NONE.
    uint32_t back[6] = {0xBB5C7348u, 0u, 0xDE4D21CBu};
    CHECK(game_ui_phone_event_peek(channel, back) == 1u);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_NONE &&
          state.focused_app_id == 0u && state.focused_slot == -1);

    // 5) Automatic reset on grid clear + re-fill (crashed/non-cooperative native mod).
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0001u, 1, "CrashedMod") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK && state.native_overlay_busy == 1u);
    const uint64_t gen_before_clear = state.home_change_generation;
    *reinterpret_cast<uint32_t*>(list + 0x10u) = 2u;
    *reinterpret_cast<uint32_t*>(array + 0x8u) = 2u;
    game_ui_phone_array_cleared(clear_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 0u && state.overlay_token == 0u &&
          state.overlay_label[0] == '\0');
    CHECK(state.home_fill_active == 1u && state.home_clear_generation == 2u);
    CHECK(state.home_change_generation > gen_before_clear);
    // Even if a mod claims mid-fill, fill completion resets it cleanly.
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0002u, 1, "MidFill") == VISE_OK);
    game_ui_phone_text_created(text_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 0u && state.home_fill_active == 0u &&
          state.home_fill_generation == 2u);

    // 6) Automatic reset on phone unregister (close).
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0003u, 1, "StuckOnClose") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK && state.native_overlay_busy == 1u);
    const uint64_t gen_before_close = state.home_change_generation;
    uint64_t unreg_args[1] = {reinterpret_cast<uint64_t>(home)};
    void* unreg_cell[1] = {unreg_args};
    game_ui_phone_unregister_object(unreg_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 0u && state.native_overlay_busy == 0u &&
          state.overlay_token == 0u && state.overlay_label[0] == '\0');
    CHECK(state.focused_app_kind == VISE_GAMEUI_PHONE_FOCUS_NONE && state.focused_slot == -1);
    CHECK(state.home_change_generation == gen_before_close + 1u);
    // Stale release after close is a harmless no-op.
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0003u, 0, nullptr) == VISE_OK);

    // 7) Automatic reset on direct home re-registration (home -> home2 without unregister).
    game_ui_phone_register_object(reg_cell, nullptr);
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0004u, 1, "BeforeReopen") == VISE_OK);
    uint64_t reg2_args[2] = {0x5AF9E133ull, reinterpret_cast<uint64_t>(home2)};
    void* reg2_cell[1] = {reg2_args};
    game_ui_phone_register_object(reg2_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 1u && state.native_overlay_busy == 0u && state.overlay_token == 0u);

    // 8) Core restart cleanup resets all phone lifecycle state and clears active overlays.
    CHECK(api->phone_overlay_set(api->ctx, 0xCAFE0005u, 1, "BeforeRestart") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK && state.native_overlay_busy == 1u);
    uint32_t hud_verified = 0u;
    uint32_t hud_missing = 0u;
    (void)init_game_ui(runtime, 0u, 0u, "1.0.2.1", "", {}, nullptr, &fake_thread_ready,
                       &fake_script_ready, &fake_log, nullptr, hud_verified, hud_missing);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 0u && state.home_fill_active == 0u);
    CHECK(state.native_overlay_busy == 0u && state.overlay_token == 0u &&
          state.overlay_label[0] == '\0');
    CHECK(state.home_fill_generation == 0u && state.home_clear_generation == 0u &&
          state.home_change_generation == 0u);
    return true;
}

bool test_phone_grid_fill_close_publishes_overlay_clear()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.phone_symbols_ok = true;
    game_ui_phone_hook_install(
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original),
        reinterpret_cast<void*>(&fake_phone_original));
    game_ui_set_phone_ready(runtime, true);

    const auto* api = make_game_ui_api(runtime);
    CHECK(api != nullptr);
    vise_gameui_phone_state_v1 state{};
    state.size = static_cast<uint32_t>(sizeof(state));

    // home == 0 makes phone_text_checked return before fill-complete. Closing
    // with no overlay must not invent a generation bump.
    runtime.phone_fill_active.store(true, std::memory_order_release);
    uint64_t text_args[3] = {0u, 0xA7853678ull, 0u};
    void* text_cell[1] = {text_args};
    game_ui_phone_text_created(text_cell, nullptr);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_change_generation == 0u);
    CHECK(state.home_fill_generation == 0u);
    CHECK(!runtime.phone_fill_active.load(std::memory_order_acquire));

    runtime.phone_home.store(0x1000ull, std::memory_order_release);
    CHECK(api->phone_overlay_set(api->ctx, 0x0F110001u, 1, "GridFill") == VISE_OK);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 1u && state.overlay_token == 0x0F110001u);
    const uint64_t gen_busy = state.home_change_generation;
    const uint64_t fill_gen = state.home_fill_generation;
    CHECK(gen_busy >= 1u);

    // Drop home without unregistering so the overlay stays latched, then end
    // the fill. Pollers only see home_change_generation from the closing clear.
    runtime.phone_home.store(0u, std::memory_order_release);
    runtime.phone_fill_active.store(true, std::memory_order_release);
    game_ui_phone_text_created(text_cell, nullptr);
    CHECK(!runtime.phone_fill_active.load(std::memory_order_acquire));
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.home_active == 0u);
    CHECK(state.home_fill_generation == fill_gen);
    CHECK(state.home_change_generation == gen_busy + 1u);

    runtime.phone_home.store(0x1000ull, std::memory_order_release);
    CHECK(api->phone_screen_state(api->ctx, &state) == VISE_OK);
    CHECK(state.native_overlay_busy == 0u && state.overlay_token == 0u);
    CHECK(state.overlay_label[0] == '\0');
    return true;
}

bool test_teardown_clears_active_runtime_and_null_image_base()
{
    reset_fake();
    {
        GameUiRuntime temp{};
        configure_runtime(temp, nullptr);
        temp.pause_symbols_ok = true;
        temp.settings_symbols_ok = true;
        game_ui_set_pause_ready(temp, true);
        game_ui_set_settings_ready(temp, true);
        (void)make_game_ui_api(temp);
    }
    // After temp is destroyed, detours must not touch freed memory.
    uint64_t ref[2] = {0u, 0x1234ull};
    CHECK(game_ui_picture_ready(ref) == 0);
    float sz[2] = {1.0f, 1.0f};
    game_ui_picture_size(sz, 0x1234ull);
    CHECK(sz[0] == 0.0f && sz[1] == 0.0f);
    game_ui_radio_hook_install(nullptr);
    game_ui_radio_parser(nullptr, nullptr);
    game_ui_settings_hook_install(nullptr, nullptr);
    game_ui_settings_value_change(nullptr, nullptr);
    set_fake_pause_trampolines(false);
    game_ui_pause_send(nullptr, nullptr);
    CHECK(game_ui_pause_route(nullptr, nullptr) == 0);

    // init_game_ui with image_base == 0 must fail safely without probing low memory.
    GameUiRuntime runtime{};
    uint32_t verified = 99u;
    uint32_t missing = 0u;
    CHECK(!init_game_ui(runtime, 0u, 0x10000000u, "1.0.2.1", "", "", nullptr,
                        &fake_thread_ready, &fake_script_ready, &fake_log, nullptr, verified,
                        missing));
    CHECK(verified == 0u);
    CHECK(missing > 0u);
    return true;
}

bool test_pause_plugin_callbacks()
{
    reset_fake();
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    runtime.game.pause_is_open = [] { return g_ps.pause_visible; };
    runtime.pause_symbols_ok = true;
    game_ui_set_override_ready(runtime, false);
    game_ui_set_pause_ready(runtime, true);
    const auto* api = make_game_ui_api(runtime);
    CHECK(api->available == 1u);

    set_fake_pause_trampolines(true);

    // Plugin rows can register even when thread_ready() is false (e.g. inside vise_plugin_init).
    g_fake.thread_ok = false;
    uint32_t plugin_row_id = 0u;
    CHECK(game_ui_pause_plugin_row_add(runtime, "Custom Radio", &plugin_row_id) == VISE_OK);
    CHECK(plugin_row_id != 0u);
    // Duplicate label rejected.
    uint32_t dup_id = 0u;
    CHECK(game_ui_pause_plugin_row_add(runtime, "Custom Radio", &dup_id) ==
          VISE_ERR_ALREADY_REGISTERED);
    g_fake.thread_ok = true;

    // Luau pause_row_remove cannot remove a plugin-owned row.
    CHECK(api->pause_row_remove(api->ctx, plugin_row_id) == VISE_ERR_NOT_FOUND);

    // Attach a fake widget pointer to our plugin row and focus it via game_ui_pause_send.
    alignas(8) std::array<uint8_t, 0x200> fake_widget{};
    void* row_vtable = reinterpret_cast<void*>(static_cast<uintptr_t>(
        runtime.image_base + 0x6310470u));
    std::memcpy(fake_widget.data(), &row_vtable, sizeof(row_vtable));
    {
        std::lock_guard<std::mutex> guard(runtime.pause_mutex);
        runtime.pause_rows[0].widget = &fake_widget;
    }

    struct CallbackHarness {
        GameUiRuntime* rt = nullptr;
        uint32_t row_id = 0u;
        int select_count = 0;
        int command_count = 0;
        int rebuilt_count = 0;
        uint64_t last_rva = 0u;
        uint32_t last_kind = 0u;
        bool consume_unknown = true;
        bool return_on_back = false;
    } harness{&runtime, plugin_row_id};

    constexpr uint64_t kBackEventRva = 0x6318170ull;
    constexpr uint64_t kDownEventRva = 0x6318180ull;
    constexpr uint64_t kAcceptEventRva = 0x6318160ull;
    constexpr uint64_t kFocusGainedRva = 0x6317300ull;
    constexpr uint64_t kFocusLostRva = 0x6317340ull;

    game_ui_set_pause_callbacks(
        runtime,
        [](void* user, uint32_t row_id) noexcept -> int32_t {
            auto& h = *static_cast<CallbackHarness*>(user);
            if (row_id != h.row_id)
                return 0;
            ++h.select_count;
            (void)game_ui_pause_plugin_set_page_active(*h.rt, row_id, true, false);
            return 1;
        },
        [](void* user, uint32_t row_id, uint32_t kind, uint64_t event_rva, void*,
           void*) noexcept -> int32_t {
            auto& h = *static_cast<CallbackHarness*>(user);
            if (row_id != h.row_id)
                return 0;
            ++h.command_count;
            h.last_rva = event_rva;
            h.last_kind = kind;
            if (h.return_on_back && event_rva == 0x6318170ull) {
                (void)game_ui_pause_plugin_set_page_active(*h.rt, row_id, false, true);
                return 1;
            }
            return h.consume_unknown ? 1 : 0;
        },
        [](void* user) noexcept { ++static_cast<CallbackHarness*>(user)->rebuilt_count; },
        &harness);

    auto make_msg = [&](uint64_t rva) {
        std::array<uint8_t, 16> buf{};
        void* vtable = reinterpret_cast<void*>(static_cast<uintptr_t>(runtime.image_base + rva));
        std::memcpy(buf.data(), &vtable, sizeof(vtable));
        return buf;
    };

    auto focus_gained = make_msg(kFocusGainedRva);
    auto focus_lost = make_msg(kFocusLostRva);
    auto accept_ev = make_msg(kAcceptEventRva);
    auto down_ev = make_msg(kDownEventRva);
    auto back_ev = make_msg(kBackEventRva);
    alignas(8) std::array<uint8_t, 0x38> fake_router{};

    // An Accept cannot establish router ownership, even with a live focus index.
    game_ui_pause_send(&fake_widget, focus_gained.data());
    CHECK(runtime.pause_focused == 0);
    CHECK(runtime.pause_router == nullptr);
    CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 7);
    CHECK(harness.select_count == 0 && runtime.pause_focused == -1);
    g_ps.pause_route_calls = 0;
    const auto focus_on_pause = [&]() {
        const int before = g_ps.pause_route_calls;
        g_ps.focus_widget = &fake_widget;
        g_ps.focus_message = focus_gained.data();
        (void)game_ui_pause_route(&fake_router, down_ev.data());
        g_ps.pause_route_calls = before;
    };
    // 1. Capture the router from its original focus dispatch, then select.
    focus_on_pause();
    CHECK(runtime.pause_router == &fake_router && runtime.pause_focused == 0);
    CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 1);
    CHECK(harness.select_count == 1 && g_ps.pause_route_calls == 0);
    CHECK(runtime.pause_rows[0].custom_page_active);

    // 2. While plugin page is active, Down routes to on_command and is consumed.
    CHECK(game_ui_pause_route(&fake_router, down_ev.data()) == 1);
    CHECK(harness.command_count == 1 && harness.last_rva == kDownEventRva &&
          harness.last_kind == VISE_PAUSE_CMD_UNKNOWN && g_ps.pause_route_calls == 0);

    // 3. Unhandled command passes through to original pause router (returns 7).
    harness.consume_unknown = false;
    CHECK(game_ui_pause_route(&fake_router, down_ev.data()) == 7);
    CHECK(harness.command_count == 2 && g_ps.pause_route_calls == 1);

    // 4. Even if focus_lost happened while plugin page was open, returning to pause entry on Back
    //    consumes Back (no unpause!) AND restores focus to the same pause entry.
    game_ui_pause_send(&fake_widget, focus_lost.data());
    CHECK(runtime.pause_focused == -1);
    harness.return_on_back = true;
    CHECK(game_ui_pause_route(&fake_router, back_ev.data()) == 1);
    CHECK(!runtime.pause_rows[0].custom_page_active);
    CHECK(runtime.pause_focused == 0 && g_ps.pause_route_calls == 1);

    // 5. Pressing Back again now passes through to the game (unpause).
    CHECK(game_ui_pause_route(&fake_router, back_ev.data()) == 7);
    CHECK(g_ps.pause_route_calls == 2);

    // A restored index alone cannot arm Accept; a fresh focus delivery is required.
    CHECK(!runtime.pause_focus_live);
    CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 7);
    CHECK(harness.select_count == 1);
    focus_on_pause();
    // 6. Pressing Accept again re-enters the same pause menu entry cleanly.
    CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 1);
    CHECK(harness.select_count == 2 && runtime.pause_rows[0].custom_page_active);

    // Foreign routers must neither select nor dispatch commands, even while paused.
    alignas(8) std::array<uint8_t, 0x38> phone_router{};
    const int commands_before = harness.command_count;
    uint32_t flags = 0xA0002001u;
    std::memcpy(fake_widget.data() + 0x148u, &flags, sizeof(flags));
    CHECK(game_ui_pause_route(&phone_router, accept_ev.data()) == 7);
    CHECK(harness.select_count == 2 && harness.command_count == commands_before);
    CHECK(runtime.pause_focused == -1);
    CHECK(read_u32_test(fake_widget.data(), 0x148u) == (flags & ~0x2000u));
    CHECK(game_ui_pause_route(nullptr, accept_ev.data()) == 7);
    CHECK(harness.command_count == commands_before);
    CHECK(game_ui_pause_plugin_set_page_active(runtime, plugin_row_id, false, false) == VISE_OK);

    // The same address with changed binding lists is no longer the stamped router.
    focus_on_pause();
    const uint32_t changed_count = 1u;
    for (const std::size_t offset : {0x0Cu, 0x1Cu, 0x2Cu}) {
        std::memcpy(fake_router.data() + offset, &changed_count, sizeof(changed_count));
        CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 7);
        CHECK(harness.select_count == 2 && runtime.pause_focused == -1 &&
              !runtime.pause_focus_live);
        fake_router.fill(0u);
        focus_on_pause();
    }

    // Two clones: focus moves without FocusLost on the first, then to a stock row.
    uint32_t second_id = 0u;
    CHECK(game_ui_pause_plugin_row_add(runtime, "Other row", &second_id) == VISE_OK);
    alignas(8) std::array<uint8_t, 0x200> second_widget{};
    std::memcpy(second_widget.data(), &row_vtable, sizeof(row_vtable));
    runtime.pause_rows[1].widget = second_widget.data();
    focus_on_pause();
    std::memcpy(fake_widget.data() + 0x148u, &flags, sizeof(flags));
    std::memcpy(second_widget.data() + 0x148u, &flags, sizeof(flags));
    game_ui_pause_send(second_widget.data(), focus_gained.data());
    CHECK(runtime.pause_focused == 1);
    CHECK(read_u32_test(fake_widget.data(), 0x148u) == (flags & ~0x2000u));
    CHECK(read_u32_test(second_widget.data(), 0x148u) == flags);
    game_ui_pause_send(&fake_widget, focus_lost.data());
    CHECK(runtime.pause_focused == 1); // Late loss for the previous row.
    game_ui_pause_send(&fake_router, focus_gained.data());
    CHECK(runtime.pause_focused == -1);
    CHECK(read_u32_test(second_widget.data(), 0x148u) == (flags & ~0x2000u));
    CHECK(game_ui_pause_route(&fake_router, accept_ev.data()) == 7);
    CHECK(harness.select_count == 2);

    // A nested focus delivery from the original send takes precedence.
    g_ps.nested_focus_widget = second_widget.data();
    g_ps.nested_focus_message = focus_gained.data();
    game_ui_pause_send(&fake_widget, focus_gained.data());
    CHECK(runtime.pause_focused == 1 && runtime.pause_focus_live);

    // Gameplay / Phone Accept after close clears focus, page ownership and widgets.
    focus_on_pause();
    CHECK(game_ui_pause_plugin_set_page_active(runtime, plugin_row_id, true, false) == VISE_OK);
    std::memcpy(fake_widget.data() + 0x148u, &flags, sizeof(flags));
    g_ps.pause_visible = false;
    CHECK(game_ui_pause_route(&phone_router, accept_ev.data()) == 7);
    CHECK(harness.select_count == 2 && harness.command_count == commands_before);
    CHECK(!runtime.pause_open && !runtime.pause_router && runtime.pause_focused == -1);
    CHECK(!runtime.pause_rows[0].custom_page_active && !runtime.pause_rows[0].widget);
    CHECK(read_u32_test(fake_widget.data(), 0x148u) == (flags & ~0x2000u));

    // Closing inside the original router and closing without another route both reset state.
    g_ps.pause_visible = true;
    runtime.pause_rows[0].widget = &fake_widget;
    focus_on_pause();
    g_ps.close_on_route = true;
    CHECK(game_ui_pause_route(&fake_router, down_ev.data()) == 7);
    CHECK(!runtime.pause_open && runtime.pause_focused == -1 && !runtime.pause_router);
    g_ps.close_on_route = false;
    g_ps.pause_visible = true;
    runtime.pause_rows[0].widget = &fake_widget;
    focus_on_pause();
    g_ps.pause_visible = false;
    game_ui_game_thread_tick(runtime);
    CHECK(!runtime.pause_open && runtime.pause_focused == -1 && !runtime.pause_router);

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
    // Stale / unreadable row and event pointers are guarded on our inspection path.
    runtime.pause_rows[0].widget = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u));
    CHECK(game_ui_pause_route(&phone_router, accept_ev.data()) == 7);
    g_ps.pause_visible = true;
    runtime.pause_router = &fake_router;
    CHECK(game_ui_pause_route(&fake_router,
        reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000u))) == 7);
#endif
    CHECK(game_ui_pause_plugin_row_remove(runtime, second_id) == VISE_OK);
    // Cleanup and callback teardown.
    game_ui_set_pause_callbacks(runtime, nullptr, nullptr, nullptr, nullptr);
    CHECK(game_ui_pause_plugin_row_remove(runtime, plugin_row_id) == VISE_OK);
    CHECK(game_ui_pause_plugin_row_remove(runtime, plugin_row_id) == VISE_ERR_NOT_FOUND);
    return true;
}

// --- Map styles ------------------------------------------------------------

constexpr uint32_t map_style_first = 0x4D53544Cu;
constexpr uint32_t map_safehouse = 0xFA79D23Fu;
constexpr uint32_t map_waypoint = 0x85C4987Bu;
constexpr uint32_t map_sprite = 0xD6D67A87u;

// The title's style table: sorted keys, each entry's +8 the record the
// search answers. `globals` is where the title keeps the table's address and,
// at +8, its count.
struct MapTitle {
    alignas(8) std::array<uint8_t, 4u * 0x28u> table{};
    alignas(8) std::array<uint8_t, 0x10u> globals{};
    uint8_t sprite_vtable = 0u;
    uint8_t colour_vtable = 0u;

    MapTitle()
    {
        const uint32_t keys[] = {0x00000003u, map_waypoint, map_safehouse, 0xFFFFFFFFu};
        for (std::size_t i = 0; i < std::size(keys); ++i)
            std::memcpy(table.data() + i * 0x28u, &keys[i], sizeof(keys[i]));
        const uint8_t* const address = table.data();
        const uint16_t count = 4u;
        std::memcpy(globals.data(), &address, sizeof(address));
        std::memcpy(globals.data() + 8u, &count, sizeof(count));
    }

    const void* entry(std::size_t index) const { return table.data() + index * 0x28u + 8u; }
};

std::vector<uint32_t> g_set_asked;

// A style set holding the styles listed in a vector.
uint8_t fake_set_lookup(const void* set, uint32_t hash)
{
    g_set_asked.push_back(hash);
    const auto& held = *static_cast<const std::vector<uint32_t>*>(set);
    return std::find(held.begin(), held.end(), hash) != held.end() ? 1u : 0u;
}

void configure_map(GameUiRuntime& runtime, MapTitle& title)
{
    configure_runtime(runtime, nullptr);
    runtime.game.map_style_table = reinterpret_cast<const uint8_t* const*>(title.globals.data());
    runtime.game.map_sprite_vtable = &title.sprite_vtable;
    runtime.game.map_colour_vtable = &title.colour_vtable;
    runtime.map_symbols_ok = true;
    game_ui_map_style_test_original().store(reinterpret_cast<void*>(&fake_set_lookup));
    game_ui_set_map_ready(runtime, true);
    g_set_asked.clear();
}

vise_gameui_map_style_v1 map_style(const char* name, uint32_t sprite = map_sprite)
{
    vise_gameui_map_style_v1 style{};
    style.size = sizeof(style);
    style.name = name;
    style.sprite = sprite;
    return style;
}

const GameUiMapStyle::Record* searched(const MapTitle& title, uint32_t key)
{
    return static_cast<const GameUiMapStyle::Record*>(
        game_ui_map_style_search(title.table.data(), 4u, key));
}

bool test_map_style_validation()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    const auto* api = make_game_ui_api(runtime);
    uint32_t style = 1u;
    auto good = map_style("shop");
    CHECK(api->map_style_add(api->ctx, &good, &style) == VISE_ERR_NOT_SUPPORTED);
    CHECK(style == 0u);
    CHECK(api->map_style_remove(api->ctx, map_style_first) == VISE_ERR_NOT_SUPPORTED);

    configure_map(runtime, title);
    style = 1u;
    CHECK(api->map_style_add(nullptr, &good, &style) == VISE_ERR_INVALID_ARG);
    CHECK(style == 0u);
    CHECK(api->map_style_add(api->ctx, nullptr, &style) == VISE_ERR_INVALID_ARG);
    CHECK(api->map_style_add(api->ctx, &good, nullptr) == VISE_ERR_INVALID_ARG);
    auto bad = good;
    static_assert(offsetof(vise_gameui_map_style_v1, scale) == 32u);
    static_assert(offsetof(vise_gameui_map_style_v1, category) == 36u);
    static_assert(sizeof(vise_gameui_map_style_v1) == 40u);
    bad.size = static_cast<uint32_t>(offsetof(vise_gameui_map_style_v1, scale)) - 4u;
    style = 1u;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    CHECK(style == 0u);
    struct LegacyMapStyle {
        uint32_t size;
        uint32_t flags;
        const char* name;
        uint32_t parent_style;
        uint32_t sprite;
        uint32_t sprite_color;
        uint32_t frame_color;
    };
    static_assert(sizeof(LegacyMapStyle) == offsetof(vise_gameui_map_style_v1, scale));
    LegacyMapStyle legacy{static_cast<uint32_t>(sizeof(LegacyMapStyle)), 0u, "legacy_v1", 0u,
                          0x9386A142u, 0u, 0u};
    uint32_t legacy_id = 0u;
    CHECK(api->map_style_add(api->ctx, reinterpret_cast<const vise_gameui_map_style_v1*>(&legacy),
                             &legacy_id) == VISE_OK);
    CHECK(legacy_id == map_style_first);
    CHECK(api->map_style_remove(api->ctx, legacy_id) == VISE_OK);
    for (uint32_t flag : {VISE_GAMEUI_MAP_STYLE_SCALE, VISE_GAMEUI_MAP_STYLE_CATEGORY}) {
        legacy.flags = flag;
        CHECK(api->map_style_add(api->ctx, reinterpret_cast<const vise_gameui_map_style_v1*>(&legacy),
                                 &style) == VISE_ERR_INVALID_ARG);
        CHECK(style == 0u);
    }
    bad = map_style("");
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    bad = good;
    bad.flags = 16u;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    bad = good;
    bad.flags = VISE_GAMEUI_MAP_STYLE_SCALE;
    bad.scale = 0.25f;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    bad.scale = 2.5f;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    bad = good;
    bad.flags = VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR;
    bad.sprite_color = 0x1000000u;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);
    CHECK(style == 0u);

    // The parent must be a style in the title's table, and not one of ours.
    bad = good;
    bad.parent_style = 0x12345678u;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_NOT_FOUND);
    bad.parent_style = map_style_first;
    CHECK(api->map_style_add(api->ctx, &bad, &style) == VISE_ERR_INVALID_ARG);

    g_fake.thread_ok = false;
    CHECK(api->map_style_add(api->ctx, &good, &style) == VISE_ERR_UNAVAILABLE);
    CHECK(api->map_style_remove(api->ctx, map_style_first) == VISE_ERR_UNAVAILABLE);
    g_fake.thread_ok = true;

    CHECK(api->map_style_add(api->ctx, &good, &style) == VISE_OK);
    CHECK(style == map_style_first + 1u);
    CHECK(api->map_style_remove(api->ctx, 0u) == VISE_ERR_INVALID_ARG);
    CHECK(api->map_style_remove(api->ctx, map_safehouse) == VISE_ERR_NOT_FOUND);
    return true;
}

bool test_map_style_registry()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);
    CHECK(std::strstr(runtime.status_text.data(), "map=ready") != nullptr);

    uint32_t a = 0u;
    uint32_t b = 0u;
    uint32_t again = 0u;
    auto style_a = map_style("a");
    auto style_b = map_style("b");
    CHECK(api->map_style_add(api->ctx, &style_a, &a) == VISE_OK);
    CHECK(api->map_style_add(api->ctx, &style_b, &b) == VISE_OK);
    CHECK(a == map_style_first && b == a + 1u);

    // A reloaded script adds its style before the old version removes it:
    // each add holds the style, and it stays until every hold is released.
    CHECK(api->map_style_add(api->ctx, &style_a, &again) == VISE_OK);
    CHECK(again == a);
    CHECK(api->map_style_remove(api->ctx, a) == VISE_OK);
    CHECK(searched(title, a) != nullptr);
    CHECK(api->map_style_remove(api->ctx, a) == VISE_OK);
    CHECK(searched(title, a) == nullptr);
    CHECK(api->map_style_remove(api->ctx, a) == VISE_ERR_NOT_FOUND);

    // A released style keeps its slot for its name: a new name takes another.
    auto style_c = map_style("c");
    CHECK(api->map_style_add(api->ctx, &style_c, &again) == VISE_OK);
    CHECK(again == b + 1u);
    CHECK(api->map_style_add(api->ctx, &style_a, &again) == VISE_OK);
    CHECK(again == a);

    std::vector<std::string> names;
    for (int i = 3; i < 64; ++i)
        names.push_back("style " + std::to_string(i));
    for (const auto& name : names) {
        auto style = map_style(name.c_str());
        CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_OK);
    }
    CHECK(again == a + 63u);
    auto extra = map_style("one too many");
    CHECK(api->map_style_add(api->ctx, &extra, &again) == VISE_ERR_OUT_OF_MEMORY);

    // Full, a released name keeps its hash, since a blip may still name it: a
    // new name gets none, and the old name gets its own back.
    CHECK(api->map_style_remove(api->ctx, b) == VISE_OK);
    CHECK(api->map_style_add(api->ctx, &extra, &again) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(api->map_style_add(api->ctx, &style_b, &again) == VISE_OK);
    CHECK(again == b);
    return true;
}

bool test_map_style_search()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    // Every title key finds its entry; anything else finds nothing.
    const uint32_t keys[] = {0x00000003u, map_waypoint, map_safehouse, 0xFFFFFFFFu};
    for (std::size_t i = 0; i < std::size(keys); ++i)
        CHECK(game_ui_map_style_search(title.table.data(), 4u, keys[i]) == title.entry(i));
    for (const uint32_t key : {0u, 4u, 0x80000000u, map_safehouse + 1u, map_style_first})
        CHECK(game_ui_map_style_search(title.table.data(), 4u, key) == nullptr);
    CHECK(game_ui_map_style_search(title.table.data(), 0u, map_waypoint) == nullptr);
    CHECK(game_ui_map_style_search(title.table.data(), 2u, map_safehouse) == nullptr);

    uint32_t key = 0u;
    auto style = map_style("ours");
    style.parent_style = map_waypoint;
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const auto* const record = searched(title, key);
    CHECK(record != nullptr);
    CHECK(record->parent == map_waypoint && record->group == 0u && record->count == 1u);

    // A key of ours asked of another table is that table's key.
    MapTitle other;
    std::memcpy(other.table.data(), &key, sizeof(key));
    CHECK(game_ui_map_style_search(other.table.data(), 1u, key) == other.entry(0));
    CHECK(game_ui_map_style_search(title.table.data(), 4u, key + 1u) == nullptr);
    CHECK(game_ui_map_style_search(title.table.data(), 4u, map_safehouse) == title.entry(2));
    return true;
}

bool test_map_style_record()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("coloured");
    style.flags = VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR | VISE_GAMEUI_MAP_STYLE_FRAME_COLOR;
    style.sprite_color = 0x123456u;
    style.frame_color = 0xABCDEFu;
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const auto* record = searched(title, key);
    CHECK(record && record->parent == map_safehouse && record->group == 0u);
    CHECK(record->count == 3u && record->condition == 0u);

    const auto* const sprite =
        static_cast<const GameUiMapStyle::Component*>(record->components[0]);
    CHECK(sprite->vtable == &title.sprite_vtable && sprite->key == map_sprite);
    const auto* const glyph = static_cast<const uint8_t*>(record->components[1]);
    const auto* const frame = static_cast<const uint8_t*>(record->components[2]);
    CHECK(*reinterpret_cast<void* const*>(glyph) == &title.colour_vtable);
    CHECK(glyph[8] == 0x08u && glyph[0x14] == 1u);
    CHECK(read_u32_test(glyph, 0x10u) == 0x563412u); // red in the low byte
    CHECK(*reinterpret_cast<void* const*>(frame) == &title.colour_vtable);
    CHECK(frame[8] == 0x10u && frame[0x14] == 1u);
    CHECK(read_u32_test(frame, 0x10u) == 0xEFCDABu);

    // No sprite and no colour: the parent's look under a style of ours.
    auto plain = map_style("plain", 0u);
    CHECK(api->map_style_add(api->ctx, &plain, &key) == VISE_OK);
    record = searched(title, key);
    CHECK(record && record->parent == map_safehouse && record->count == 0u);
    return true;
}

bool test_map_style_record_lifetime()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("live");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const auto* const first = searched(title, key);
    CHECK(first != nullptr);
    const auto* const first_sprite =
        static_cast<const GameUiMapStyle::Component*>(first->components[0]);

    CHECK(api->map_style_remove(api->ctx, key) == VISE_OK);
    CHECK(searched(title, key) == nullptr);

    // The same fields after a reload get the very record a blip may still hold.
    uint32_t again = 0u;
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_OK);
    CHECK(again == key && searched(title, key) == first);

    // New fields get a new record; the old one stays as it was.
    style.sprite = 0x9386A142u;
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_OK);
    const auto* const second = searched(title, key);
    CHECK(second != nullptr && second != first);
    CHECK(static_cast<const GameUiMapStyle::Component*>(second->components[0])->key ==
          0x9386A142u);
    CHECK(first->count == 1u && first->components[0] == first_sprite);
    CHECK(first_sprite->key == map_sprite && first_sprite->vtable == &title.sprite_vtable);
    return true;
}

bool test_map_style_set_test()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("filtered");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const std::vector<uint32_t> safehouses{map_safehouse};
    const std::vector<uint32_t> waypoints{map_waypoint};

    // A style of ours shows where its parent shows, and nowhere else.
    CHECK(game_ui_map_style_shown(&safehouses, key) == 1u);
    CHECK(game_ui_map_style_shown(&waypoints, key) == 0u);
    CHECK(game_ui_map_style_shown(&waypoints, map_waypoint) == 1u);
    CHECK(g_set_asked == std::vector<uint32_t>({map_safehouse, map_safehouse, map_waypoint}));

    // Removed, it is asked about as itself, which no set of the title's holds.
    CHECK(api->map_style_remove(api->ctx, key) == VISE_OK);
    g_set_asked.clear();
    CHECK(game_ui_map_style_shown(&safehouses, key) == 0u);
    CHECK(g_set_asked == std::vector<uint32_t>({key}));
    return true;
}

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
bool test_map_style_fault()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("faulty");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    CHECK(searched(title, key) != nullptr);

    {
#if defined(_WIN32) && defined(_MSC_VER)
        void* const page = VirtualAlloc(nullptr, 4096u, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(page != nullptr);
#else
        void* const page = mmap(nullptr, 4096u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(page != MAP_FAILED);
#endif
        struct RestoreTable {
            GameUiRuntime& runtime;
            const uint8_t* const* table;
            void* page;

            ~RestoreTable()
            {
                runtime.game.map_style_table = table;
#if defined(_WIN32) && defined(_MSC_VER)
                VirtualFree(page, 0u, MEM_RELEASE);
#else
                munmap(page, 4096u);
#endif
            }
        } restore{runtime, runtime.game.map_style_table, page};
        runtime.game.map_style_table = static_cast<const uint8_t* const*>(page);
        CHECK(searched(title, key) == nullptr);
        CHECK(runtime.map_disabled.load());
    }
    CHECK(searched(title, key) == nullptr);
    CHECK(game_ui_map_style_search(title.table.data(), 4u, map_safehouse) == title.entry(2));
    const std::vector<uint32_t> safehouses{map_safehouse};
    CHECK(game_ui_map_style_shown(&safehouses, key) == 0u);
    CHECK(g_set_asked == std::vector<uint32_t>({key}));
    uint32_t again = 0u;
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_ERR_UNAVAILABLE);

    // The status says the surface is off, and only then.
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK);
    CHECK(std::strstr(status, "map=disabled (verified 0 of 24)") != nullptr);
    CHECK(std::strstr(runtime.status_text.data(), "map=ready") != nullptr);

    // Same-process core restart preserves the fault latch until game restart.
    game_ui_set_map_ready(runtime, true);
    CHECK(runtime.map_disabled.load());
    again = 1u;
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_ERR_UNAVAILABLE);
    CHECK(again == 0u);
    return true;
}

uint8_t faulting_set_lookup(const void* set, uint32_t hash)
{
    if (hash == map_safehouse) {
#if defined(_WIN32) && defined(_MSC_VER)
        const volatile std::uintptr_t address = 0u;
        return *reinterpret_cast<const volatile uint8_t*>(address);
#else
        std::raise(SIGSEGV);
        return 0u;
#endif
    }
    return fake_set_lookup(set, hash);
}

bool test_map_style_set_test_fault()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("asked");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);

    // A fault while the set is asked about the parent in its place turns the
    // map off, and the title gets the answer to what it asked.
    game_ui_map_style_test_original().store(reinterpret_cast<void*>(&faulting_set_lookup));
    const std::vector<uint32_t> safehouses{map_safehouse};
    CHECK(game_ui_map_style_shown(&safehouses, key) == 0u);
    CHECK(runtime.map_disabled.load());
    CHECK(g_set_asked == std::vector<uint32_t>({key}));
    game_ui_map_style_test_original().store(reinterpret_cast<void*>(&fake_set_lookup));
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK);
    CHECK(std::strstr(status, "map=disabled") != nullptr);
    return true;
}
#endif

bool test_map_style_stop_and_restart()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);
    uint32_t key = 0u;
    auto style = map_style("kept");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const auto* const record = searched(title, key);

    // Stopped, the detours read nothing of ours: the title's own search and
    // set test answer a hash of ours.
    CHECK(game_ui_map_stop());
    uint32_t rejected = 0u;
    CHECK(api->map_style_add(api->ctx, &style, &rejected) == VISE_ERR_UNAVAILABLE);
    CHECK(searched(title, key) == nullptr);
    const std::vector<uint32_t> safehouses{map_safehouse};
    CHECK(game_ui_map_style_shown(&safehouses, key) == 0u);
    CHECK(g_set_asked == std::vector<uint32_t>({key}));

    // A core restart: the old start's holds are gone, a name keeps its hash
    // and a look its record, which a blip of the old start may still hold.
    game_ui_set_map_ready(runtime, true);
    CHECK(runtime.map_styles[0].holds == 0u && searched(title, key) == nullptr);
    uint32_t again = 0u;
    auto other = map_style("new");
    CHECK(api->map_style_add(api->ctx, &other, &again) == VISE_OK && again == key + 1u);
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_OK && again == key);
    CHECK(searched(title, key) == record);
    CHECK(record->parent == map_safehouse && record->count == 1u);
    return true;
}

struct MapSpriteTitle {
    static constexpr uint32_t safehouse_key = 0x9386A142u;
    static constexpr uint32_t safehouse_second = 0x9386A143u;
    static constexpr uint32_t bank_key = 0x8A7166BCu;
    static constexpr uint32_t bank_second = 0x8A7166BDu;

    GameUiMapSpriteRecord safehouse_rec{};
    GameUiMapSpriteRecord safehouse_second_rec{};
    GameUiMapSpriteRecord bank_rec{};
    GameUiMapSpriteRecord bank_second_rec{};
    alignas(16) std::array<uint8_t, 4u * 16u> entries{};
    alignas(8) std::array<uint8_t, 16u> globals{};

    MapSpriteTitle()
    {
        auto seed = [](GameUiMapSpriteRecord& r, uint8_t tag) {
            for (std::size_t i = 0u; i < r.bytes.size(); ++i)
                r.bytes[i] = static_cast<uint8_t>((tag + i * 7u) | 1u);
        };
        auto set_u32 = [](GameUiMapSpriteRecord& r, std::size_t off, uint32_t v) {
            std::memcpy(r.bytes.data() + off, &v, sizeof(v));
        };
        seed(safehouse_rec, 0x10u);
        seed(safehouse_second_rec, 0x30u);
        seed(bank_rec, 0x50u);
        seed(bank_second_rec, 0x70u);
        set_u32(safehouse_rec, 0x54u, 0x11111111u);
        set_u32(safehouse_rec, 0x5Cu, safehouse_second);
        set_u32(safehouse_second_rec, 0x54u, 0x22222222u);
        set_u32(safehouse_second_rec, 0x5Cu, 0x33333333u);
        set_u32(bank_rec, 0x54u, 0x44444444u);
        set_u32(bank_rec, 0x5Cu, bank_second);
        set_u32(bank_second_rec, 0x54u, 0x55555555u);
        set_u32(bank_second_rec, 0x5Cu, 0x66666666u);

        // Sorted by unsigned key: bank_key, bank_second, safehouse_key, safehouse_second.
        const std::pair<uint32_t, const void*> rows[4] = {
            {bank_key, &bank_rec},
            {bank_second, &bank_second_rec},
            {safehouse_key, &safehouse_rec},
            {safehouse_second, &safehouse_second_rec},
        };
        for (std::size_t i = 0u; i < 4u; ++i) {
            std::memcpy(entries.data() + i * 16u, &rows[i].first, sizeof(uint32_t));
            std::memcpy(entries.data() + i * 16u + 8u, &rows[i].second, sizeof(const void*));
        }
        const uint8_t* const table = entries.data();
        const uint16_t count = 4u;
        std::memcpy(globals.data(), &table, sizeof(table));
        std::memcpy(globals.data() + 8u, &count, sizeof(count));
    }
};

const MapSpriteTitle* g_sprite_lookup_title = nullptr;

const void* VISE_CALL fake_sprite_lookup(uint32_t key)
{
    const auto& entries = g_sprite_lookup_title->entries;
    for (std::size_t offset = 0u; offset < entries.size(); offset += 16u) {
        if (read_u32_test(entries.data(), offset) != key)
            continue;
        const void* record = nullptr;
        std::memcpy(&record, entries.data() + offset + 8u, sizeof(record));
        return record;
    }
    return nullptr;
}

struct FakeSpriteLookup {
    explicit FakeSpriteLookup(const MapSpriteTitle& title) noexcept
    {
        g_sprite_lookup_title = &title;
        game_ui_map_sprite_lookup_original().store(reinterpret_cast<void*>(&fake_sprite_lookup));
    }
    ~FakeSpriteLookup()
    {
        game_ui_map_sprite_lookup_original().store(nullptr);
        g_sprite_lookup_title = nullptr;
    }
};

uint64_t VISE_CALL fake_sprite_setter(void* icon, uint32_t key, uint64_t a3, uint64_t a4)
{
    auto* const bytes = static_cast<uint8_t*>(icon);
    const void* const rec = game_ui_map_sprite_lookup_from(key, 0u);
    std::memcpy(bytes + 0x20u, &rec, sizeof(rec));
    const float init[2] = {0.5f, 0.25f};
    std::memcpy(bytes + 0x28u, init, sizeof(init));
    return (a3 ^ a4) + 0xCAFEu;
}

struct MidSetterSwap {
    const vise_gameui_api_v1* api = nullptr;
    const vise_gameui_map_sprite_v1* replacement = nullptr;
};
MidSetterSwap g_mid_swap{};

uint64_t VISE_CALL fake_sprite_setter_with_swap(void* icon, uint32_t key, uint64_t a3, uint64_t a4)
{
    auto* const bytes = static_cast<uint8_t*>(icon);
    const void* const rec = game_ui_map_sprite_lookup_from(key, 0u);
    std::memcpy(bytes + 0x20u, &rec, sizeof(rec));
    const float init[2] = {0.5f, 0.25f};
    std::memcpy(bytes + 0x28u, init, sizeof(init));
    // Simulate a concurrent replacement after 0x1CC3750 already bound the old record.
    if (g_mid_swap.api && g_mid_swap.replacement) {
        uint32_t swapped = 0u;
        (void)g_mid_swap.api->map_sprite_add(g_mid_swap.api->ctx, g_mid_swap.replacement, &swapped);
    }
    return (a3 ^ a4) + 0xCAFEu;
}

bool sprite_record_preserves_geometry(
    const GameUiMapSpriteRecord& actual,
    const GameUiMapSpriteRecord& model)
{
    for (std::size_t i = 0u; i < actual.bytes.size(); ++i) {
        if ((i >= 0x08u && i < 0x10u) || (i >= 0x40u && i < 0x44u) ||
            (i >= 0x54u && i < 0x58u) || (i >= 0x5Cu && i < 0x60u))
            continue;
        if (actual.bytes[i] != model.bytes[i])
            return false;
    }
    return true;
}

bool test_map_sprites_and_sizing()
{
    reset_fake();
    MapTitle title;
    MapSpriteTitle sprites;
    const FakeSpriteLookup lookup{sprites};
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    runtime.picture_ready.store(true, std::memory_order_release);
    runtime.image_base = 0x140000000ull;
    const uint64_t store_vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &store_vtable, sizeof(store_vtable));
    runtime.map_sprites_symbols_ok = true;
    runtime.map_list_sprites_symbols_ok = true;
    runtime.map_sizing_symbols_ok = true;
    runtime.game.map_sprite_table =
        reinterpret_cast<const uint8_t* const*>(sprites.globals.data());
    game_ui_map_sprite_setter_original().store(reinterpret_cast<void*>(&fake_sprite_setter));
    game_ui_set_map_sprites_ready(runtime, true, true, true);
    const auto* api = make_game_ui_api(runtime);

    constexpr uintptr_t list_ret = static_cast<uintptr_t>(0x140000000ull + 0x5A05D8Du + 5u);
    constexpr uintptr_t setter_ret = static_cast<uintptr_t>(0x140000000ull + 0x13016FCu + 5u);
    constexpr uintptr_t other_ret = static_cast<uintptr_t>(0x140000000ull + 0x1000u);

    // Size-only style (sprite = 0) works before any custom sprite is added, scales only
    // for the verified caller, and preserves the setter's return value and extra registers.
    vise_gameui_map_style_v1 size_only = map_style("size_only", 0u);
    size_only.flags = VISE_GAMEUI_MAP_STYLE_SCALE;
    size_only.scale = 1.5f;
    uint32_t size_only_key = 0u;
    CHECK(api->map_style_add(api->ctx, &size_only, &size_only_key) == VISE_OK);
    const auto* const size_only_rec = searched(title, size_only_key);
    CHECK(size_only_rec != nullptr && size_only_rec->count == 0u);
    alignas(16) std::array<uint8_t, 0x150> blip{};
    std::memcpy(blip.data() + 0x88u, &size_only_key, sizeof(size_only_key));
    const uint64_t ret_other =
        game_ui_map_set_sprite_from(blip.data() + 0xC0u, MapSpriteTitle::safehouse_key, 0x10u, 0x3u,
                                    other_ret);
    CHECK(ret_other == ((0x10u ^ 0x3u) + 0xCAFEu));
    float scaled[2] = {};
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.5f) < 1e-6f && std::fabs(scaled[1] - 0.25f) < 1e-6f);
    const uint64_t ret_verified =
        game_ui_map_set_sprite_from(blip.data() + 0xC0u, MapSpriteTitle::safehouse_key, 0x20u, 0x5u,
                                    setter_ret);
    CHECK(ret_verified == ((0x20u ^ 0x5u) + 0xCAFEu));
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.75f) < 1e-5f && std::fabs(scaled[1] - 0.375f) < 1e-5f);
    CHECK(game_ui_map_stop());
    (void)game_ui_map_set_sprite_from(blip.data() + 0xC0u, MapSpriteTitle::safehouse_key, 0u, 0u,
                                      setter_ret);
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(scaled[0] == 0.5f && scaled[1] == 0.25f);
    game_ui_set_map_ready(runtime, true);

    // Non-default size is rejected when sizing is unavailable or unsupported; 1.0 still works.
    runtime.map_sizing_ready.store(false, std::memory_order_release);
    uint32_t rejected = 99u;
    CHECK(api->map_style_add(api->ctx, &size_only, &rejected) == VISE_ERR_UNAVAILABLE &&
          rejected == 0u);
    runtime.map_sizing_symbols_ok = false;
    CHECK(api->map_style_add(api->ctx, &size_only, &rejected) == VISE_ERR_NOT_SUPPORTED &&
          rejected == 0u);
    size_only.scale = 1.0f;
    CHECK(api->map_style_add(api->ctx, &size_only, &rejected) == VISE_OK);
    CHECK(api->map_style_remove(api->ctx, rejected) == VISE_OK);
    runtime.map_sizing_symbols_ok = true;
    runtime.map_sizing_ready.store(true, std::memory_order_release);

    // 4x4 opaque red RGBA input.
    std::vector<uint8_t> rgba(4u * 4u * 4u, 255u);
    for (std::size_t i = 0u; i < 16u; ++i) {
        rgba[i * 4u + 1u] = 40u;
        rgba[i * 4u + 2u] = 20u;
    }

    uint32_t out_rev = 77u;
    vise_gameui_map_sprite_v1 spec{};
    spec.size = sizeof(spec);
    spec.name = "pin_icon";
    spec.rgba = rgba.data();
    spec.width = 4u;
    spec.height = 4u;
    spec.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_PIN;
    spec.fit = VISE_GAMEUI_MAP_SPRITE_FIT_INSIDE;
    spec.out_revision = &out_rev;

    // Validation + null ctx zeroing (including out_revision).
    uint32_t out = 99u;
    CHECK(api->map_sprite_add(nullptr, &spec, &out) == VISE_ERR_INVALID_ARG && out == 0u &&
          out_rev == 0u);
    auto bad = spec;
    bad.flags = 0x10u;
    out_rev = 55u;
    CHECK(api->map_sprite_add(api->ctx, &bad, &out) == VISE_ERR_INVALID_ARG && out == 0u &&
          out_rev == 0u);
    bad = spec;
    bad.flags = VISE_GAMEUI_MAP_SPRITE_RIM;
    bad.rim_width = 33u;
    CHECK(api->map_sprite_add(api->ctx, &bad, &out) == VISE_ERR_INVALID_ARG);
    bad = spec;
    bad.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_SILHOUETTE;
    CHECK(api->map_sprite_add(api->ctx, &bad, &out) == VISE_ERR_INVALID_ARG);
    bad = spec;
    bad.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_CIRCLE;
    bad.mask_rgba = rgba.data();
    CHECK(api->map_sprite_add(api->ctx, &bad, &out) == VISE_ERR_INVALID_ARG);

    // Refusal on pin's second (list) texture rolls back the primary texture and leaves state clean.
    g_fake.refuse_on_create_call = 2;
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_INTERNAL && out == 0u &&
          out_rev == 0u);
    CHECK(g_fake.register_calls == 1 && g_fake.remove_calls == 1 && g_fake.dict_dtor_calls == 1);
    CHECK(runtime.map_sprites_made_count == 0u && runtime.map_sprite_active[0].load() == nullptr);
    g_fake.refuse_on_create_call = 0;

    // When the store reports 2 holders during rollback, unremoved textures are tracked
    // against the 256 pool budget; game_ui_game_thread_tick drains one per tick (rotating
    // still-busy entries to the back) and skips while picture_ready is false.
    g_fake.slot_holders_return = 2u;
    const uint32_t saved_slot = g_fake.registered_slot;
    g_fake.registered_slot = 11u;
    g_fake.refuse_on_create_call = g_fake.create_calls + 2;
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_INTERNAL && out == 0u);
    g_fake.registered_slot = 22u;
    g_fake.refuse_on_create_call = g_fake.create_calls + 2;
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_INTERNAL && out == 0u);
    g_fake.registered_slot = saved_slot;
    CHECK(runtime.map_sprite_pending_release_count == 2u);
    CHECK(g_fake.remove_calls == 1);
    CHECK(runtime.map_sprite_pending_releases[0].slot == 11u &&
          runtime.map_sprite_pending_releases[1].slot == 22u);
    // Tick while still busy rotates front to back without dropping either entry.
    game_ui_game_thread_tick(runtime);
    CHECK(runtime.map_sprite_pending_release_count == 2u);
    CHECK(runtime.map_sprite_pending_releases[0].slot == 22u &&
          runtime.map_sprite_pending_releases[1].slot == 11u);
    // Tick skips when picture_ready is false.
    g_fake.slot_holders_return = 1u;
    runtime.picture_ready.store(false, std::memory_order_release);
    game_ui_game_thread_tick(runtime);
    CHECK(runtime.map_sprite_pending_release_count == 2u && g_fake.remove_calls == 1);
    // With picture_ready restored, one tick drains one pending entry without another sprite call;
    // the next add drains the remaining one.
    runtime.picture_ready.store(true, std::memory_order_release);
    game_ui_game_thread_tick(runtime);
    CHECK(runtime.map_sprite_pending_release_count == 1u && g_fake.remove_calls == 2);
    CHECK(runtime.map_sprite_pending_releases[0].slot == 11u);
    g_fake.refuse_on_create_call = 0;

    // Clean retry drains the remaining pending release and creates primary + second + head-only
    // list record, zeroes plate, patches dict/tex, preserves model geometry, and sets pin ratio.
    const std::size_t keys_before = g_fake.registered_keys.size();
    const std::size_t hashes_before = g_fake.added_tex_hashes.size();
    uint32_t pin_key = 0u;
    uint32_t pin_rev1 = 0u;
    spec.out_revision = &pin_rev1;
    CHECK(api->map_sprite_add(api->ctx, &spec, &pin_key) == VISE_OK);
    CHECK(runtime.map_sprite_pending_release_count == 0u && g_fake.remove_calls == 3);
    CHECK(pin_key == 0x4D535052u && pin_rev1 == 1u);
    CHECK(g_fake.registered_keys.size() == keys_before + 2u);
    CHECK(g_fake.added_tex_hashes.size() == hashes_before + 2u);
    const uint64_t expected_dict = g_fake.registered_keys[keys_before];
    const uint64_t expected_list_dict = g_fake.registered_keys[keys_before + 1u];
    const uint32_t expected_tex = g_fake.added_tex_hashes[hashes_before];
    const uint32_t expected_list_tex = g_fake.added_tex_hashes[hashes_before + 1u];

    const auto* const pin_primary =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(pin_key, other_ret));
    const auto* const pin_list =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(pin_key, list_ret));
    CHECK(pin_primary != nullptr && pin_list != nullptr && pin_list != pin_primary);
    uint64_t rec_dict = 0u;
    uint32_t rec_tex = 0u;
    uint32_t plate = 99u;
    uint32_t second_ref = 0u;
    std::memcpy(&rec_dict, pin_primary->bytes.data() + 0x08u, sizeof(rec_dict));
    std::memcpy(&rec_tex, pin_primary->bytes.data() + 0x40u, sizeof(rec_tex));
    std::memcpy(&plate, pin_primary->bytes.data() + 0x54u, sizeof(plate));
    std::memcpy(&second_ref, pin_primary->bytes.data() + 0x5Cu, sizeof(second_ref));
    CHECK(rec_dict == expected_dict && rec_tex == expected_tex && plate == 0u &&
          second_ref == 0x4D535052u + 64u);
    CHECK(sprite_record_preserves_geometry(*pin_primary, sprites.safehouse_rec));

    const auto* const pin_second =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(second_ref, other_ret));
    CHECK(pin_second != nullptr);
    std::memcpy(&rec_dict, pin_second->bytes.data() + 0x08u, sizeof(rec_dict));
    std::memcpy(&rec_tex, pin_second->bytes.data() + 0x40u, sizeof(rec_tex));
    std::memcpy(&plate, pin_second->bytes.data() + 0x54u, sizeof(plate));
    uint32_t second_next = 0u;
    std::memcpy(&second_next, pin_second->bytes.data() + 0x5Cu, sizeof(second_next));
    CHECK(rec_dict == expected_dict && rec_tex == expected_tex && plate == 0u &&
          second_next == 0x33333333u);
    CHECK(sprite_record_preserves_geometry(*pin_second, sprites.safehouse_second_rec));

    std::memcpy(&rec_dict, pin_list->bytes.data() + 0x08u, sizeof(rec_dict));
    std::memcpy(&rec_tex, pin_list->bytes.data() + 0x40u, sizeof(rec_tex));
    std::memcpy(&plate, pin_list->bytes.data() + 0x54u, sizeof(plate));
    uint32_t list_second_ref = 0u;
    std::memcpy(&list_second_ref, pin_list->bytes.data() + 0x5Cu, sizeof(list_second_ref));
    CHECK(rec_dict == expected_list_dict && rec_tex == expected_list_tex && plate == 0u &&
          list_second_ref == second_ref);
    CHECK(sprite_record_preserves_geometry(*pin_list, sprites.safehouse_rec));

    // Stock key lookup still resolves through guarded title table.
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::safehouse_key, other_ret) ==
          &sprites.safehouse_rec);

    // map_sprite_swap: a title sprite hash answers with ours until it is put back.
    constexpr uint32_t emoji_key = 0x21E7915Eu; // BLIP_EMOJI_TEMPERAMENT_01, not in the table
    CHECK(api->map_sprite_swap(nullptr, MapSpriteTitle::safehouse_key, pin_key) ==
          VISE_ERR_INVALID_ARG);
    CHECK(api->map_sprite_swap(api->ctx, 0u, pin_key) == VISE_ERR_INVALID_ARG);
    CHECK(api->map_sprite_swap(api->ctx, pin_key, pin_key) == VISE_ERR_INVALID_ARG);
    CHECK(api->map_sprite_swap(api->ctx, second_ref, pin_key) == VISE_ERR_INVALID_ARG);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, pin_key + 5u) ==
          VISE_ERR_NOT_FOUND);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, 0x12345678u) ==
          VISE_ERR_NOT_FOUND);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, 0u) == VISE_ERR_NOT_FOUND);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, pin_key) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::safehouse_key, other_ret) == pin_primary);
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::safehouse_key, list_ret) == pin_list);
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) == nullptr);
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, pin_key) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) == pin_primary);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, 0u) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::safehouse_key, other_ret) ==
          &sprites.safehouse_rec);
    CHECK(api->map_sprite_swap(api->ctx, MapSpriteTitle::safehouse_key, 0u) == VISE_ERR_NOT_FOUND);
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) == pin_primary);
    // 32 swaps at most; the 33rd changes nothing, and swapping a stock again reuses its entry.
    for (uint32_t i = 1u; i < 32u; ++i)
        CHECK(api->map_sprite_swap(api->ctx, 0x10000u + i, pin_key) == VISE_OK);
    CHECK(api->map_sprite_swap(api->ctx, 0x20000u, pin_key) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(game_ui_map_sprite_lookup_from(0x20000u, other_ret) == nullptr);
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, pin_key) == VISE_OK);
    for (uint32_t i = 1u; i < 32u; ++i)
        CHECK(api->map_sprite_swap(api->ctx, 0x10000u + i, 0u) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(0x10001u, other_ret) == nullptr);
    // emoji_key stays swapped to the pin until the pin's last hold goes (below).

    // Re-adding identical pin reuses record and creates no extra textures.
    const int created_after_pin = g_fake.create_calls;
    uint32_t pin_again = 0u;
    CHECK(api->map_sprite_add(api->ctx, &spec, &pin_again) == VISE_OK && pin_again == pin_key);
    CHECK(g_fake.create_calls == created_after_pin);
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);

    // Replacing the same sprite name allocates a fresh per-version secondary key while
    // keeping the retained old primary's +0x5C resolving to the old secondary record.
    std::vector<uint8_t> rgba_alt = rgba;
    rgba_alt[0] = 20u;
    rgba_alt[1] = 220u;
    auto alt_spec = spec;
    alt_spec.rgba = rgba_alt.data();
    alt_spec.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_CIRCLE;
    uint32_t alt_rev = 0u;
    alt_spec.out_revision = &alt_rev;
    uint32_t alt_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &alt_spec, &alt_key) == VISE_OK && alt_key == pin_key &&
          alt_rev == 2u);
    const auto* const alt_primary =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(pin_key, other_ret));
    CHECK(alt_primary != nullptr && alt_primary != pin_primary);
    uint32_t alt_second_ref = 0u;
    std::memcpy(&alt_second_ref, alt_primary->bytes.data() + 0x5Cu, sizeof(alt_second_ref));
    CHECK(alt_second_ref == 0x4D535052u + 64u + 1u);
    CHECK(game_ui_map_sprite_lookup_from(second_ref, other_ret) == pin_second);
    const auto* const alt_second =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(alt_second_ref, other_ret));
    CHECK(alt_second != nullptr && alt_second != pin_second);

    // VISE_GAMEUI_MAP_SPRITE_RESTORE reactivates rev 1 without baking or creating textures,
    // including when out_revision aliases restore_revision.
    const int created_before_restore = g_fake.create_calls;
    vise_gameui_map_sprite_v1 restore{};
    restore.size = sizeof(restore);
    restore.flags = VISE_GAMEUI_MAP_SPRITE_RESTORE;
    restore.name = "pin_icon";
    restore.restore_revision = pin_rev1;
    restore.out_revision = &restore.restore_revision;
    uint32_t restored_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &restore, &restored_key) == VISE_OK &&
          restored_key == pin_key && restore.restore_revision == pin_rev1);
    CHECK(g_fake.create_calls == created_before_restore);
    CHECK(game_ui_map_sprite_lookup_from(pin_key, other_ret) == pin_primary);
    CHECK(game_ui_map_sprite_lookup_from(pin_key, list_ret) == pin_list);
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);
    // Bad restore revision or mismatched name returns NOT_FOUND and zeroes out_revision.
    restore.restore_revision = 99u;
    CHECK(api->map_sprite_add(api->ctx, &restore, &restored_key) == VISE_ERR_NOT_FOUND &&
          restored_key == 0u && restore.restore_revision == 0u);
    restore.restore_revision = pin_rev1;
    restore.name = "wrong_name";
    CHECK(api->map_sprite_add(api->ctx, &restore, &restored_key) == VISE_ERR_NOT_FOUND &&
          restored_key == 0u && restore.restore_revision == 0u);

    // Pin skips creating a head-only list texture when list hook is unavailable.
    runtime.map_list_sprites_ready.store(false, std::memory_order_release);
    const int created_before_nolist = g_fake.create_calls;
    auto nolist_spec = spec;
    nolist_spec.name = "pin_nolist";
    uint32_t nolist_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &nolist_spec, &nolist_key) == VISE_OK);
    CHECK(g_fake.create_calls == created_before_nolist + 1);
    const auto* const nolist_rec =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(nolist_key, other_ret));
    CHECK(nolist_rec != nullptr &&
          game_ui_map_sprite_lookup_from(nolist_key, list_ret) == nolist_rec);
    CHECK(api->map_sprite_remove(api->ctx, nolist_key) == VISE_OK);
    runtime.map_list_sprites_ready.store(true, std::memory_order_release);

    // Stock safehouse frame keeps stock plate and uses primary in list lookup.
    vise_gameui_map_sprite_v1 framed = spec;
    framed.name = "framed_icon";
    framed.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_SAFEHOUSE;
    uint32_t framed_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &framed, &framed_key) == VISE_OK);
    const auto* const framed_rec =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(framed_key, other_ret));
    CHECK(framed_rec != nullptr);
    CHECK(game_ui_map_sprite_lookup_from(framed_key, list_ret) == framed_rec);
    std::memcpy(&plate, framed_rec->bytes.data() + 0x54u, sizeof(plate));
    CHECK(plate == 0x11111111u);

    runtime.phone_ready = true;
    runtime.phone_item_source_symbols_ok = true;
    runtime.text_ready = true;
    runtime.map_rows_symbols_ok = true;
    game_ui_set_map_rows_ready(runtime, true, false);
    vise_gameui_map_row_v1 row{};
    row.size = sizeof(row);
    row.name = "pins";
    row.label = "Pins";
    vise_gameui_map_style_v1 st = map_style("shaped_style");
    st.sprite = pin_key;
    CHECK(api->map_row_add(api->ctx, &row, &st.category) == VISE_OK);
    st.flags = VISE_GAMEUI_MAP_STYLE_SCALE | VISE_GAMEUI_MAP_STYLE_CATEGORY;
    st.scale = 1.5f;
    uint32_t style_key = 0u;
    CHECK(api->map_style_add(api->ctx, &st, &style_key) == VISE_OK);
    const auto* const style_rec = searched(title, style_key);
    CHECK(style_rec && style_rec->count == 3u);
    CHECK(static_cast<const GameUiMapStyle::Component*>(style_rec->components[1])->key == st.category);
    const auto* const glyph = static_cast<const uint8_t*>(style_rec->components[2]);
    uint32_t colour = 0u;
    std::memcpy(&colour, glyph + 0x10u, sizeof(colour));
    CHECK(glyph[8] == 0x08u && colour == 0xFFFFFFu);

    // Independent pin ratio: 124 * 49 / 47 / 96.
    constexpr float expected_pin_scale = (124.0f * 49.0f / 47.0f) / 96.0f;
    std::memcpy(blip.data() + 0x88u, &style_key, sizeof(style_key));
    (void)game_ui_map_set_sprite_from(blip.data() + 0xC0u, pin_key, 0u, 0u, setter_ret);
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.5f * 1.5f * expected_pin_scale) < 1e-4f);
    CHECK(std::fabs(scaled[1] - 0.25f * 1.5f * expected_pin_scale) < 1e-4f);

    // Concurrent replacement after 0x1CC3750 binds the pin record must still apply the
    // pin record's scale (not the replacement's 1.0 scale).
    auto framed_replace = spec;
    framed_replace.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_SAFEHOUSE;
    framed_replace.out_revision = nullptr;
    g_mid_swap = {api, &framed_replace};
    game_ui_map_sprite_setter_original().store(
        reinterpret_cast<void*>(&fake_sprite_setter_with_swap));
    (void)game_ui_map_set_sprite_from(blip.data() + 0xC0u, pin_key, 0u, 0u, setter_ret);
    g_mid_swap = {};
    game_ui_map_sprite_setter_original().store(reinterpret_cast<void*>(&fake_sprite_setter));
    const void* bound_rec = nullptr;
    std::memcpy(&bound_rec, blip.data() + 0xE0u, sizeof(bound_rec));
    CHECK(bound_rec == pin_primary);
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.5f * 1.5f * expected_pin_scale) < 1e-4f);
    CHECK(std::fabs(scaled[1] - 0.25f * 1.5f * expected_pin_scale) < 1e-4f);
    // Clean up the extra hold taken by the mid-setter replacement.
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);

    uint32_t stock_style = map_safehouse;
    std::memcpy(blip.data() + 0x88u, &stock_style, sizeof(stock_style));
    (void)game_ui_map_set_sprite_from(blip.data() + 0xC0u, MapSpriteTitle::safehouse_key, 0u, 0u,
                                      setter_ret);
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.5f) < 1e-6f && std::fabs(scaled[1] - 0.25f) < 1e-6f);

    // Releasing pin down to 0 holds drops primary lookup but keeps both secondary keys resolvable.
    CHECK(api->map_style_remove(api->ctx, style_key) == VISE_OK);
    CHECK(api->map_row_remove(api->ctx, st.category) == VISE_OK);
    CHECK(game_ui_map_rows_stop());
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);
    CHECK(api->map_sprite_remove(api->ctx, framed_key) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(pin_key, other_ret) == nullptr);
    // The pin's last hold took its swap with it.
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) == nullptr);
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, 0u) == VISE_ERR_NOT_FOUND);
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, pin_key) == VISE_ERR_NOT_FOUND);
    CHECK(game_ui_map_sprite_lookup_from(second_ref, other_ret) == pin_second);
    CHECK(game_ui_map_sprite_lookup_from(alt_second_ref, other_ret) == alt_second);

    // Stop + restart.
    CHECK(game_ui_map_sprites_stop());
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_UNAVAILABLE);
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, pin_key) == VISE_ERR_UNAVAILABLE);
    game_ui_set_map_sprites_ready(runtime, true, true, true);
    CHECK(api->map_sprite_add(api->ctx, &spec, &pin_again) == VISE_OK && pin_again == pin_key);
    // A restart drops the holds and the swaps with them.
    CHECK(api->map_sprite_swap(api->ctx, emoji_key, pin_key) == VISE_OK);
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) != nullptr);
    game_ui_set_map_sprites_ready(runtime, true, true, true);
    CHECK(game_ui_map_sprite_lookup_from(emoji_key, other_ret) == nullptr);
    CHECK(api->map_sprite_add(api->ctx, &spec, &pin_again) == VISE_OK && pin_again == pin_key);
    CHECK(api->map_sprite_remove(api->ctx, pin_key) == VISE_OK);
    CHECK(game_ui_map_sprites_stop());
    CHECK(game_ui_map_stop());
    return true;
}

#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
bool test_map_sprite_faults_and_picture_disable()
{
    reset_fake();
    MapTitle title;
    MapSpriteTitle sprites;
    const FakeSpriteLookup lookup{sprites};
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    runtime.picture_ready.store(true, std::memory_order_release);
    runtime.image_base = 0x140000000ull;
    const uint64_t store_vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &store_vtable, sizeof(store_vtable));
    runtime.map_sprites_symbols_ok = true;
    runtime.map_list_sprites_symbols_ok = true;
    runtime.map_sizing_symbols_ok = true;
    runtime.game.map_sprite_table =
        reinterpret_cast<const uint8_t* const*>(sprites.globals.data());
    int log_count = 0;
    runtime.log = [](void* user, const char*) noexcept { ++*static_cast<int*>(user); };
    runtime.log_user = &log_count;
    game_ui_set_map_sprites_ready(runtime, true, true, true);
    const auto* api = make_game_ui_api(runtime);

    // 1. A picture-store fault disables pictures and flips map_sprites status to disabled,
    //    while map=ready and ordinary map styles keep working.
    std::vector<uint8_t> rgba(4u * 4u * 4u, 255u);
    vise_gameui_map_sprite_v1 spec{};
    spec.size = sizeof(spec);
    spec.name = "store_fault";
    spec.rgba = rgba.data();
    spec.width = 4u;
    spec.height = 4u;
    spec.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_CIRCLE;
    g_fake.fault_on_create_call = 1;
    uint32_t out = 99u;
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_INTERNAL && out == 0u);
    g_fake.fault_on_create_call = 0;
    CHECK(!runtime.picture_ready.load() && runtime.picture_disabled.load());
    const char* status = nullptr;
    CHECK(api->status(api->ctx, &status) == VISE_OK);
    CHECK(std::strstr(status, "map=ready") != nullptr);
    CHECK(std::strstr(status, "map_sprites=disabled") != nullptr);
    CHECK(std::strstr(status, "pictures=unavailable") != nullptr);
    CHECK(api->map_sprite_add(api->ctx, &spec, &out) == VISE_ERR_UNAVAILABLE);
    auto ordinary = map_style("still_works");
    uint32_t style_out = 0u;
    CHECK(api->map_style_add(api->ctx, &ordinary, &style_out) == VISE_OK);
    CHECK(api->map_style_remove(api->ctx, style_out) == VISE_OK);

    // 2. Unreadable template memory affects the registration attempt alone.
    constexpr std::size_t page_size = 4096u;
#if defined(_WIN32) && defined(_MSC_VER)
    void* const pages = VirtualAlloc(nullptr, 2u * page_size, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(pages != nullptr);
#else
    void* const pages = mmap(nullptr, 2u * page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED);
#endif
    struct FreePage {
        void* p;
        ~FreePage()
        {
#if defined(_WIN32) && defined(_MSC_VER)
            VirtualFree(p, 0u, MEM_RELEASE);
#else
            munmap(p, 2u * page_size);
#endif
        }
    } guard{pages};
#if defined(_WIN32) && defined(_MSC_VER)
    CHECK(VirtualAlloc(pages, page_size, MEM_COMMIT, PAGE_READWRITE) == pages);
#else
    CHECK(mprotect(pages, page_size, PROT_READ | PROT_WRITE) == 0);
#endif
    auto* const page = static_cast<uint8_t*>(pages) + page_size;

    runtime.picture_ready.store(true, std::memory_order_release);
    runtime.picture_disabled.store(false, std::memory_order_release);
    uint32_t kept_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &spec, &kept_key) == VISE_OK);
    const auto* const kept_primary =
        static_cast<const GameUiMapSpriteRecord*>(game_ui_map_sprite_lookup_from(kept_key, 0u));
    CHECK(kept_primary != nullptr);
    uint32_t kept_second_ref = 0u;
    std::memcpy(&kept_second_ref, kept_primary->bytes.data() + 0x5Cu, sizeof(kept_second_ref));
    const void* const kept_second = game_ui_map_sprite_lookup_from(kept_second_ref, 0u);
    CHECK(kept_second != nullptr);
    auto unreadable = spec;
    unreadable.rgba = page;
    CHECK(api->map_sprite_add(api->ctx, &unreadable, &out) == VISE_ERR_INVALID_ARG);
    unreadable.rgba = nullptr;
    unreadable.image_path = reinterpret_cast<const char*>(page);
    runtime.scripts_dir = ".";
    CHECK(api->map_sprite_add(api->ctx, &unreadable, &out) == VISE_ERR_INVALID_ARG);

    constexpr uintptr_t setter_lookup_ret = 0x140000000ull + 0x13017C2u;
    CHECK(game_ui_map_sprite_lookup_from(0u, setter_lookup_ret) == nullptr);
    auto retry = spec;
    retry.name = "template_reload";
    retry.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_BANK;
    runtime.game.map_sprite_table = reinterpret_cast<const uint8_t* const*>(page);
    log_count = 0;
    CHECK(api->map_sprite_add(api->ctx, &retry, &out) == VISE_ERR_UNAVAILABLE && out == 0u);
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::safehouse_key, setter_lookup_ret) ==
          &sprites.safehouse_rec);
    CHECK(game_ui_map_sprite_lookup_from(kept_key, 0u) == kept_primary);
    CHECK(game_ui_map_sprite_lookup_from(kept_second_ref, 0u) == kept_second);
    CHECK(!runtime.map_sprites_disabled.load() && log_count == 0);

    // A snapshot with an old pointer and a new count can hit a protected page.
    uint8_t* const edge = page - 16u;
    std::memcpy(edge, sprites.entries.data(), 16u);
    const uint8_t* table = edge;
    std::memcpy(sprites.globals.data(), &table, sizeof(table));
    uint16_t count = 2u;
    std::memcpy(sprites.globals.data() + sizeof(table), &count, sizeof(count));
    runtime.game.map_sprite_table = reinterpret_cast<const uint8_t* const*>(sprites.globals.data());
    CHECK(api->map_sprite_add(api->ctx, &retry, &out) == VISE_ERR_UNAVAILABLE && out == 0u);

    // A record at page-8 is only 8-byte aligned. The copy must fault if the next
    // page is protected, then succeed when the same record spans two readable pages.
    table = sprites.entries.data();
    count = 4u;
    std::memcpy(sprites.globals.data(), &table, sizeof(table));
    std::memcpy(sprites.globals.data() + sizeof(table), &count, sizeof(count));
    const void* const bank = page - 8u;
    std::memcpy(sprites.entries.data() + 8u, &bank, sizeof(bank));
    CHECK(api->map_sprite_add(api->ctx, &retry, &out) == VISE_ERR_UNAVAILABLE && out == 0u);
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::bank_key, setter_lookup_ret) == bank);
#if defined(_WIN32) && defined(_MSC_VER)
    CHECK(VirtualAlloc(page, page_size, MEM_COMMIT, PAGE_READWRITE) == page);
#else
    CHECK(mprotect(page, page_size, PROT_READ | PROT_WRITE) == 0);
#endif
    std::memcpy(page - 8u, sprites.bank_rec.bytes.data(), sprites.bank_rec.bytes.size());
    CHECK(api->map_sprite_add(api->ctx, &retry, &out) == VISE_OK && out != 0u);
    const auto* const copied = static_cast<const GameUiMapSpriteRecord*>(
        game_ui_map_sprite_lookup_from(out, 0u));
    CHECK(copied != nullptr && sprite_record_preserves_geometry(*copied, sprites.bank_rec));
    CHECK(!runtime.map_sprites_disabled.load() && log_count == 0);
    CHECK(game_ui_map_sprites_stop());
    CHECK(game_ui_map_sprite_lookup_from(MapSpriteTitle::bank_key, setter_lookup_ret) == bank);
    CHECK(game_ui_map_sprite_lookup_from(kept_second_ref, 0u) == nullptr);
    CHECK(game_ui_map_stop());
    return true;
}
#endif

#if defined(_WIN32) && defined(_M_X64)
decltype(&VirtualQuery) g_real_virtual_query = nullptr;
decltype(&SetThreadStackGuarantee) g_real_stack_guarantee = nullptr;
uint32_t g_virtual_queries = 0u;
uint32_t g_stack_guarantee_calls = 0u;

SIZE_T WINAPI count_virtual_query(LPCVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size)
{
    ++g_virtual_queries;
    return g_real_virtual_query(address, info, size);
}

BOOL WINAPI count_stack_guarantee(PULONG size)
{
    ++g_stack_guarantee_calls;
    return g_real_stack_guarantee(size);
}

struct SpriteTableReload {
    const uint8_t* guarded_page;
    uint8_t* globals;
    const uint8_t* replacement;
    uint32_t hits = 0u;
};
thread_local SpriteTableReload* g_sprite_table_reload = nullptr;

LONG CALLBACK reload_sprite_table(EXCEPTION_POINTERS* info)
{
    auto* const reload = g_sprite_table_reload;
    const auto* const fault = info->ExceptionRecord;
    if (!reload || fault->ExceptionCode != STATUS_GUARD_PAGE_VIOLATION ||
        fault->NumberParameters < 2u || fault->ExceptionInformation[1] -
            reinterpret_cast<uintptr_t>(reload->guarded_page) >= hook_test::CodePage::size)
        return EXCEPTION_CONTINUE_SEARCH;
    // Let the first copy finish on the old, still readable table. The snapshot
    // check must detect the new pointer and copy the new geometry on its retry.
    std::memcpy(reload->globals, &reload->replacement, sizeof(reload->replacement));
    ++reload->hits;
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool test_map_sprite_jump_hooks_real_alignment()
{
    reset_fake();
    MapTitle title;
    MapSpriteTitle sprites;
    GameUiRuntime runtime{};
    uint32_t verified = 0u;
    uint32_t missing = 0u;
    CHECK(!init_game_ui(runtime, 0u, 0u, "unknown", {}, {}, nullptr, &fake_thread_ready,
                        &fake_script_ready, &fake_log, nullptr, verified, missing));
    configure_map(runtime, title);
    runtime.picture_ready.store(true, std::memory_order_release);
    runtime.image_base = 0x140000000ull;
    const uint64_t store_vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &store_vtable, sizeof(store_vtable));
    runtime.map_sprites_symbols_ok = true;
    runtime.map_list_sprites_symbols_ok = true;
    runtime.map_sizing_symbols_ok = true;
    runtime.game.map_sprite_table =
        reinterpret_cast<const uint8_t* const*>(sprites.globals.data());
    game_ui_set_map_sprites_ready(runtime, true, true, true);
    const auto* api = make_game_ui_api(runtime);

    // Allocate a 64 KiB-aligned executable page to match real PE image-base alignment.
    auto* const base = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x2000u, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    CHECK(base != nullptr && (reinterpret_cast<uintptr_t>(base) & 0xFFFu) == 0u);
    struct FreeCode {
        uint8_t* p;
        ~FreeCode() { VirtualFree(p, 0u, MEM_RELEASE); }
    } code_guard{base};
    std::memset(base, 0xCC, 0x2000u);

    // Match the title's prologue and alignment, with the RIP-relative count
    // aimed at the fixture. The rest of the fixture handles one stock key.
    std::array<uint8_t, 8> lookup_prologue = {
        0x56, 0x0F, 0xB7, 0x15, 0, 0, 0, 0,
    };
    uint8_t* const lookup_target = base + 0x750u;
    uint8_t* const lookup_data = base + 0x1000u;
    const auto count_disp = static_cast<int32_t>(lookup_data - (lookup_target + 8u));
    std::memcpy(lookup_prologue.data() + 4u, &count_disp, sizeof(count_disp));
    std::memcpy(lookup_target, lookup_prologue.data(), lookup_prologue.size());
    constexpr uint16_t stock_count = 1u;
    std::memcpy(lookup_data, &stock_count, sizeof(stock_count));
    alignas(16) std::array<uint8_t, sizeof(GameUiMapSpriteRecord) + 8u> stock_bytes{};
    const void* const stock_record = stock_bytes.data() + 8u;
    std::memcpy(lookup_data + 8u, &stock_record, sizeof(stock_record));
    std::array<uint8_t, 25> lookup_tail = {
        0x85, 0xD2,                          // test edx, edx (the relocated count)
        0x74, 0x11,                          // je miss
        0x81, 0xF9, 0, 0, 0, 0,              // cmp ecx, stock key
        0x75, 0x09,                          // jne miss
        0x48, 0x8B, 0x05, 0, 0, 0, 0,        // mov rax, [rip + stock record pointer]
        0x5E, 0xC3,                          // pop rsi; ret
        0x31, 0xC0, 0x5E, 0xC3,              // miss: xor eax, eax; pop rsi; ret
    };
    auto* const tail_addr = lookup_target + lookup_prologue.size();
    const auto record_disp = static_cast<int32_t>((lookup_data + 8u) - (tail_addr + 19u));
    const uint32_t stock_key = MapSpriteTitle::safehouse_key;
    std::memcpy(lookup_tail.data() + 6u, &stock_key, sizeof(stock_key));
    std::memcpy(lookup_tail.data() + 15u, &record_disp, sizeof(record_disp));
    std::memcpy(tail_addr, lookup_tail.data(), lookup_tail.size());

    // 0x13017A0 -> offset 0x7A0 (% 8 == 0), exact 1.0.2.1 prologue + body that calls
    // lookup_target(edx), stores [rsi + 0x20] = rax, writes {0.5f, 0.25f} at [rsi + 0x28],
    // and returns 0x123456789ABCDEF0ULL in rax.
    constexpr std::array<uint8_t, 7> setter_prologue = {
        0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30,
    };
    uint8_t* const setter_target = base + 0x7A0u;
    std::memcpy(setter_target, setter_prologue.data(), setter_prologue.size());
    uint8_t* p = setter_target + setter_prologue.size();
    // mov rsi, rcx; mov ecx, edx
    const uint8_t setup_lookup[] = {0x48, 0x89, 0xCE, 0x89, 0xD1, 0xE8};
    std::memcpy(p, setup_lookup, sizeof(setup_lookup));
    p += sizeof(setup_lookup);
    const auto lookup_disp = static_cast<int32_t>(lookup_target - (p + 4));
    std::memcpy(p, &lookup_disp, sizeof(lookup_disp));
    p += 4;
    constexpr uint8_t setter_tail[] = {
        0x48, 0x89, 0x46, 0x20,                                           // mov [rsi+0x20], rax
        0xC7, 0x46, 0x28, 0x00, 0x00, 0x00, 0x3F,                         // mov dword ptr [rsi+0x28], 0.5f
        0xC7, 0x46, 0x2C, 0x00, 0x00, 0x80, 0x3E,                         // mov dword ptr [rsi+0x2C], 0.25f
        0x48, 0xB8, 0xF0, 0xDE, 0xBC, 0x9A, 0x78, 0x56, 0x34, 0x12,       // mov rax, 0x123456789ABCDEF0
        0x48, 0x83, 0xC4, 0x30,                                           // add rsp, 0x30
        0x5B, 0x5F, 0x5E, 0xC3,                                           // pop rbx; pop rdi; pop rsi; ret
    };
    std::memcpy(p, setter_tail, sizeof(setter_tail));

    // Emit two caller stubs for lookup and two for setter so _ReturnAddress() matches real call sites.
    auto emit_caller = [](uint8_t* stub, uint8_t* callee, uintptr_t& out_ret) {
        // sub rsp, 0x28; call rel32; add rsp, 0x28; ret
        stub[0] = 0x48;
        stub[1] = 0x83;
        stub[2] = 0xEC;
        stub[3] = 0x28;
        stub[4] = 0xE8;
        const auto disp = static_cast<int32_t>(callee - (stub + 9));
        std::memcpy(stub + 5, &disp, sizeof(disp));
        out_ret = reinterpret_cast<uintptr_t>(stub + 9);
        stub[9] = 0x48;
        stub[10] = 0x83;
        stub[11] = 0xC4;
        stub[12] = 0x28;
        stub[13] = 0xC3;
    };
    uintptr_t verified_list_ret = 0u;
    uintptr_t other_lookup_ret = 0u;
    uintptr_t verified_setter_ret = 0u;
    uintptr_t other_setter_ret = 0u;
    uint8_t* const list_caller = base + 0x900u;
    uint8_t* const main_caller = base + 0x920u;
    uint8_t* const sizing_caller = base + 0x940u;
    uint8_t* const plain_caller = base + 0x960u;
    emit_caller(list_caller, lookup_target, verified_list_ret);
    emit_caller(main_caller, lookup_target, other_lookup_ret);
    emit_caller(sizing_caller, setter_target, verified_setter_ret);
    emit_caller(plain_caller, setter_target, other_setter_ret);
    FlushInstructionCache(GetCurrentProcess(), base, 0x2000u);

    JumpHook lookup_hook{};
    JumpHook setter_hook{};
    std::string err;
    CHECK(lookup_hook.install(lookup_target, reinterpret_cast<void*>(&game_ui_map_sprite_lookup),
                              lookup_prologue, lookup_prologue.size(),
                              JumpHook::RipRelative{1u, 7u}, &err,
                              &game_ui_map_sprite_lookup_original()));
    CHECK(setter_hook.install(setter_target, reinterpret_cast<void*>(&game_ui_map_set_sprite),
                              setter_prologue, setter_prologue.size(), std::nullopt, &err,
                              &game_ui_map_sprite_setter_original()));
    game_ui_map_set_return_addrs(verified_list_ret, verified_setter_ret);

    using LookupFn = const void*(VISE_CALL*)(uint32_t);
    using SetterFn = uint64_t(VISE_CALL*)(void*, uint32_t);
    const auto call_list = reinterpret_cast<LookupFn>(list_caller);
    const auto call_main = reinterpret_cast<LookupFn>(main_caller);
    const auto call_sizing = reinterpret_cast<SetterFn>(sizing_caller);
    const auto call_plain = reinterpret_cast<SetterFn>(plain_caller);

    hook_test::IatOverride api_calls;
    CHECK(api_calls.install("VirtualQuery", &count_virtual_query, g_real_virtual_query));
    CHECK(api_calls.install("SetThreadStackGuarantee", &count_stack_guarantee, g_real_stack_guarantee));
    g_virtual_queries = 0u;
    g_stack_guarantee_calls = 0u;
    for (int i = 0; i < 16000; ++i) {
        CHECK(call_main(stock_key) == stock_record);
        CHECK(call_list(stock_key) == stock_record);
        CHECK(call_main(0u) == nullptr);
    }
    alignas(16) std::array<uint8_t, 0x150> blip{};
    CHECK(call_sizing(blip.data() + 0xC0u, stock_key) == 0x123456789ABCDEF0ull);
    const void* assigned_record = nullptr;
    std::memcpy(&assigned_record, blip.data() + 0xE0u, sizeof(assigned_record));
    CHECK(assigned_record == stock_record);
    CHECK(call_sizing(blip.data() + 0xC0u, 0u) == 0x123456789ABCDEF0ull);
    std::memcpy(&assigned_record, blip.data() + 0xE0u, sizeof(assigned_record));
    CHECK(assigned_record == nullptr);
    CHECK(g_virtual_queries == 0u && g_stack_guarantee_calls == 0u);

    // Add a pin sprite and a scaled style.
    std::vector<uint8_t> rgba(4u * 4u * 4u, 255u);
    vise_gameui_map_sprite_v1 spec{};
    spec.size = sizeof(spec);
    spec.name = "win_pin";
    spec.rgba = rgba.data();
    spec.width = 4u;
    spec.height = 4u;
    spec.shape = VISE_GAMEUI_MAP_SPRITE_SHAPE_PIN;
    uint32_t pin_key = 0u;
    CHECK(api->map_sprite_add(api->ctx, &spec, &pin_key) == VISE_OK);
    vise_gameui_map_style_v1 st = map_style("win_style");
    st.sprite = pin_key;
    st.flags = VISE_GAMEUI_MAP_STYLE_SCALE;
    st.scale = 1.5f;
    uint32_t style_key = 0u;
    CHECK(api->map_style_add(api->ctx, &st, &style_key) == VISE_OK);

    const void* const main_rec = call_main(pin_key);
    const void* const list_rec = call_list(pin_key);
    CHECK(main_rec != nullptr && list_rec != nullptr && list_rec != main_rec);

    std::memcpy(blip.data() + 0x88u, &style_key, sizeof(style_key));
    CHECK(call_plain(blip.data() + 0xC0u, pin_key) == 0x123456789ABCDEF0ull);
    float scaled[2] = {};
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    CHECK(std::fabs(scaled[0] - 0.5f) < 1e-6f && std::fabs(scaled[1] - 0.25f) < 1e-6f);

    CHECK(call_sizing(blip.data() + 0xC0u, pin_key) == 0x123456789ABCDEF0ull);
    std::memcpy(scaled, blip.data() + 0xE8u, sizeof(scaled));
    constexpr float expected_pin_scale = (124.0f * 49.0f / 47.0f) / 96.0f;
    CHECK(std::fabs(scaled[0] - 0.5f * 1.5f * expected_pin_scale) < 1e-4f);
    CHECK(std::fabs(scaled[1] - 0.25f * 1.5f * expected_pin_scale) < 1e-4f);

    g_virtual_queries = 0u;
    g_stack_guarantee_calls = 0u;
    CHECK(call_main(stock_key) == stock_record && call_list(stock_key) == stock_record);
    CHECK(call_main(0u) == nullptr);
    CHECK(g_virtual_queries == 0u && g_stack_guarantee_calls == 0u);

    {
        hook_test::CodePage old_table;
        CHECK(old_table.allocate());
        std::memcpy(old_table.bytes, sprites.entries.data(), sprites.entries.size());
        CHECK(old_table.protect(0u, hook_test::CodePage::size, PAGE_READWRITE | PAGE_GUARD));
        const uint8_t* const old_entries = old_table.bytes;
        std::memcpy(sprites.globals.data(), &old_entries, sizeof(old_entries));
        MapSpriteTitle replacement;
        replacement.bank_rec.bytes[0x20u] ^= 0x80u;
        SpriteTableReload reload{old_entries, sprites.globals.data(), replacement.entries.data()};
        struct ReloadHandler {
            void* handle = AddVectoredExceptionHandler(1u, &reload_sprite_table);
            ~ReloadHandler()
            {
                g_sprite_table_reload = nullptr;
                if (handle)
                    RemoveVectoredExceptionHandler(handle);
            }
        } handler;
        CHECK(handler.handle);
        g_sprite_table_reload = &reload;
        auto bank = spec;
        bank.name = "win_bank_reload";
        bank.shape = VISE_GAMEUI_MAP_SPRITE_FRAME_BANK;
        uint32_t bank_key = 0u;
        g_virtual_queries = 0u;
        CHECK(api->map_sprite_add(api->ctx, &bank, &bank_key) == VISE_OK);
        CHECK(reload.hits == 1u && g_virtual_queries == 0u);
        const auto* const copied = static_cast<const GameUiMapSpriteRecord*>(call_main(bank_key));
        CHECK(copied && sprite_record_preserves_geometry(*copied, replacement.bank_rec));
        const uint8_t* const entries = sprites.entries.data();
        std::memcpy(sprites.globals.data(), &entries, sizeof(entries));
    }

    CHECK(game_ui_map_sprites_stop());
    CHECK(game_ui_map_stop());
    CHECK(setter_hook.uninstall());
    CHECK(lookup_hook.uninstall());
    game_ui_map_sprite_lookup_original().store(nullptr, std::memory_order_release);
    game_ui_map_sprite_setter_original().store(nullptr, std::memory_order_release);
    CHECK(std::memcmp(lookup_target, lookup_prologue.data(), lookup_prologue.size()) == 0);
    CHECK(std::memcmp(setter_target, setter_prologue.data(), setter_prologue.size()) == 0);
    return true;
}
#endif

bool test_map_style_limits()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    const auto* api = make_game_ui_api(runtime);

    uint32_t key = 0u;
    auto style = map_style("limits");
    CHECK(api->map_style_add(api->ctx, &style, &key) == VISE_OK);
    const auto* const first = searched(title, key);
    const auto& slot = runtime.map_styles[key - map_style_first];
    uint32_t again = 1u;

    // A style whose colour changes every tick: each new look takes a record,
    // 256 at most. At the limit the current look stays and a look made before
    // is still had.
    style.flags = VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR;
    uint32_t looks = 1u;
    vise_status_t status = VISE_OK;
    const GameUiMapStyle::Record* last = first;
    for (uint32_t colour = 0u; colour < 1000u && status == VISE_OK; ++colour) {
        style.sprite_color = colour;
        status = api->map_style_add(api->ctx, &style, &again);
        if (status == VISE_OK) {
            ++looks;
            CHECK(api->map_style_remove(api->ctx, key) == VISE_OK);
            last = searched(title, key);
        }
    }
    CHECK(status == VISE_ERR_OUT_OF_MEMORY && again == 0u && looks == 256u);
    CHECK(slot.holds == 1u && searched(title, key) == last);
    style.sprite_color = 7u;
    CHECK(api->map_style_add(api->ctx, &style, &again) == VISE_OK && again == key);
    CHECK(searched(title, key) != last && searched(title, key) != nullptr);
    auto same_look = map_style("same look");
    CHECK(api->map_style_add(api->ctx, &same_look, &again) == VISE_OK);
    CHECK(searched(title, again) == first);
    return true;
}

// ---------------------------------------------------------------------------
// Pause-map filter rows and nested groups tests.
// ---------------------------------------------------------------------------

bool test_map_row_list_state()
{
    MapRowListState state{};
    const auto focus_row = [](uint32_t idx) -> std::array<uint32_t, 6> {
        return {kMapRowItemFocused, idx, kMapRowEventList, 0u, 0u, 0u};
    };
    const auto focus_marker = [](uint32_t idx) -> std::array<uint32_t, 6> {
        return {kMapRowItemFocused, idx, kMapRowEventMarkers, 0u, 0u, 0u};
    };
    const auto btn = [](uint32_t button) -> std::array<uint32_t, 6> {
        return {kMapRowItemSelected, 1u, button, 0u, 0u, 0u};
    };

    CHECK(state.hear(focus_row(0u)) == MapRowHeard::Title);
    CHECK(!state.due().has_value());
    state.delivered();
    auto d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Add);
    state.added(std::make_pair(9u, 2u));

    CHECK(state.hear(focus_row(9u)) == MapRowHeard::Ours);
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Focus && d->category == 0u);
    state.showing(2u, 1u); // 2 markers + 1 group at entry 2

    CHECK(state.hear(btn(kMapRowEventRight)) == MapRowHeard::Title);
    state.delivered();
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && !d->open.has_value() &&
          d->entry == 0u && d->shows.kind == MapRowShowsKind::Category);

    CHECK(state.hear(focus_marker(2u)) == MapRowHeard::Marker);
    CHECK(state.hear(focus_marker(1u)) == MapRowHeard::Marker);
    d = state.due();
    CHECK(d.has_value() && d->entry == 1u && d->shows.kind == MapRowShowsKind::Category);

    CHECK(state.hear(focus_marker(2u)) == MapRowHeard::Marker);
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && !d->open.has_value() &&
          d->entry == 2u && d->shows.kind == MapRowShowsKind::Group && d->shows.group == 0u);

    CHECK(state.hear(btn(kMapRowEventRight)) == MapRowHeard::Group);
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && d->open == std::optional<std::size_t>(0u) &&
          d->entry == 1u && d->shows.kind == MapRowShowsKind::Group && d->shows.group == 0u);

    CHECK(state.hear(btn(kMapRowEventRight)) == MapRowHeard::Group);
    CHECK(!state.due().has_value());

    state.not_opened(0u);
    CHECK(state.hear(btn(kMapRowEventRight)) == MapRowHeard::Group);
    d = state.due();
    CHECK(d.has_value() && d->open == std::optional<std::size_t>(0u));

    CHECK(state.hear(btn(kMapRowEventLeft)) == MapRowHeard::Group);
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && !d->open.has_value() &&
          d->entry == 2u && d->shows.kind == MapRowShowsKind::Group && d->shows.group == 0u);

    CHECK(state.refilled());
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && d->entry == 2u);

    CHECK(state.hear(btn(kMapRowEventBack)) == MapRowHeard::Title);
    state.delivered();
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Keep && d->entry == 0u && d->moved);

    CHECK(state.hear(focus_row(3u)) == MapRowHeard::Title);
    CHECK(!state.due().has_value());
    state.delivered();
    d = state.due();
    CHECK(d.has_value() && d->kind == MapRowDueKind::Restore && d->restore_index == 3u);
    CHECK(state.due() == d);
    state.restored(3u);
    CHECK(!state.has_due());
    CHECK(!state.refilled());
    return true;
}

class FakeMapRowHeap final : public MapRowHeap {
public:
    struct Obj {
        uint64_t addr = 0u;
        uint32_t kind = 0u;
        uint64_t klass = 0u;
        uint64_t total_bytes = 0u;
    };

    std::map<uint64_t, uint64_t> words;
    std::vector<Obj> objects;
    std::map<uint32_t, uint64_t> handles;
    uint64_t next_addr = 0x200000u;
    int allocs_left = -1;
    uint64_t fail_write = 0u;
    uint64_t fail_notify = 0u;
    std::vector<uint64_t> field_notifies;
    std::vector<uint64_t> append_notifies;
    std::vector<std::tuple<uint64_t, uint32_t, uint32_t>> rebuilds;
    std::vector<std::tuple<uint64_t, uint32_t, uint32_t, uint32_t>> binds;

    void add_object(uint64_t addr, uint32_t kind, uint64_t klass, uint64_t field_bytes)
    {
        objects.push_back({addr, kind, klass, kMapVmFields + field_bytes});
        words[addr] = klass;
    }

    bool read_u64(uint64_t address, uint64_t& out) const noexcept override
    {
        const auto it = words.find(address);
        if (it == words.end())
            return false;
        out = it->second;
        return true;
    }

    bool read_u32(uint64_t address, uint32_t& out) const noexcept override
    {
        const uint64_t aligned = address & ~7ull;
        const uint64_t shift = (address & 7ull) * 8u;
        const auto it = words.find(aligned);
        if (it == words.end())
            return false;
        out = static_cast<uint32_t>((it->second >> shift) & 0xFFFFFFFFull);
        return true;
    }

    bool object_info(uint64_t object, uint32_t& out_kind, uint64_t& out_class,
                     uint64_t& out_total_bytes) const noexcept override
    {
        for (const auto& o : objects) {
            if (o.addr == object) {
                out_kind = o.kind;
                out_class = o.klass;
                out_total_bytes = o.total_bytes;
                return true;
            }
        }
        return false;
    }

    bool make_object(uint64_t klass, uint64_t& out_object) noexcept override
    {
        if (allocs_left == 0)
            return false;
        if (allocs_left > 0)
            --allocs_left;
        for (const auto& o : objects) {
            if (o.klass == klass) {
                const uint64_t addr = next_addr;
                next_addr += 0x100u;
                objects.push_back({addr, o.kind, klass, o.total_bytes});
                words[addr] = klass;
                out_object = addr;
                return true;
            }
        }
        return false;
    }

    bool make_array(uint64_t element_class, uint32_t length, uint64_t& out_array) noexcept override
    {
        if (allocs_left == 0)
            return false;
        if (allocs_left > 0)
            --allocs_left;
        const uint64_t addr = next_addr;
        next_addr += 0x200u + 8u * static_cast<uint64_t>(length);
        objects.push_back({addr, kMapVmArrayType, 0x100500u, 0x20u + 8u * length});
        words[addr] = 0x100500u;
        words[addr + kMapVmArrayLength] = (static_cast<uint64_t>(length) << 32u) | length;
        words[addr + kMapVmArrayRefTagOffset] = kMapVmArrayRefTag;
        words[addr + kMapVmArrayClass] = element_class;
        for (uint32_t i = 0u; i < length; ++i)
            words[addr + kMapVmArrayElements + 8u * i] = 0u;
        out_array = addr;
        return true;
    }

    bool copy_fields(uint64_t from, uint64_t to, uint64_t total_bytes) noexcept override
    {
        const uint64_t count = (total_bytes - kMapVmFields + 7u) / 8u;
        for (uint64_t i = 0u; i < count; ++i) {
            const auto it = words.find(from + kMapVmFields + 8u * i);
            if (it != words.end())
                words[to + kMapVmFields + 8u * i] = it->second;
        }
        return true;
    }

    bool write_ref(uint64_t place, uint64_t value) noexcept override
    {
        words[place] = value;
        if (place == fail_write) {
            fail_write = 0u;
            return false;
        }
        return true;
    }

    bool write_u32(uint64_t place, uint32_t value) noexcept override
    {
        if (place == fail_write) {
            fail_write = 0u;
            return false;
        }
        const uint64_t aligned = place & ~7ull;
        const uint64_t shift = (place & 7ull) * 8u;
        const uint64_t cur = words[aligned];
        words[aligned] = (cur & ~(0xFFFFFFFFull << shift)) | (static_cast<uint64_t>(value) << shift);
        return true;
    }

    bool set_element(uint64_t array, uint32_t index, uint64_t value) noexcept override
    {
        words[array + kMapVmArrayElements + 8u * index] = value;
        return true;
    }

    bool notify_field(uint64_t field) noexcept override
    {
        if (field == fail_notify) {
            fail_notify = 0u;
            if (recovery) {
                recovery->words.swap(words);
                recovery->objects.swap(objects);
            }
            return false;
        }
        field_notifies.push_back(field);
        return true;
    }

    FakeMapRowHeap* recovery = nullptr;

    bool notify_appended(uint64_t field) noexcept override
    {
        if (recovery && !append_notifies.empty()) {
            // After a fault only the independent adapter can access the live list.
            recovery->words.swap(words);
            recovery->objects.swap(objects);
            return false;
        }
        append_notifies.push_back(field);
        return true;
    }

    bool rebuild_items(uint64_t items, uint32_t count, uint32_t focus) noexcept override
    {
        rebuilds.emplace_back(items, count, focus);
        (void)write_u32(items + kMapItemsFocus, focus);
        // Simulate binding realized descriptors matching what is in the bound list.
        uint64_t rows_ptr = 0u;
        (void)read_u64(items + kMapItemsRows, rows_ptr);
        (void)write_u32(items + kMapItemsRowCount, count);
        if (rows_ptr != 0u && count > 0u) {
            uint64_t list = 0u;
            uint64_t storage = 0u;
            if (read_u64(strip_addr_ + kMapStripSource, list) &&
                read_u64(list + kMapVmListStorage, storage)) {
                for (uint32_t i = 0u; i < count; ++i) {
                    uint64_t entry = 0u;
                    uint32_t tmpl = 0u;
                    if (read_u64(storage + kMapVmArrayElements + 8u * i, entry) &&
                        read_u32(entry + kMapEntryWord, tmpl)) {
                        (void)bind_row(items, i, i, tmpl);
                    }
                }
            }
        }
        return true;
    }

    bool bind_row(uint64_t items, uint32_t index, uint32_t relative,
                  uint32_t template_hash) noexcept override
    {
        binds.emplace_back(items, index, relative, template_hash);
        uint64_t rows_ptr = 0u;
        if (!read_u64(items + kMapItemsRows, rows_ptr) || rows_ptr == 0u)
            return false;
        const uint64_t desc = rows_ptr + kMapItemRowBytes * relative;
        words[desc + kMapItemRowPath] = 0x9999u;
        (void)write_u32(desc + kMapItemRowTemplate, template_hash);
        return true;
    }

    uint64_t resolve_handle(uint32_t handle) const noexcept override
    {
        const auto it = handles.find(handle);
        return it == handles.end() ? 0u : it->second;
    }

    uint64_t strip_addr_ = 0u;
};

bool test_map_row_heap_ops()
{
    constexpr uint64_t source_at = 0x10000u;
    constexpr uint64_t list_at = 0x11000u;
    constexpr uint64_t storage_at = 0x12000u;
    constexpr uint64_t strip_at = 0x13000u;
    constexpr uint64_t items_at = 0x14000u;
    constexpr uint64_t bound_at = 0x15000u;
    constexpr uint64_t title_entries_at = 0x16000u;
    constexpr uint64_t descriptors_at = 0x17000u;
    constexpr uint64_t delegate_at = 0x18000u;
    constexpr uint64_t wrapper_cls = 0x100100u;
    constexpr uint64_t row_cls = 0x100200u;
    constexpr uint64_t entry_cls = 0x100300u;
    constexpr uint64_t group_cls = 0x100400u;
    constexpr uint64_t heading_cls = 0x100600u;

    auto make_fixture = [&]() {
        FakeMapRowHeap h;
        h.strip_addr_ = strip_at;
        h.add_object(source_at, kMapRowSourceType, 0x100010u, 0x48u);
        h.words[source_at + kMapSourceRows] = list_at;
        h.words[source_at + kMapSourceStrip] = strip_at;
        (void)h.write_u32(source_at + kMapSourceHeading, 0x1458B7E2u);

        h.add_object(list_at, kMapRowListType, 0x100020u, 0x18u);
        h.words[list_at + kMapVmListStorage] = storage_at;
        h.words[list_at + kMapVmListCount] = (9ull << 32u) | 9ull;
        h.add_object(storage_at, kMapVmArrayType, 0x100500u, 0x20u + 8u * 16u);
        h.words[storage_at + kMapVmArrayLength] = (16ull << 32u) | 16ull;
        h.words[storage_at + kMapVmArrayRefTagOffset] = kMapVmArrayRefTag;
        h.words[storage_at + kMapVmArrayClass] = wrapper_cls;
        for (uint32_t i = 0u; i < 9u; ++i) {
            const uint64_t w = 0x30000u + 0x100u * i;
            const uint64_t r = 0x30080u + 0x100u * i;
            h.add_object(w, kMapRowWrapperType, wrapper_cls, 0x10u);
            h.words[w + kMapVmFields] = r;
            h.add_object(r, kMapRowItemType, row_cls, 0x20u);
            h.words[r + kMapVmFields] = static_cast<uint64_t>(i) << 32u;
            h.words[r + kMapFilterRowPicture] = 0xAAA0u + i;
            h.words[r + kMapFilterRowLabel] = (1ull << 32u) | (0x11110000u + i);
            h.words[storage_at + kMapVmArrayElements + 8u * i] = w;
        }
        for (uint32_t i = 9u; i < 16u; ++i)
            h.words[storage_at + kMapVmArrayElements + 8u * i] = 0u;

        // Strip + items + bound list + class prototypes for make_object.
        h.add_object(strip_at, kMapStripType, 0x100030u, 0x20u);
        h.words[strip_at + kMapStripItems] = items_at;
        h.words[strip_at + kMapStripSource] = bound_at;
        h.add_object(items_at, kMapStripItemsType, 0x100040u, 0x150u);
        (void)h.write_u32(items_at + kMapItemsFocus, 0u);
        (void)h.write_u32(items_at + kMapItemsRowCount, 1u);
        h.words[items_at + kMapItemsRows] = descriptors_at;
        (void)h.write_u32(items_at + kMapItemsDelegate, 0x80000012u);
        h.handles[0x80000012u] = delegate_at;

        h.add_object(bound_at, kMapStripBoundType, 0x100050u, 0x18u);
        h.words[bound_at + kMapVmListStorage] = title_entries_at;
        h.words[bound_at + kMapVmListCount] = (1ull << 32u) | 1ull;
        h.add_object(title_entries_at, kMapVmArrayType, 0x100500u, 0x20u + 8u * 4u);
        h.words[title_entries_at + kMapVmArrayLength] = (4ull << 32u) | 4ull;
        h.words[title_entries_at + kMapVmArrayRefTagOffset] = kMapVmArrayRefTag;
        h.words[title_entries_at + kMapVmArrayClass] = entry_cls;
        h.add_object(0x50000u, kMapEntryType, entry_cls, kMapEntryBytes);
        h.add_object(0x50100u, kMapGroupType, group_cls, kMapGroupBytes);
        h.add_object(0x50200u, kMapSubHeadingType, heading_cls, kMapSubHeadingBytes);
        h.words[title_entries_at + kMapVmArrayElements] = 0x50000u;
        return h;
    };

    // Filter row append + row_key + rollback on allocation failure + partial notify failure.
    {
        auto h = make_fixture();
        h.allocs_left = 3; // fails on 2nd row object after staging 2nd wrapper
        const std::vector<MapFilterRowSpec> specs = {{0x4C415300u, 0x11223344ull},
                                                     {0x4C415301u, 0u}};
        const auto fail_res = map_filter_rows_add(h, h, [&]() { return source_at + kMapSourceRows; }, specs);
        CHECK(!fail_res.ok && fail_res.added == 0u);
        CHECK(h.append_notifies.empty());
        uint64_t slot9 = 1u;
        uint64_t slot10 = 1u;
        CHECK(h.read_u64(storage_at + kMapVmArrayElements + 8u * 9u, slot9) && slot9 == 0u);
        CHECK(h.read_u64(storage_at + kMapVmArrayElements + 8u * 10u, slot10) && slot10 == 0u);
    }
    {
        auto h = make_fixture();
        FakeMapRowHeap recovery;
        h.recovery = &recovery;
        const std::vector<MapFilterRowSpec> specs = {{0x4C415300u, 0x11223344ull},
                                                     {0x4C415301u, 0u}};
        const auto part_res = map_filter_rows_add(
            h, recovery, [&]() { return source_at + kMapSourceRows; }, specs);
        CHECK(!part_res.ok && part_res.titles == 9u && part_res.added == 1u);
        uint32_t vis_count = 0u;
        CHECK(recovery.read_u32(list_at + kMapVmListCount, vis_count) && vis_count == 10u);
        uint64_t slot9 = 0u;
        uint64_t slot10 = 1u;
        CHECK(recovery.read_u64(storage_at + kMapVmArrayElements + 8u * 9u, slot9) && slot9 != 0u);
        CHECK(recovery.read_u64(storage_at + kMapVmArrayElements + 8u * 10u, slot10) && slot10 == 0u);
    }
    {
        auto h = make_fixture();
        const std::vector<MapFilterRowSpec> specs = {{0x4C415300u, 0x11223344ull},
                                                     {0x4C415301u, 0u}};
        const auto res = map_filter_rows_add(h, h, [&]() { return source_at + kMapSourceRows; }, specs);
        CHECK(res.ok && res.titles == 9u && res.added == 2u);
        CHECK(h.append_notifies.size() == 2u);
        uint32_t key = 0u;
        CHECK(map_filter_row_key(h, source_at, 8u, key) && key == 0x11110008u);
        CHECK(map_filter_row_key(h, source_at, 9u, key) && key == 0x4C415300u);
        CHECK(!map_filter_row_key(h, source_at, 11u, key));
    }

    // Strip show (markers + group), lay (including wraparound), give_back.
    {
        auto h = make_fixture();
        std::optional<MapStripShown> shown;
        const MapStripRow rows[3] = {
            {MapStripRowKind::Marker, 0x00010203u},
            {MapStripRowKind::Marker, 0x00040506u},
            {MapStripRowKind::Group, 0x4C415310u},
        };
        MapStripRequest req{};
        req.classes = {entry_cls, group_cls, heading_cls};
        req.category = 0x4D524F57u;
        req.heading = 0x4C415300u;
        req.rows = rows;
        req.row_count = 3u;
        req.focus = 0u;
        h.fail_write = bound_at + kMapVmListStorage;
        CHECK(!map_marker_strip_show(h, h, [&]() { return source_at; }, shown, req).ok);
        CHECK(h.words.at(bound_at + kMapVmListStorage) == title_entries_at);

        auto fault = make_fixture();
        FakeMapRowHeap recovery;
        fault.recovery = &recovery;
        fault.fail_notify = source_at + kMapSourceHeading;
        recovery.fail_notify = source_at + kMapSourceHeading;
        CHECK(!map_marker_strip_show(fault, recovery, [&]() { return source_at; }, shown, req).ok);
        CHECK(recovery.words.at(bound_at + kMapVmListStorage) == title_entries_at);
        CHECK(map_marker_strip_give_back(recovery, source_at, shown).back == MapStripBack::PutBack);

        h.fail_write = bound_at + kMapVmListCount;
        CHECK(!map_marker_strip_show(h, h, [&]() { return source_at; }, shown, req).ok);
        CHECK(h.words.at(bound_at + kMapVmListStorage) == title_entries_at);

        const auto show_res = map_marker_strip_show(h, h, [&]() { return source_at; }, shown, req);
        CHECK(show_res.ok && show_res.changed && shown.has_value());

        auto group = req;
        const MapStripRow heading{MapStripRowKind::Heading, rows[2].value};
        group.rows = &heading;
        group.row_count = 1u;
        h.allocs_left = 1;
        CHECK(!map_marker_strip_show(h, h, [&]() { return source_at; }, shown, group).ok);

        // Second show with same rows and focus_moved=false is a no-op.
        const auto noop_res = map_marker_strip_show(h, h, [&]() { return source_at; }, shown, req);
        CHECK(noop_res.ok && !noop_res.changed);

        // Simulate script delegate clobbering slots [2, 0] (wraparound 2..1) with stock entry.
        uint64_t our_storage = 0u;
        CHECK(h.read_u64(bound_at + kMapVmListStorage, our_storage));
        h.words[our_storage + kMapVmArrayElements + 8u * 2u] = 0x50000u;
        h.words[our_storage + kMapVmArrayElements + 8u * 0u] = 0x50000u;
        (void)h.write_u32(items_at + kMapItemsRowCount, 2u);
        const auto lay_res = map_marker_strip_lay(h, source_at, delegate_at, 2u, 1u);
        CHECK(lay_res.ok && lay_res.laid);
        uint64_t restored2 = 0u;
        uint64_t backup2 = 0u;
        CHECK(h.read_u64(our_storage + kMapVmArrayElements + 8u * 2u, restored2));
        CHECK(h.read_u64(our_storage + kMapVmArrayElements + 8u * 6u, backup2));
        CHECK(restored2 == backup2);
        uint64_t restored0 = 0u;
        uint64_t backup0 = 0u;
        CHECK(h.read_u64(our_storage + kMapVmArrayElements, restored0));
        CHECK(h.read_u64(our_storage + kMapVmArrayElements + 8u * 4u, backup0));
        CHECK(restored0 == backup0);

        h.allocs_left = -1;
        CHECK(map_marker_strip_show(h, h, [&]() { return source_at; }, shown, group).ok);
        h.fail_notify = source_at + kMapSourceHeading;
        h.field_notifies.clear();
        CHECK(!map_marker_strip_give_back(h, source_at, shown).ok);
        const auto back_res = map_marker_strip_give_back(h, source_at, shown);
        CHECK(back_res.ok && back_res.back == MapStripBack::PutBack && !shown.has_value());
        CHECK(h.field_notifies == std::vector<uint64_t>{source_at + kMapSourceHeading});
        uint64_t cur_storage = 0u;
        uint32_t cur_heading = 0u;
        CHECK(h.read_u64(bound_at + kMapVmListStorage, cur_storage) && cur_storage == title_entries_at);
        CHECK(h.read_u32(source_at + kMapSourceHeading, cur_heading) && cur_heading == 0x1458B7E2u);
        CHECK(map_marker_strip_filled_by(h, source_at, delegate_at));

        CHECK(map_marker_strip_show(h, h, [&]() { return source_at; }, shown, req).ok);
        h.words[bound_at + kMapVmListStorage] = title_entries_at;
        h.fail_notify = source_at + kMapSourceHeading;
        CHECK(!map_marker_strip_give_back(h, source_at, shown).ok);
        h.fail_write = source_at + kMapSourceHeading;
        h.field_notifies.clear();
        (void)map_marker_strip_give_back(h, source_at, shown);
        CHECK(h.field_notifies == std::vector<uint64_t>{source_at + kMapSourceHeading});
    }

    // Row picture fit (full-colour + glyph) and colour filter.
    {
        const uint8_t src[16] = {
            210u, 45u, 50u, 255u,  3u, 5u, 7u, 127u,
            20u,  40u, 60u, 0u,    10u, 20u, 30u, 255u,
        };
        std::vector<uint8_t> fitted_img;
        CHECK(map_row_fit_picture(src, 2u, 2u, false, fitted_img));
        CHECK(fitted_img.size() == 128u * 128u * 4u);
        CHECK(fitted_img[(25u * 128u + 26u) * 4u + 3u] == 0u);
        CHECK(fitted_img[(26u * 128u + 26u) * 4u + 3u] == 255u);
        CHECK(fitted_img[(26u * 128u + 26u) * 4u + 0u] == 210u);

        std::vector<uint8_t> fitted_glyph;
        CHECK(map_row_fit_picture(src, 2u, 2u, true, fitted_glyph));
        CHECK(fitted_glyph[(26u * 128u + 26u) * 4u + 0u] == 255u);
        CHECK(fitted_glyph[(26u * 128u + 26u) * 4u + 1u] == 255u);
        CHECK(fitted_glyph[(26u * 128u + 26u) * 4u + 2u] == 255u);
        CHECK(fitted_glyph[(26u * 128u + 26u) * 4u + 3u] == 255u);
        CHECK(fitted_glyph[0u] == 255u && fitted_glyph[3u] == 0u);

        const uint64_t kept[1] = {0x123456789ABCDEF0ull};
        CHECK(map_row_filter_colour(true, kept[0], kept, 1u, 0x801E1E1Eu) == 0x80FFFFFFu);
        CHECK(map_row_filter_colour(true, 0x999u, kept, 1u, 0x801E1E1Eu) == 0x801E1E1Eu);
        CHECK(map_row_filter_colour(false, kept[0], kept, 1u, 0x801E1E1Eu) == 0x801E1E1Eu);
    }
    return true;
}

static uint32_t g_fake_cat_setter_arg = 0u;
static void fake_cat_setter(void* blip, uint32_t hash)
{
    g_fake_cat_setter_arg = hash;
    if (blip && hash == 0xA7BCE98Fu) {
        std::memcpy(static_cast<uint8_t*>(blip) + 0x110u, &hash, sizeof(hash));
    }
}

static uint32_t g_fake_cat_test_arg = 0u;
static uint8_t fake_cat_test(const void*, uint32_t hash)
{
    g_fake_cat_test_arg = hash;
    return hash == 0xA7BCE98Fu ? 1u : 0u;
}

static uint32_t g_fake_first_filter_calls = 0u;
static uint32_t g_fake_second_filter_calls = 0u;
static void fake_first_filter() { ++g_fake_first_filter_calls; }
static void fake_second_filter() { ++g_fake_second_filter_calls; }
static void fake_ctx_lock(void*) {}
static void fake_colour_resolve(const void*, uint32_t* out) { *out = 0xFF1E1E1Eu; }
static uint8_t fake_row_search_fallback(const void*, uint16_t, uint32_t, uint32_t, const void**)
{
    return 0u;
}
static const void* fake_record_search_fallback(const void*, uint16_t, uint32_t) { return nullptr; }
static uint32_t g_fake_push_fallback = 0u;
static void fake_push_fallback(const uint32_t* key) { g_fake_push_fallback = key ? *key : 0u; }

bool test_map_row_registry_and_styles()
{
    reset_fake();
    MapTitle title;
    GameUiRuntime runtime{};
    configure_map(runtime, title);
    runtime.phone_symbols_ok = true;
    runtime.phone_item_source_symbols_ok = true;
    runtime.phone_ready.store(true, std::memory_order_release);
    runtime.text_ready.store(true, std::memory_order_release);
    runtime.map_rows_symbols_ok = true;
    runtime.map_row_colours_symbols_ok = true;

    int fake_cat_vtable = 0;
    int fake_img_vtable = 0;
    uint32_t stack_room = 8u;
    uint32_t stack_count = 1u;
    uint32_t stack_keys_buf[8] = {0x1458B7E2u};
    uint32_t* stack_keys_ptr = stack_keys_buf;
    uint32_t pair_new = 0u;
    uint32_t pair_old = 0u;
    int pair_lock = 0;
    runtime.game.map_category_vtable = &fake_cat_vtable;
    runtime.game.map_image_element_vtable = &fake_img_vtable;
    runtime.game.map_ctx_stack_room = &stack_room;
    runtime.game.map_ctx_stack_count = &stack_count;
    runtime.game.map_ctx_stack_keys = &stack_keys_ptr;
    runtime.game.map_ctx_pair_lock = &pair_lock;
    runtime.game.map_ctx_pair_new = &pair_new;
    runtime.game.map_ctx_pair_old = &pair_old;
    runtime.game.map_ctx_lock_enter = &fake_ctx_lock;
    runtime.game.map_ctx_lock_leave = &fake_ctx_lock;
    runtime.game.map_first_filter = &fake_first_filter;
    runtime.game.map_second_filter = &fake_second_filter;
    g_fake_first_filter_calls = 0u;
    g_fake_second_filter_calls = 0u;
    g_fake_push_fallback = 0u;

    auto& tr = game_ui_map_row_trampolines();
    tr.cat_setter.store(reinterpret_cast<void*>(&fake_cat_setter));
    tr.cat_test_0.store(reinterpret_cast<void*>(&fake_cat_test));
    tr.cat_test_1.store(reinterpret_cast<void*>(&fake_cat_test));
    tr.first_search_0.store(reinterpret_cast<void*>(&fake_row_search_fallback));
    tr.second_search.store(reinterpret_cast<void*>(&fake_row_search_fallback));
    tr.record_search.store(reinterpret_cast<void*>(&fake_record_search_fallback));
    tr.push.store(reinterpret_cast<void*>(&fake_push_fallback));
    tr.row_colour.store(reinterpret_cast<void*>(&fake_colour_resolve));

    runtime.map_rows_peek_only = true;
    game_ui_set_map_rows_ready(runtime, true, true);
    const auto* api = make_game_ui_api(runtime);
    CHECK(std::strstr(runtime.status_text.data(), "map_rows=ready") != nullptr);

#if defined(_WIN32) && defined(_M_X64)
    {
        hook_test::IatOverride api_calls;
        CHECK(api_calls.install("SetThreadStackGuarantee", &count_stack_guarantee,
                                g_real_stack_guarantee));
        g_stack_guarantee_calls = 0u;
        const uint32_t stock = 0x1458B7E2u;
        uint32_t colour = 0u;
        game_ui_map_cat_shown_0(nullptr, stock);
        game_ui_map_row_push(&stock);
        game_ui_map_row_colour(nullptr, &colour);
        game_ui_map_row_event_deliver(nullptr, nullptr);
        game_ui_map_row_invoke(nullptr);
        CHECK(g_fake_push_fallback == stock);
        CHECK(g_stack_guarantee_calls == 0u);
    }
#endif

    uint32_t top_id = 0u;
    vise_gameui_map_row_v1 row{};
    row.size = sizeof(row);
    row.name = "spots";
    row.label = "Spots";
    CHECK(api->map_row_add(api->ctx, &row, &top_id) == VISE_OK);
    CHECK(top_id == 0x4D524F57u);

    uint32_t child_id = 0u;
    vise_gameui_map_row_v1 child{};
    child.size = sizeof(child);
    child.name = "shapes";
    child.label = "Shapes";
    child.parent = top_id;
    CHECK(api->map_row_add(api->ctx, &child, &child_id) == VISE_OK);
    CHECK(child_id == top_id + 1u);

    // Deeper nesting (child of child) and picture on child are refused.
    uint32_t bad_id = 0u;
    vise_gameui_map_row_v1 deep = child;
    deep.name = "deeper";
    deep.parent = child_id;
    CHECK(api->map_row_add(api->ctx, &deep, &bad_id) == VISE_ERR_NOT_FOUND);
    vise_gameui_map_row_v1 child_img = child;
    const uint8_t px[4] = {255u, 0u, 0u, 255u};
    child_img.rgba = px;
    child_img.width = 1u;
    child_img.height = 1u;
    CHECK(api->map_row_add(api->ctx, &child_img, &bad_id) == VISE_ERR_INVALID_ARG);

    // 7 top-level row cap: add 6 more, then 8th fails with OUT_OF_MEMORY.
    uint32_t extra_ids[6]{};
    for (int i = 0; i < 6; ++i) {
        std::string n = "top_" + std::to_string(i);
        vise_gameui_map_row_v1 r{};
        r.size = sizeof(r);
        r.name = n.c_str();
        r.label = n.c_str();
        CHECK(api->map_row_add(api->ctx, &r, &extra_ids[i]) == VISE_OK);
    }
    vise_gameui_map_row_v1 eighth{};
    eighth.size = sizeof(eighth);
    eighth.name = "eighth";
    eighth.label = "Eighth";
    CHECK(api->map_row_add(api->ctx, &eighth, &bad_id) == VISE_ERR_OUT_OF_MEMORY);
    for (uint32_t id : extra_ids)
        CHECK(api->map_row_remove(api->ctx, id) == VISE_OK);

    // Without an explicit style parent, only the child and its parent row match.
    uint32_t child_style_id = 0u;
    auto cs = map_style("child_pin");
    cs.flags = VISE_GAMEUI_MAP_STYLE_CATEGORY;
    cs.category = child_id;
    CHECK(api->map_style_add(api->ctx, &cs, &child_style_id) == VISE_OK);
    const auto* rec = searched(title, child_style_id);
    CHECK(rec != nullptr && rec->count == 2u);

    // Category setter translates our hash to STAND_IN for original, then writes ours to +0x110.
    alignas(8) uint8_t fake_blip[0x150]{};
    game_ui_map_cat_set(fake_blip, child_id);
    uint32_t stored_cat = 0u;
    std::memcpy(&stored_cat, fake_blip + 0x110u, sizeof(stored_cat));
    CHECK(g_fake_cat_setter_arg == 0xA7BCE98Fu && stored_cat == child_id);
    CHECK(game_ui_map_cat_shown_0(nullptr, child_id) == 1u && g_fake_cat_test_arg == 0xA7BCE98Fu);

    const void* node_ptr = nullptr;
    CHECK(game_ui_map_row_search_shown_0(nullptr, 0u, 0u, top_id, &node_ptr) == 1u);
    const auto* shown_node = static_cast<const GameUiMapFilterNode*>(node_ptr);
    CHECK(shown_node->row == top_id && shown_node->node_count == 2u &&
          shown_node->nodes[0].filter == 0x1C2B877Du && shown_node->nodes[1].filter == top_id);
    const void* top_set = game_ui_map_row_record_search(nullptr, 0u, top_id);
    const void* child_set = game_ui_map_row_record_search(nullptr, 0u, child_id);
    CHECK(top_set != nullptr && child_set != nullptr);

    CHECK(game_ui_map_style_shown(child_set, child_style_id) == 1u);
    CHECK(game_ui_map_style_shown(top_set, child_style_id) == 1u);
    g_set_asked.clear();
    CHECK(game_ui_map_style_shown(top_set, map_safehouse) == 0u);
    CHECK(g_set_asked.empty());
    const std::vector<uint32_t> safehouses{map_safehouse};
    CHECK(game_ui_map_style_shown(&safehouses, child_style_id) == 0u);

    game_ui_map_row_push(&top_id);
    CHECK(stack_count == 1u && stack_keys_buf[0] == top_id && pair_new == top_id &&
          pair_old == 0x1458B7E2u && g_fake_first_filter_calls == 1u &&
          g_fake_second_filter_calls == 1u);
    const uint32_t stock_key = 0x1458B7E2u;
    game_ui_map_row_push(&stock_key);
    CHECK(g_fake_push_fallback == stock_key);

    // Row colour hook keeps full colours for full-colour row picture keys.
    alignas(8) uint8_t img_elem[0x180]{};
    const void* vtbl = &fake_img_vtable;
    std::memcpy(img_elem, &vtbl, sizeof(vtbl));
    runtime.picture_ready = true;
    runtime.picture_override = true;
    const uint64_t store_vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &store_vtable, sizeof(store_vtable));
    auto pictured = row;
    pictured.width = pictured.height = 1u;
    pictured.rgba = px;
    CHECK(api->map_row_add(api->ctx, &pictured, &top_id) == VISE_OK);
    const uint64_t kept_key = runtime.map_rows[0].picture_key;
    runtime.map_rows_opening_holds.push_back({top_id, 0u, kept_key, false});
    CHECK(api->map_row_add(api->ctx, &row, &top_id) == VISE_OK);
    std::memcpy(img_elem + 0x178u, &kept_key, sizeof(kept_key));
    uint32_t col = 0u;
    game_ui_map_row_colour(img_elem, &col);
    CHECK(col == 0xFFFFFFFFu);
    CHECK(api->map_row_remove(api->ctx, top_id) == VISE_OK);
    CHECK(api->map_row_remove(api->ctx, top_id) == VISE_OK);

    CHECK(api->map_row_remove(api->ctx, top_id) == VISE_ERR_INVALID_ARG);

    // Moving a group to another parent updates live filter membership immediately.
    uint32_t top2_id = 0u;
    vise_gameui_map_row_v1 row2{};
    row2.size = sizeof(row2);
    row2.name = "second_top";
    row2.label = "Second";
    CHECK(api->map_row_add(api->ctx, &row2, &top2_id) == VISE_OK);
    const void* top2_set = game_ui_map_row_record_search(nullptr, 0u, top2_id);
    CHECK(top2_set != nullptr);
    CHECK(game_ui_map_style_shown(top2_set, child_style_id) == 0u);
    vise_gameui_map_row_v1 moved_child = child;
    moved_child.parent = top2_id;
    uint32_t moved_id = 0u;
    CHECK(api->map_row_add(api->ctx, &moved_child, &moved_id) == VISE_OK && moved_id == child_id);
    CHECK(game_ui_map_style_shown(top_set, child_style_id) == 0u);
    CHECK(game_ui_map_style_shown(top2_set, child_style_id) == 1u);
    CHECK(api->map_row_remove(api->ctx, child_id) == VISE_OK); // drop extra hold from move

    CHECK(api->map_style_remove(api->ctx, child_style_id) == VISE_OK);
    CHECK(api->map_row_remove(api->ctx, child_id) == VISE_OK);
    CHECK(api->map_row_remove(api->ctx, top2_id) == VISE_OK);
    CHECK(api->map_row_remove(api->ctx, top_id) == VISE_OK);
    CHECK(!game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(0)));
    runtime.game.slot_holders = [](void*, uint32_t) -> uint32_t { return 2u; };
    game_ui_game_thread_tick(runtime);
    CHECK(runtime.texture_set_release_done.load() != runtime.texture_set_release_asked.load());
    game_ui_map_row_colour(img_elem, &col);
    CHECK(col == 0xFF1E1E1Eu);
    runtime.game.slot_holders = &fake_slot_holders;
    game_ui_map_rows_tick();
    CHECK(g_fake.remove_calls == 1);
    CHECK(runtime.texture_set_release_done.load() == runtime.texture_set_release_asked.load());

    runtime.pictures[0].key = kept_key;
    runtime.pending_map_row_picture_releases.push_back(kept_key);
    runtime.picture_ready = false;
    (void)game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(0));
    game_ui_game_thread_tick(runtime);
    CHECK(!game_ui_release_on_game_thread(runtime, std::chrono::milliseconds(0)));

    uint32_t source_class[7]{};
    source_class[6] = kMapRowSourceType;
    uint64_t source[kMapSourceRows / sizeof(uint64_t) + 1u]{reinterpret_cast<uint64_t>(source_class)};
    runtime.map_rows_source = reinterpret_cast<uint64_t>(source);
    auto& state = runtime.map_rows_list_state;
    state.added(std::make_pair(9u, 1u));
    state.hear({kMapRowItemFocused, 9u, kMapRowEventList});
    state.hear({kMapRowItemFocused, 3u, kMapRowEventList});
    state.delivered();
    runtime.map_rows_due_pending = true;
    game_ui_map_rows_tick();
    CHECK(state.has_due());
    runtime.map_rows_source = 0u;

    runtime.map_rows_shown.emplace();
    CHECK(!game_ui_restore_map_strip(runtime, std::chrono::milliseconds(0)));
    game_ui_map_rows_tick();
    CHECK(game_ui_map_rows_stop());
    CHECK(runtime.map_rows_shown.has_value());
    CHECK(game_ui_map_stop());

    // Retained custom filter set token stays safe across both stops and never hits fake lookup.
    g_set_asked.clear();
    CHECK(game_ui_map_style_shown(top_set, map_safehouse) == 0u);
    CHECK(game_ui_map_style_shown(top_set, child_style_id) == 0u);
    CHECK(g_set_asked.empty());
    std::array<uint8_t, 0x18> token_prefix{};
    std::memcpy(token_prefix.data(), top_set, token_prefix.size());
    for (const uint8_t b : token_prefix)
        CHECK(b == 0u);
    return true;
}

} // namespace

int main()
{
    if (!test_tip_notice() || !test_card_notice() || !test_banner_and_big() ||
        !test_choice_and_stubs() || !test_raw_types() || !test_choice_answers() ||
        !test_notice_table_reuses_oldest() ||
        !test_group_prompts() || !test_picture_key() || !test_picture_gate() || !test_picture_rgba() ||
        !test_picture_table_holds_64() ||
#ifdef _WIN32
        !test_picture_insertion() || !test_atlas_one_build_per_session() ||
        !test_atlas_waits_when_the_overlay_cannot_keep_it() ||
        !test_atlas_failure_is_sticky() || !test_atlas_draws_on_a_worker() ||
        !test_atlas_says_what_the_game_refused() ||
        !test_atlas_waits_for_room_and_the_store() ||
        !test_atlas_takes_its_picture_back_after_a_restart() ||
        !test_atlas_uses_the_font_read_at_start_up() ||
        !test_atlas_reads_the_font_again_while_its_archive_is_open() ||
        !test_atlas_lets_a_closed_archive_go() ||
        !test_atlas_reads_the_font_by_its_place() ||
        !test_atlas_reads_a_listed_archive_by_its_place() ||
        !test_archive_full_name() ||
        !test_atlas_names_start_up_archives_when_the_font_is_missing() ||
#endif
#if (defined(_WIN32) && defined(_M_X64)) || (defined(__linux__) && defined(__x86_64__))
        !test_lmb_symbol_verification() ||
#endif
        !test_texture_set_hold() || !test_texture_set_limit_and_shutdown() ||
        !test_texture_sets_go_back_on_the_game_thread() || !test_ui_pictures_live() ||
        !test_text_hook() || !test_text_hook_bounds() || !test_text_key_lifecycle() || !test_text_set_lifecycle() ||
        !test_label_pool_full() || !test_bridge_pool_full() || !test_label_skips_title_text() ||
#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
        !test_text_key_title_fault() ||
#endif
        !test_page() ||
        !test_radio() || !test_phone_validation() || !test_phone_contacts_unverified() ||
        !test_phone_contacts_bridge() || !test_phone_contacts_callable() ||
        !test_phone_contacts_item_source_sync() ||
        !test_phone_wallpaper() || !test_phone_call_screen() ||
        !test_phone_call_screen_gc_guard_and_validation() ||
        !test_phone_app_grid(0x28u) || !test_phone_app_grid(0x30u) || !test_phone_app_clone() || !test_phone_app_multipage() ||
        !test_phone_stored_messages() ||
        !test_phone_label_watch_show_rows() || !test_text_override() ||
        !test_phone_select_watch() || !test_thread_gate() ||
        !test_prompt() ||
        !test_prompt_action_and_picture_source() || !test_prompt_without_natives() || !test_notice_refusal_frees() ||
        !test_pause_settings_validation() || !test_settings_value_change_and_section_count() ||
        !test_pause_parser_detour() || !test_pause_parser_other_arrays() ||
        !test_pause_parser_grid_look_alike() ||
        !test_pause_visibility_predicate() || !test_pause_accept_with_screen_table() ||
        !test_pause_luau_router_gate() ||
        !test_pause_stock_icons() || !test_pause_identity_and_snapshot() ||
        !test_pause_empty_snapshot() ||
        !test_mission_flag_get() ||
        !test_null_ctx_and_out_param_zeroing() ||
        !test_notice_seconds_and_text_bounds() || !test_notice_cancel_preserves_prompts_on_failure() ||
        !test_thread_gate_all_surfaces() || !test_group_capacity_no_prompt_leak() ||
        !test_text_hook_fixed_double_buffer_and_no_slot_leaks() ||
        !test_page_body_control_chars_and_newlines() ||
        !test_radio_hardening_null_storage_rollback_and_disabled() ||
        !test_picture_empty_scripts_dir_rejected() ||
        !test_picture_package_asset_root() ||
        !test_phone_screen_rect_and_open_state() ||
        !test_phone_lifecycle_and_overlay_interop() ||
        !test_phone_grid_fill_close_publishes_overlay_clear() ||
        !test_teardown_clears_active_runtime_and_null_image_base() ||
        !test_pause_plugin_callbacks() ||
        !test_map_style_validation() ||
        !test_map_style_registry() || !test_map_style_search() || !test_map_style_record() ||
        !test_map_style_record_lifetime() || !test_map_style_set_test() ||
#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
        !test_map_style_fault() || !test_map_style_set_test_fault() ||
#endif
        !test_map_style_stop_and_restart() || !test_map_sprites_and_sizing() ||
#if (defined(_WIN32) && defined(_MSC_VER)) || defined(__linux__)
        !test_map_sprite_faults_and_picture_disable() ||
#endif
#if defined(_WIN32) && defined(_M_X64)
        !test_map_sprite_jump_hooks_real_alignment() ||
#endif
        !test_map_style_limits() ||
        !test_map_row_list_state() || !test_map_row_heap_ops() ||
        !test_map_row_registry_and_styles()) {
        return 1;
    }
    std::printf("game_ui tests passed\n");
    return 0;
}
