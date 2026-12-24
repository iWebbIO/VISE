# C ABI

[Back to the UI docs index](README.md)

## C ABI

`core/include/vise/game_ui.hpp`:

```c
typedef struct vise_gameui_api_v1 {
    uint32_t size;       /* sizeof(vise_gameui_api_v1) */
    uint32_t version;    /* VISE_GAMEUI_API_VERSION (1) */
    uint32_t available;  /* 1 when at least one surface verified */
    uint32_t reserved;
    void* ctx;

    vise_status_t (*status)(void* ctx, const char** out_text);

    vise_status_t (*notice_show)(void* ctx, int32_t kind, const char* title,
                                 const char* body, uint64_t picture_key,
                                 float seconds, const char* const* answers,
                                 uint32_t answer_count, uint32_t* out_id);
    vise_status_t (*notice_cancel)(void* ctx, uint32_t id);

    vise_status_t (*hud_show)(void* ctx, int32_t type, const char* title,
                              const char* body, uint64_t picture_key,
                              float seconds, const char* const* answers,
                              uint32_t answer_count, uint32_t* out_id);
    vise_status_t (*hud_poll)(void* ctx, uint32_t id, int32_t* out_answer);

    vise_status_t (*prompt_show)(void* ctx, const char* desc, uint32_t* out_id);
    vise_status_t (*prompt_pressed)(void* ctx, uint32_t id, int32_t* out_pressed);
    vise_status_t (*prompt_hide)(void* ctx, uint32_t id);

    vise_status_t (*group_show)(void* ctx, const char* heading,
                                const char* const* choices, uint32_t choice_count,
                                uint32_t* out_id);
    vise_status_t (*group_poll)(void* ctx, uint32_t id, int32_t* out_choice);
    vise_status_t (*group_close)(void* ctx, uint32_t id);

    vise_status_t (*picture_load)(void* ctx, const char* path, const char* name,
                                  uint64_t* out_key);
    vise_status_t (*picture_release)(void* ctx, uint64_t key);

    vise_status_t (*page_show)(void* ctx, const char* heading, const char* body,
                               const char* const* buttons, uint32_t button_count,
                               uint32_t priority, uint32_t background,
                               uint64_t* out_handle);
    vise_status_t (*page_close)(void* ctx, uint64_t handle);
    vise_status_t (*page_update)(void* ctx, uint64_t handle, const char* heading,
                                 const char* body);
    vise_status_t (*page_poll)(void* ctx, uint64_t handle, int32_t* out_slot);

    /* ... through page_update_buttons */

    vise_status_t (*text_key)(void* ctx, const char* text, uint32_t* out_hash);
    vise_status_t (*text_key_release)(void* ctx, uint32_t hash);

    /* ... through phone_call_state */

    vise_status_t (*map_style_add)(void* ctx, const vise_gameui_map_style_v1* style,
                                   uint32_t* out_style);
    vise_status_t (*map_style_remove)(void* ctx, uint32_t style);
    vise_status_t (*map_sprite_add)(void* ctx, const vise_gameui_map_sprite_v1* sprite,
                                    uint32_t* out_sprite);
    vise_status_t (*map_sprite_remove)(void* ctx, uint32_t sprite);
    vise_status_t (*map_row_add)(void* ctx, const vise_gameui_map_row_v1* row,
                                 uint32_t* out_id);
    vise_status_t (*map_row_remove)(void* ctx, uint32_t id);

    /* ... through picture_rgba */

    vise_status_t (*map_sprite_swap)(void* ctx, uint32_t stock, uint32_t sprite);

    vise_status_t (*text_set)(void* ctx, uint32_t hash, const char* text);
    vise_status_t (*text_clear)(void* ctx, uint32_t hash);

    vise_status_t (*phone_screen_state)(void* ctx, vise_gameui_phone_state_v1* out_state);
    vise_status_t (*phone_overlay_set)(void* ctx, uint32_t token, int32_t active,
                                       const char* label);

    /* ... phone_contact_callable_add through phone_contact_callable_choose */

    vise_status_t (*text_override)(void* ctx, uint32_t hash, const char* text);
    vise_status_t (*phone_select_watch)(void* ctx, uint32_t hash, int32_t on);
    vise_status_t (*phone_select_poll)(void* ctx, uint32_t hash, uint32_t* out_count);
} vise_gameui_api_v1;
```

The map style calls and `vise_gameui_map_style_v1` are described in [Map blip styles](map.md).

### Native plugins

`vise-luau.asi` receives this table from the core. A native plugin takes a copy from
`vise_core.dll` (`core/include/vise/core_runtime.h`):

