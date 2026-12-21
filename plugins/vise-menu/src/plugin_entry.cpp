#include "menu_ui.hpp"
#include "menu_settings.hpp"
#include "menu_overlay.hpp"
#include "plugin_menu_registry.hpp"
#include "trainer.hpp"

#include <vise.hpp>

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

void notify_core_menu_open(bool open) noexcept {
#ifdef _WIN32
    using SetMenuOpenFn = void(VISE_CALL*)(int32_t);
    static SetMenuOpenFn fn = []() noexcept -> SetMenuOpenFn {
        HMODULE core_mod = GetModuleHandleW(L"vise_core.dll");
        if (!core_mod) {
            return nullptr;
        }
        return reinterpret_cast<SetMenuOpenFn>(
            GetProcAddress(core_mod, "vise_core_set_menu_open"));
    }();
    if (fn != nullptr) {
        fn(open ? 1 : 0);
    }
#else
    (void)open;
#endif
}

struct PluginRuntime {
    const vise_host_api_v1* host = nullptr;
    vise_handle_t tick_handle{};
    vise_handle_t open_event{};
    bool overlay_started = false;

    vise_menu::Trainer trainer;
    vise_menu::MenuUi ui;

    // Cross-thread bridge: script thread queues toasts/settings; overlay thread drains
    // them inside the hud_provider callback right before MenuUi::render().
    std::mutex ui_bridge_mutex;
    std::deque<std::string> pending_toasts;
    std::optional<vise_menu::MenuSettings> pending_settings;

    // Row key bindings (overlay thread only).
    vise_menu::RowBindingPoller row_binding_poller;
    vise_menu::RowKeyBindingSet row_bindings_cache;
    std::uint64_t row_bindings_seen_rev = 0u;

    vise_menu::MenuOverlay overlay;
};

#ifdef _WIN32
bool async_key_down(int vk) noexcept {
    return vk > 0 && vk < 256 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// Ctrl+K capture while the menu is open. Runs on the overlay thread.
void handle_row_key_capture(PluginRuntime& rt) {
    if (!rt.ui.is_open()) {
        (void)rt.ui.poll_row_binding_keys([](int) { return false; });
        return;
    }
    if (!rt.trainer.is_game_foreground()) {
        return;
    }
    const vise_menu::KeyCaptureResult cap = rt.ui.poll_row_binding_keys(&async_key_down);
    switch (cap.event) {
        case vise_menu::KeyCaptureEvent::Bound:
            (void)rt.trainer.bind_row_key(cap.row_id, cap.label, cap.chord);
            break;
        case vise_menu::KeyCaptureEvent::Cleared:
            rt.ui.push_toast(rt.trainer.clear_row_key_binding(cap.row_id)
                                 ? "Key binding removed: " + vise_menu::tr(cap.label)
                                 : "No key is bound to " + vise_menu::tr(cap.label));
            break;
        case vise_menu::KeyCaptureEvent::Cancelled:
            rt.ui.push_toast("Key binding cancelled");
            break;
        case vise_menu::KeyCaptureEvent::None:
        default:
            break;
    }
}

// Fires bound rows: one run per press, only while the menu and every prompt are
// closed, the game window has focus and the script thread is live. Rows run on
// this thread through MenuUi, exactly as a menu press would (their callbacks
// queue native work for the script tick).
void fire_row_key_bindings(PluginRuntime& rt, const vise_menu::HudState& hud) {
    const std::uint64_t rev = rt.trainer.row_key_bindings_revision();
    if (rev != rt.row_bindings_seen_rev) {
        rt.row_bindings_cache = rt.trainer.row_key_bindings();
        rt.row_bindings_seen_rev = rev;
    }
    vise_menu::RowBindingFireContext ctx{};
    ctx.enabled = rt.row_bindings_cache.enabled;
    ctx.menu_open = rt.ui.is_open();
    ctx.text_prompt_open = rt.ui.is_filter_active();
    ctx.natives_ready = hud.natives_ready && hud.script_tick_status == vise_menu::ScriptTickStatus::Live;
    ctx.in_vehicle = hud.in_vehicle;
    ctx.foreground = ctx.enabled && !rt.row_bindings_cache.items.empty() && rt.trainer.is_game_foreground();
    const vise_menu::RowBindingPollResult res =
        rt.row_binding_poller.poll(rt.row_bindings_cache.items, ctx, &async_key_down);
    for (const std::size_t i : res.fired) {
        const vise_menu::RowKeyBinding& b = rt.row_bindings_cache.items[i];
        const vise_menu::RowRunOutcome out = rt.ui.run_row_by_id(b.row_id);
        switch (out.status) {
            case vise_menu::RowRunOutcome::Status::Ran:
                if (out.kind == vise_menu::RowKind::Toggle) {
                    rt.ui.push_toast(vise_menu::tr(out.label) + ": " + vise_menu::tr(out.toggle_state ? "ON" : "OFF"));
                } else if (!out.choice_label.empty()) {
                    rt.ui.push_toast(vise_menu::tr(out.label) + ": " + vise_menu::tr(out.choice_label));
                } else {
                    rt.ui.push_toast(vise_menu::tr(out.label));
                }
                break;
            case vise_menu::RowRunOutcome::Status::NotFound:
            case vise_menu::RowRunOutcome::Status::NotBindable:
                rt.ui.push_toast("Key binding unavailable: " +
                                 vise_menu::tr(b.label.empty() ? b.row_id : b.label));
                break;
            case vise_menu::RowRunOutcome::Status::NoBuilder:
            default:
                break;
        }
    }
    for (const std::size_t i : res.wrong_state) {
        const vise_menu::RowKeyBinding& b = rt.row_bindings_cache.items[i];
        rt.ui.push_toast(vise_menu::tr(b.label.empty() ? b.row_id : b.label) + ": " +
                         vise_menu::tr(vise_menu::bind_condition_label(b.condition)));
    }
}
#endif

std::unique_ptr<PluginRuntime> g_runtime;

void VISE_CALL on_open_request(void* user, vise_str_view_t, vise_str_view_t) {
    auto& rt = *static_cast<PluginRuntime*>(user);
    if (rt.trainer.is_game_foreground()) {
        rt.ui.request_open();
    }
}

void VISE_CALL on_script_tick(void* user, double dt_seconds) {
    auto* rt = static_cast<PluginRuntime*>(user);
    if (rt == nullptr) {
        return;
    }
    try {
        rt->trainer.on_script_tick(dt_seconds);
    } catch (...) {
    }
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    try {
        vise::Host api(host);
        const auto checked = api.check();
        if (checked != VISE_OK) {
            return checked;
        }

        const auto filled = vise::fill_info(info, "vise-menu", "1.0.0", "VISE");
        if (filled != VISE_OK) {
            return filled;
        }

        if (g_runtime != nullptr) {
            return VISE_ERR_ALREADY_REGISTERED;
        }

        auto rt = std::make_unique<PluginRuntime>();
        rt->host = host;
        rt->trainer.attach_host(host);

        const auto initial_settings = rt->trainer.load_settings();
        rt->ui.set_settings(initial_settings);
        rt->ui.set_page_builder([raw = rt.get()](const std::string& menu_id) {
            return raw->trainer.build_page(menu_id);
        });

        rt->ui.set_action_observer([raw = rt.get()] {
            raw->trainer.warn_if_waiting_for_script();
        });

        rt->trainer.set_toast_sink([raw = rt.get()](std::string msg) {
            std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
            if (raw->pending_toasts.size() >= 8u) {
                raw->pending_toasts.pop_front();
            }
            raw->pending_toasts.push_back(std::move(msg));
        });

        rt->trainer.set_settings_sink([raw = rt.get()](const vise_menu::MenuSettings& s) {
            std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
            raw->pending_settings = s;
        });

        const auto tick_status = api.register_tick(&on_script_tick, rt.get(), &rt->tick_handle);
        if (tick_status != VISE_OK) {
            rt->trainer.set_toast_sink({});
            rt->trainer.set_settings_sink({});
            rt->trainer.detach_host();
            return tick_status;
        }

        // Only start the overlay when live game natives are available.
        // Offline hosts (such as vise_menu_offline_smoke) suppress the overlay cleanly.
        if (api.has_natives()) {
            auto hud_provider = [raw = rt.get()]() -> vise_menu::HudState {
                std::deque<std::string> toasts;
                std::optional<vise_menu::MenuSettings> new_settings;
                {
                    std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
                    toasts.swap(raw->pending_toasts);
                    new_settings.swap(raw->pending_settings);
                }
                if (new_settings.has_value()) {
                    raw->ui.set_settings(*new_settings);
                }
                for (auto& t : toasts) {
                    raw->ui.push_toast(std::move(t));
                }
#ifdef _WIN32
                handle_row_key_capture(*raw);
#endif
                raw->trainer.set_menu_input_state(raw->ui.is_open(), raw->ui.is_filter_active());
                raw->trainer.set_hover_preview_selection(raw->ui.hover_preview_selection());
                if (raw->ui.is_open()) {
                    raw->trainer.set_open_menu_page(raw->ui.current_menu_id());
                } else {
                    raw->trainer.set_open_menu_page({});
                }
                raw->trainer.set_active_gamepad_info(
                    raw->ui.active_gamepad_kind(),
                    raw->ui.active_gamepad_backend(),
                    raw->ui.active_gamepad_name());
                vise_menu::global_plugin_menu_registry().set_menu_open(raw->ui.is_open());
                notify_core_menu_open(raw->ui.is_open());
                vise_menu::HudState hud = raw->trainer.hud_snapshot();
#ifdef _WIN32
                fire_row_key_bindings(*raw, hud);
#endif
                return hud;
            };

            auto on_quick_waypoint = [raw = rt.get()]() {
                raw->trainer.trigger_quick_waypoint();
            };

            // When the overlay worker ends for any reason (stop() or its window closed
            // from outside), nothing reports the menu as open any more.
            auto on_overlay_exit = [raw = rt.get()]() {
                raw->trainer.set_menu_input_state(false, false);
                raw->trainer.set_hover_preview_selection({});
                raw->trainer.set_open_menu_page({});
                vise_menu::global_plugin_menu_registry().set_menu_open(false);
                notify_core_menu_open(false);
            };

            rt->overlay_started = rt->overlay.start(&rt->ui, std::move(hud_provider), std::move(on_quick_waypoint),
                                                    std::move(on_overlay_exit), host);
            if (rt->overlay_started) {
                (void)api.subscribe_event("vise.menu.open", &on_open_request, rt.get(), &rt->open_event);
                std::string reason_suffix;
                if (const char* reason = rt->overlay.backend_reason(); reason != nullptr && reason[0] != '\0') {
                    reason_suffix = std::string(" [") + reason + "]";
                }
                api.log(VISE_LOG_INFO, std::string("vise-menu loaded (live ") + rt->overlay.backend() +
                                            (rt->overlay.is_running() ? " overlay active" : " overlay starting") +
                                            reason_suffix + "; press " +
                                            std::string(vise_menu::menu_toggle_key_label(rt->ui.settings().toggle_vk)) + ")");
            } else {
                api.log(VISE_LOG_WARN, "vise-menu loaded (live natives active, overlay failed to start)");
            }
        } else {
            api.log(VISE_LOG_INFO, "vise-menu loaded (offline mode; overlay suppressed)");
        }

        g_runtime = std::move(rt);
        return VISE_OK;
    } catch (...) {
        return VISE_ERR_INTERNAL;
    }
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    try {
        if (!g_runtime) {
            return;
        }

        auto rt = std::move(g_runtime);

        // Stop the overlay unconditionally so no render callback accesses MenuUi or Trainer during teardown.
        rt->overlay.stop();
        rt->overlay_started = false;
        vise_menu::global_plugin_menu_registry().set_menu_open(false);
        notify_core_menu_open(false);
        vise_menu::global_plugin_menu_registry().clear();

        const vise_host_api_v1* active_host = host ? host : rt->host;
        if (active_host != nullptr) {
            vise::Host api(active_host);
            if (vise_handle_valid(rt->open_event)) {
                (void)api.unsubscribe_event(rt->open_event);
            }
            if (vise_handle_valid(rt->tick_handle)) {
                api.unregister_tick(rt->tick_handle);
                rt->tick_handle = {};
            }
        } else {
            rt->tick_handle = {};
        }

        rt->trainer.set_toast_sink({});
        rt->trainer.set_settings_sink({});
        rt->trainer.shutdown_restore();
        rt->trainer.detach_host();

        if (active_host != nullptr) {
            vise::Host(active_host).log(VISE_LOG_INFO, "vise-menu unloaded cleanly");
        }
    } catch (...) {
    }
}

extern "C" {

VISE_PLUGIN_EXPORT bool VISE_CALL vise_menu_dx12_install_pending() noexcept {
    return g_runtime && g_runtime->overlay.dx12_install_pending();
}

VISE_PLUGIN_EXPORT const vise_menu_ext_v1* VISE_CALL vise_menu_get_ext_v1(void) {
    return vise_menu::global_plugin_menu_ext_v1();
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_submenu(
    const char* page_id,
    const char* title,
    const char* description,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_submenu(
        page_id, title, description, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_unregister_submenu(
    vise_menu_ext_handle_t handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_unregister_submenu(handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_action(
    const char* page_id,
    const char* label,
    const char* description,
    vise_menu_action_fn fn,
    void* user,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_action(
        page_id, label, description, fn, user, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_toggle(
    const char* page_id,
    const char* label,
    const char* description,
    int32_t initial_value,
    vise_menu_toggle_fn fn,
    void* user,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_toggle(
        page_id, label, description, initial_value, fn, user, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_unregister_item(
    vise_menu_ext_handle_t handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_unregister_item(handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_set_toggle_state(
    vise_menu_ext_handle_t handle,
    int32_t enabled) {
    return vise_menu::plugin_menu_abi_trampolines::ext_set_toggle_state(handle, enabled);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_dev_state(
    char* out_json,
    size_t out_cap,
    size_t* out_len) {
    if (out_len == nullptr) {
        return VISE_ERR_INVALID_ARG;
    }
    if (!g_runtime) {
        *out_len = 0u;
        return VISE_ERR_UNAVAILABLE;
    }
    try {
        g_runtime->trainer.note_dev_state_requested();
        const std::string json = g_runtime->trainer.dev_state_json();
        *out_len = json.size();
        if (out_json == nullptr || out_cap < json.size() + 1u) {
            return VISE_ERR_OUT_OF_MEMORY;
        }
        std::memcpy(out_json, json.data(), json.size());
        out_json[json.size()] = '\0';
        return VISE_OK;
    } catch (...) {
        *out_len = 0u;
        return VISE_ERR_INTERNAL;
    }
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_dev_action(
    const char* kind,
    const char* key) {
    if (kind == nullptr || kind[0] == '\0') {
        return VISE_ERR_INVALID_ARG;
    }
    if (!g_runtime) {
        return VISE_ERR_UNAVAILABLE;
    }
    try {
        const auto res = g_runtime->ui.enqueue_dev_action(
            std::string_view(kind),
            key ? std::string_view(key) : std::string_view{});
        if (res == vise::menu::DevActionEnqueueResult::Accepted)
            return VISE_OK;
        if (res == vise::menu::DevActionEnqueueResult::DroppedFull)
            return VISE_ERR_OUT_OF_MEMORY;
        return VISE_ERR_INVALID_ARG;
    } catch (...) {
        return VISE_ERR_INTERNAL;
    }
}

} // extern "C"