```c
typedef int (VISE_CALL *get_gameui_fn)(void* out_api, uint32_t api_size);
vise_gameui_api_v1 ui = {0};
get_gameui_fn get = (get_gameui_fn)GetProcAddress(GetModuleHandleW(L"vise_core.dll"),
                                                  "vise_core_get_gameui_api");
if (get && get(&ui, sizeof ui) && ui.available &&
    ui.size >= offsetof(vise_gameui_api_v1, prompt_show) + sizeof ui.prompt_show) {
    /* ui.prompt_show(ui.ctx, "Talk", &id) ... */
}
```

It answers 1 once the core has published the table for the matched build, 0 before that. The
copy's `size` is the number of bytes written. Each call keeps the thread rule documented for it:
most want the game thread, so call them from a script fiber.

Nothing tracks per plugin what a native caller adds. Release it (prompts, rows, pictures, apps)
from your script fiber once you no longer need it. Do not leave that to `vise_plugin_shutdown`: it
runs on VISE's worker thread, where the game-thread calls (`picture_release`, `pause_row_remove`
and the other removals) answer `VISE_ERR_UNAVAILABLE`. Whatever is still held when a plugin
unloads stays in the game until it exits, and a reloaded plugin that adds it again holds a second
copy.

Every function takes `ctx` first. `size` and `version` are checked before use. Text is
NUL-terminated UTF-8, at most 255 bytes, no control characters.

The struct only grows at its end. The newest entries, after `picture_bind`, are `game_atlas`
(the UI kit's atlas of the game's own font and button icons) and `texture_set_request` /
`texture_set_release` (the game's own texture sets and single UI pictures);
[pictures.md](pictures.md) describes them.
`mission_flag_get` follows `phone_app_poll` and reads the flag `MISC::SET_MISSION_FLAG` sets.
`phone_app_add_clone` and `phone_app_lock` follow it. `save_data_get` and `save_data_set` expose
script data in story saves. The phone label API adds `phone_label_watch`, `phone_label_show` and
`phone_label_rows`. See [phone.md](phone.md). `page_update_buttons` replaces page buttons in place.

`text_key` and `text_key_release` follow `page_update_buttons`.
After `phone_call_state`, the table contains `map_style_add`, `map_style_remove`,
`map_sprite_add`, `map_sprite_remove`, `map_row_add` and `map_row_remove`, in that order, and
`map_sprite_swap` follows `picture_rgba` (see [Swapping a title sprite](map.md#swapping-a-title-sprite)).
`text_set` and `text_clear` follow `map_sprite_swap`.
`phone_screen_state` and `phone_overlay_set` follow `text_clear`.
The `phone_contact_callable_*` entries follow `phone_overlay_set`;
`text_override`, `phone_select_watch` and `phone_select_poll` follow `picture_source` (after the `prompt_show_for`, `prompt_shown` and `picture_key` entries).
`phone_app_dot(ctx, id, on)` follows `save_data_reset`. Pass the registered tile ID
and 1 to show its notification dot or 0 to clear it.
`pause_close(ctx)` follows `phone_app_dot`. It enqueues the title's
close-UI-apps command onto the UI thread without synthesizing input and is safe
to call from any thread while the Pause Menu is open. It returns `VISE_OK` when
the close request was accepted, `VISE_ERR_INVALID_ARG` when `ctx` is null,
`VISE_ERR_UNAVAILABLE` when the Pause Menu is not open or the UI app manager is
not active, `VISE_ERR_NOT_SUPPORTED` when the close symbol could not be
verified on this build (or was disabled after a fault), and
`VISE_ERR_INTERNAL` if the call faults (disabling `pause_close` until game
restart).
Check that
`size >= offsetof(field) + sizeof(field)` and the function pointer is non-null
before calling any of them. The Luau plugin binds older tables and returns
`not_supported` when an entry is missing.

`text_key` returns a key for nonempty text on the game thread. Equal text shares
a key. Each successful call takes a reference, and `text_key_release` drops
one. The key stops resolving once all references are released. Its text stays
in the slot for the session because a title thread may still be reading it.
The 1024 slots are separate from the bridge's page, row and station text.
Before using a slot for the first time, VISE asks the title whether its hash
already resolves and skips the slot if it does. When no slots remain,
`text_key` returns `VISE_ERR_OUT_OF_MEMORY` for new text. If the title's check
faults, text keys stay off until the game restarts and `text_key` returns
`VISE_ERR_INTERNAL`.

`text_set` serves text under a hash the caller chooses, for words that change
while they are shown (a radio station's song, a timer). The first set of a hash
asks the title whether it already resolves, so it runs on the game thread and
answers `VISE_ERR_UNAVAILABLE` elsewhere; it then keeps one slot for the
session. Later sets work on any thread: each slot has two buffers, so the
words before stay intact until the set after for a title thread still reading
them. `VISE_ERR_INVALID_ARG` answers hash `0`, a hash the title has a text
under and VISE's own hashes, so no stock text is replaced. At most 512 hashes
get a slot per session, then `text_set` returns `VISE_ERR_OUT_OF_MEMORY` for
new hashes while claimed ones keep working. `text_clear` stops serving a hash
(`VISE_ERR_NOT_FOUND` if it is not served); a later `text_set` serves it
again from the same slot. A core restart stops serving every set text.

`text_override` is `text_set` for a hash the title has a text under too: the
caller's words are served in place of the title's until `text_clear`, which puts
the title's words back. It shares `text_set`'s slots and limits and still
refuses hash `0` and VISE's own hashes. A screen reads its words when it
builds, so set them before the screen opens.

`phone_select_watch(ctx, hash, on)` takes the phone's Select (accept) events
whose parameter is `hash` from the phone's script, on the phone channel
`0xC44A10D7`: the event's type is cleared in the script's copy before the script
reads it, so a stock row that sends that parameter does nothing in the game,
and each press is counted. A stock Settings row sends the joaat of its row
name (`WALLPAPER` is `0xE4985CC2`). Watches are held: each `on` needs one
`off` (`VISE_ERR_NOT_FOUND` when not held); at most 16 hashes
(`VISE_ERR_OUT_OF_MEMORY`). `phone_select_poll(ctx, hash, out_count)` gives
the presses since the last poll and resets them (`VISE_ERR_NOT_FOUND` when the
hash is not watched). Both return `VISE_ERR_NOT_SUPPORTED` when the phone's
event reader was not found. A watch is game-wide, so hold one only while a
screen of yours is up.

`phone_screen_state` and `phone_overlay_set` coordinate phone home lifecycle
and native/Luau overlay occupancy and are safe from both the game's script
thread and the render/UI thread. Caller sets `out_state->size = sizeof(vise_gameui_phone_state_v1)`;
an undersized struct or null pointer returns `VISE_ERR_INVALID_ARG`.
`phone_screen_state` fills a consistent snapshot with `home_active`,
`home_fill_active`, `native_overlay_busy`, `focused_app_id`, `focused_app_kind`
(`VISE_GAMEUI_PHONE_FOCUS_NONE`, `_VISE_APP`, `_NATIVE_OVERLAY`, or `_STOCK_APP`),
`focused_tile_id`, `focused_slot`, monotonic `home_fill_generation`,
`home_clear_generation` and `home_change_generation` counters, `overlay_token`,
and `overlay_label`. `phone_overlay_set` lets a native DLL or Luau phone app
claim (`active != 0`, non-zero `token`, optional UTF-8 `label` of 0..63 bytes
with no control characters) or release (`active == 0`) overlay ownership over
the phone home screen. Claiming while the phone home is closed returns
`VISE_ERR_UNAVAILABLE`. Releasing with a non-zero `token` that does not match
the active overlay returns `VISE_ERR_NOT_FOUND`; `token == 0` clears any active
overlay, and releasing while already idle returns `VISE_OK`. Any active overlay
is automatically cleared (and `home_change_generation` incremented) on phone
unregister/close, fresh home registration, home-grid clear/fill, and core
restart, so a crashed or non-cooperative native overlay cannot deadlock folder
or shell mods. After a launch from the phone home, an idle release under the id
of the app that launch opened lets the home's pages turn again: an app that
shows no screen of its own says it is done this way.

`map_style_add` makes a blip style of the caller's on the game thread and returns its hash in
`out_style`; pass the hash as a blip's style. `size` is `sizeof(vise_gameui_map_style_v1)`.
`name` is NUL-terminated UTF-8, at most 255 bytes, no control characters; the same name gets the
same hash back. `parent_style` is a style of the title's, and `0` means `BLIP_STYLE_SAFEHOUSE`;
a parent the title does not have returns `VISE_ERR_NOT_FOUND`, and a style of ours returns
`VISE_ERR_INVALID_ARG`. `sprite` is a stock or custom sprite hash, and `0` keeps the parent's. With
`VISE_GAMEUI_MAP_STYLE_SPRITE_COLOR` or `VISE_GAMEUI_MAP_STYLE_FRAME_COLOR` set, `sprite_color`
or `frame_color` (`0xRRGGBB`) replaces the parent's colour for the sprite or the plate behind
it; when `sprite` is a custom sprite and `_SPRITE_COLOR` is not set, glyph colour defaults to
white (`0xFFFFFF`). `VISE_GAMEUI_MAP_STYLE_SCALE` (`0x4u`) reads the icon multiplier
`scale` at byte 32. It accepts `0.5..2.0` and applies on the map and radar.
`VISE_GAMEUI_MAP_STYLE_CATEGORY` (`0x8u`) reads `category` at byte 36, in the former reserved
word. Pass an active row or group hash from `map_row_add`. With `parent_style == 0`, the blip
appears under its custom row instead of the stock Safehouses filter. Both flags can be set
together, including on a custom sprite. Either flag requires the full 40-byte style. Callers
passing only the original 32 bytes must leave both flags clear. A colour above `0xFFFFFF`,
an out-of-range scale or an unknown flag returns `VISE_ERR_INVALID_ARG`. A second add of
a name takes another hold and replaces the style's look. `map_style_remove` releases one hold,
and the style goes when the last is released.

`map_row_add` registers or updates a pause-map filter row (`parent == 0`, at most 7 active
top-level rows) or 1-level-deep nested group (`parent` = an active top-level row hash) on the game
thread and returns its hash in `out_id`. `size` is `sizeof(vise_gameui_map_row_v1)`. `name` and
`label` are non-empty NUL-terminated UTF-8 without control characters; the same `name` gets the
same hash back. Top-level rows may supply either `image_path` (a picture under `scripts/`) or
`rgba` + `width` + `height` (1..2048); set `VISE_GAMEUI_MAP_ROW_GLYPH` for a monochrome glyph
tinted by the title. Nested groups cannot set an image or glyph. Each add increments the row's
hold count; `map_row_remove` decrements it and rejects releasing the last hold of a top-level row
that still has active child groups. Up to 64 row names live per session.

Set `size` to `sizeof(vise_gameui_map_sprite_v1)`. Supply exactly one source for a new sprite.
`map_sprite_add` bakes an image file (`image_path` inside `scripts/`) or tight RGBA8888 buffer
(`rgba`, `width`, `height`) into a 128x128 TxdStore texture cut to a stock frame opening, bare
square, built-in shape (`circle`, `rounded`, `diamond`, `hexagon`, `shield`, `pin`) or custom
silhouette, and writes its hash (`0x4D535052 + slot`) to `out_sprite` (and optional 1-based version
to `out_revision`). Setting `VISE_GAMEUI_MAP_SPRITE_RESTORE` with `restore_revision` reactivates a
previous version for that name. A restore needs no image or mask and creates no textures. Each
successful add, including a restore, takes one hold. `map_sprite_remove` releases one hold.
The pool holds 64 names and 256 sprite versions per session. Each version has two records and one
texture. Pins with list support have a third record and a second texture.
See [Map blip styles](map.md).

A blip keeps its style's hash and records by address, so names and looks last until the game
exits, a core restart included: at most 64 names and 256 looks. Past either,
`map_style_add` returns `VISE_ERR_OUT_OF_MEMORY` and the style stays as it was. Without the
verified title code both calls return `VISE_ERR_NOT_SUPPORTED`, and `VISE_ERR_UNAVAILABLE`
when the hooks are not in. A style detour fault sets `map=disabled`. A sprite detour or picture
store fault sets `map_sprites=disabled`. Each fault lasts until the game restarts.

Notice kinds: `VISE_GAMEUI_NOTICE_TIP/TOAST/BANNER/BIG/CARD/CHOICE`. `picture_key` is an asset key
already present in the title's picture store (0 = none); only banner and card use it. `seconds <= 0`
takes the kind default (tip 7.5, toast 5, banner 4, big 4, card 5, choice 8); the maximum is 60.

`notice_show` and `hud_show` answer the title's message id. The record's ownership moves to the queue
when posted; a refused record is freed by the queue's own filter path, so the caller never frees it.
`answers` is used by type 7 only: each string becomes a prompt-manager prompt. `hud_poll` returns the
pressed answer as 1..4, or 0 while none is pressed; a type 7 notice with answers that runs out of
prompt support answers `NOT_SUPPORTED` before posting.

`notice_cancel` and `hud_poll` work on a table of up to 32 posted notices. The title ends a notice
by itself without reporting it, so a notice stays in the table until it is cancelled. When the
table is full, a new notice takes the place of the oldest one that holds no answer prompts, and
that one's id answers `NOT_FOUND` from then on. A choice that still waits for its answer holds
its prompts and never gives way, so later notices cannot take the answers off a choice that is
still up. It leaves the table when it is cancelled, or once its answer has been read and a newer
notice needs the place. If all 32 entries are choices waiting for an answer, a new notice is shown
but not put in the table: cancelling or polling it answers `NOT_FOUND`, and a new choice is shown
without answers. Cancel a choice that is no longer wanted. Cancelling a notice the title has
already ended is harmless: the title ignores a clear request for an id it no longer has.
