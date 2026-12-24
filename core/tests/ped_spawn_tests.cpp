#include <vise/ped_spawn.hpp>

#include <bit>
#include <cstdint>
#include <cstdio>

namespace {

int g_failures = 0;

void check(bool condition, const char* expr, int line)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

using Ctx = vise::core::PedSpawnCall;

int g_request_calls = 0;
uint64_t g_request_model = 0u;
int g_create_calls = 0;
uint64_t g_create_args[13]{};
uint64_t g_create_result = 0x1234u;

void fake_request_model(Ctx* ctx)
{
    ++g_request_calls;
    g_request_model = ctx->args[0];
    ctx->result[0] = 0u;
}

void fake_create_ped(Ctx* ctx)
{
    ++g_create_calls;
    for (int i = 0; i < 13; ++i)
        g_create_args[i] = ctx->args[i];
    ctx->result[0] = g_create_result;
}

void fault_handler(Ctx*)
{
    const volatile uintptr_t addr = 0x40u;
    *reinterpret_cast<volatile int*>(addr) = 1;
}

int g_pin_calls = 0;
uint64_t g_pinned_task = 0u;
void* g_pin_holder = nullptr;

void fake_pin_task(void* holder, void* task)
{
    ++g_pin_calls;
    g_pin_holder = holder;
    g_pinned_task = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(task));
}

void fault_pin_task(void*, void*)
{
    const volatile uintptr_t addr = 0x40u;
    *reinterpret_cast<volatile int*>(addr) = 1;
}

int g_variant_calls = 0;
uint64_t g_variant_args[32]{};
uint64_t g_variant_result = 0x28400000u;
uint32_t g_fake_token = 0x1234u;

vise_status_t fake_variant_native(void*, vise::core::NativeCallContext& ctx) noexcept
{
    ++g_variant_calls;
    for (uint32_t i = 0u; i < ctx.arg_count && i < 32u; ++i)
        g_variant_args[i] = ctx.args[i];
    ctx.set_return_u64(g_variant_result);
    return VISE_OK;
}

uint32_t fake_find_token() noexcept
{
    return g_fake_token;
}

bool thread_ready() noexcept
{
    return true;
}

bool thread_not_ready() noexcept
{
    return false;
}

void reset_fakes()
{
    g_request_calls = 0;
    g_request_model = 0u;
    g_create_calls = 0;
    for (auto& arg : g_create_args)
        arg = 0u;
    g_create_result = 0x1234u;
    g_pin_calls = 0;
    g_pinned_task = 0u;
    g_pin_holder = nullptr;
    g_variant_calls = 0;
    for (auto& arg : g_variant_args)
        arg = 0u;
    g_variant_result = 0x28400000u;
    g_fake_token = 0x1234u;
}

vise::core::NativeCallContext valid_call(uint64_t model, float x, float y, float z, float heading)
{
    vise::core::NativeCallContext ctx{};
    ctx.push_u64(model);
    const uint64_t lo = static_cast<uint64_t>(std::bit_cast<uint32_t>(x)) |
                        (static_cast<uint64_t>(std::bit_cast<uint32_t>(y)) << 32u);
    ctx.push_u64(lo);
    ctx.push_u64(static_cast<uint64_t>(std::bit_cast<uint32_t>(z)));
    ctx.push_f32(heading);
    return ctx;
}

void test_submits_both_natives_with_expected_cells()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(0xAABBCCDDu, 12.5f, -4.25f, 30.0f, 1.5f);
    const vise_status_t status = vise::core::ped_spawn_native(&native, ctx);

    CHECK(status == VISE_OK);
    CHECK(ctx.return_i32() == 1);
    CHECK(g_request_calls == 1);
    CHECK(g_request_model == 0xAABBCCDDu);
    CHECK(g_create_calls == 1);
    CHECK(g_create_args[0] == 0xAABBCCDDu);
    CHECK(g_create_args[3] == static_cast<uint64_t>(std::bit_cast<uint32_t>(1.5f)));
    CHECK(g_create_args[4] == 0u);
    CHECK(g_create_args[5] == 0u);
    CHECK(g_create_args[6] == 0u);
    CHECK(g_create_args[7] == 0u);
    CHECK(g_create_args[8] == 0u);
    CHECK(g_create_args[9] == 1u);
    CHECK(g_create_args[10] == 0u);
    CHECK(g_create_args[11] == 0u);
    CHECK(g_create_args[12] == 0u);
    // The async task must be pinned or the collector frees it under the spawn.
    CHECK(g_pin_calls == 1);
    CHECK(g_pinned_task == g_create_result);
    CHECK(g_pin_holder != nullptr);
}

void test_rejects_bad_input_without_calling_the_game()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_ready;

    auto zero_model = valid_call(0u, 0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, zero_model) == VISE_ERR_INVALID_ARG);

    auto bad_coords = valid_call(1u, 0.0f, 0.0f, 0.0f, 0.0f);
    bad_coords.args[1] = 0x7FC00000u; // x = NaN
    CHECK(vise::core::ped_spawn_native(&native, bad_coords) == VISE_ERR_INVALID_ARG);

    auto short_call = valid_call(1u, 0.0f, 0.0f, 0.0f, 0.0f);
    short_call.arg_count = 3u;
    CHECK(vise::core::ped_spawn_native(&native, short_call) == VISE_ERR_INVALID_ARG);

    CHECK(g_request_calls == 0);
    CHECK(g_create_calls == 0);
}

void test_refuses_game_bounds_without_calling_the_game()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_ready;

    const float outside[] = {32768.0f, -32768.0f};
    for (const float value : outside) {
        auto east_west = valid_call(1u, value, 0.0f, 30.0f, 0.0f);
        CHECK(vise::core::ped_spawn_native(&native, east_west) == VISE_OK);
        CHECK(east_west.return_i32() == 0);

        auto north_south = valid_call(1u, 0.0f, value, 30.0f, 0.0f);
        CHECK(vise::core::ped_spawn_native(&native, north_south) == VISE_OK);
        CHECK(north_south.return_i32() == 0);
    }
    CHECK(g_request_calls == 0);
    CHECK(g_create_calls == 0);

    auto inside = valid_call(1u, 32767.0f, -32767.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, inside) == VISE_OK);
    CHECK(inside.return_i32() == 1);
    CHECK(g_request_calls == 1);
    CHECK(g_create_calls == 1);
}

void test_reports_game_refusal()
{
    reset_fakes();
    g_create_result = 0u;
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(1u, 0.0f, 0.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 0);
    CHECK(g_request_calls == 1);
    CHECK(g_create_calls == 1);
    CHECK(g_pin_calls == 0);
}

void test_refuses_off_thread()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_not_ready;

    auto ctx = valid_call(1u, 0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_ERR_UNAVAILABLE);
    CHECK(g_request_calls == 0);
}

void test_a_fault_disables_the_native()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fault_handler);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_ready;

    auto first = valid_call(1u, 0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, first) == VISE_ERR_INTERNAL);
    CHECK(native.disabled.load());

    auto second = valid_call(1u, 0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, second) == VISE_ERR_UNAVAILABLE);
}

void test_pin_fault_disables_the_native()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.pin_task = &fault_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(1u, 0.0f, 0.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_ERR_INTERNAL);
    CHECK(native.disabled.load());
    CHECK(g_create_calls == 1);
}

void test_dispatches_variant_with_token_and_pins()
{
    reset_fakes();
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(0x84FAC91ED5FE7B56ull, &fake_variant_native) == VISE_OK);

    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.natives = &registry;
    native.find_ped_task_token = &fake_find_token;
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(0xAABBCCDDu, 12.5f, -4.25f, 30.0f, 1.5f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 1);
    CHECK(g_request_calls == 1);
    CHECK(g_variant_calls == 1);
    CHECK(g_variant_args[0] == 0xAABBCCDDu);
    CHECK(g_variant_args[3] == static_cast<uint64_t>(std::bit_cast<uint32_t>(1.5f)));
    CHECK(g_variant_args[4] == 1u);
    CHECK(g_variant_args[5] == 0u);
    CHECK(g_variant_args[6] == 1u);
    CHECK(g_variant_args[9] == static_cast<uint64_t>(static_cast<uint32_t>(-15793149)));
    CHECK(g_variant_args[13] == 0x1234u); // ped task token
    CHECK(g_pin_calls == 1);
    CHECK(g_pinned_task == 0x28400000u);
}

void test_refuses_without_a_task_token()
{
    reset_fakes();
    g_fake_token = 0u;
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(0x84FAC91ED5FE7B56ull, &fake_variant_native) == VISE_OK);

    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.natives = &registry;
    native.find_ped_task_token = &fake_find_token;
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(1u, 0.0f, 0.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 0);
    CHECK(g_request_calls == 0);
    CHECK(g_variant_calls == 0);
    CHECK(g_pin_calls == 0);
}

void test_waits_for_collector_discovery()
{
    reset_fakes();
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(0x84FAC91ED5FE7B56ull, &fake_variant_native) == VISE_OK);
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.natives = &registry;
    native.find_ped_task_token = &fake_find_token;
    native.collector = []() noexcept -> uintptr_t { return 0u; };
    native.finished = [](uintptr_t, uint32_t) noexcept { return false; };
    native.pin_task = [](void* holder, void* task) {
        fake_pin_task(holder, task);
        *static_cast<uint32_t*>(holder) = 1u;
    };
    native.unpin_task = [](void*, void*) {};
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(1u, 0.0f, 0.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 0);
    CHECK(g_request_calls == 0 && g_variant_calls == 0 && g_pin_calls == 0);
    native.collector = []() noexcept -> uintptr_t { return 1u; };
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 1);
    CHECK(native.pending.load() == 1u && g_pin_calls == 1);
}

void test_rejects_null_user_and_missing_handlers_without_side_effects()
{
    reset_fakes();
    auto ctx = valid_call(1u, 0.0f, 0.0f, 30.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(nullptr, ctx) == VISE_ERR_INTERNAL);

    vise::core::PedSpawnNative missing_request{};
    missing_request.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    missing_request.thread_ready = &thread_ready;
    CHECK(vise::core::ped_spawn_native(&missing_request, ctx) == VISE_ERR_INTERNAL);
    CHECK(!missing_request.disabled.load());
    CHECK(g_create_calls == 0);

    vise::core::PedSpawnNative missing_create{};
    missing_create.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    missing_create.thread_ready = &thread_ready;
    CHECK(vise::core::ped_spawn_native(&missing_create, ctx) == VISE_ERR_INTERNAL);
    CHECK(!missing_create.disabled.load());
    CHECK(g_request_calls == 0);
}

void fill_thunk_disp(uint8_t* code, uint32_t disp) noexcept
{
    code[12] = static_cast<uint8_t>(disp & 0xFFu);
    code[13] = static_cast<uint8_t>((disp >> 8) & 0xFFu);
    code[14] = static_cast<uint8_t>((disp >> 16) & 0xFFu);
    code[15] = static_cast<uint8_t>((disp >> 24) & 0xFFu);
}

// VictoryBogdy 2.6.0 parks the TLS thunk at image_base - 0x10000. The rel32 is
// negative. A one-shot read that misses those bytes must stay "unread": caching
// that as "not a redirect" keeps the zeroed PE index and VISE::_CREATE_PED
// returns 0 for every later call.
void test_classifies_a_redirect_behind_the_image()
{
    using vise::core::classify_title_tls_load;
    using vise::core::decode_title_tls_load;
    using vise::core::kTitleTlsNotRedirect;
    using vise::core::kTitleTlsUnread;
    using vise::core::title_tls_load_size;
    using vise::core::title_tls_thunk_size;

    uintptr_t thunk = 1u;
    constexpr uintptr_t base = 0x20000u;
    const uint8_t behind[title_tls_load_size]{0xE8, 0xFB, 0xFF, 0xFE, 0xFF, 0x0F, 0x1F, 0x40, 0x00};
    CHECK(decode_title_tls_load(behind, base, thunk) == 1);
    CHECK(thunk == base - 0x10000u);

    constexpr uintptr_t pin_load = base + 0x0381A110u + 0xDCu;
    const auto pin_rel = static_cast<int32_t>(
        static_cast<intptr_t>(base - 0x10000u) - static_cast<intptr_t>(pin_load) - 5);
    uint8_t pin_call[title_tls_load_size]{0xE8, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x1F, 0x40, 0x00};
    pin_call[1] = static_cast<uint8_t>(static_cast<uint32_t>(pin_rel) & 0xFFu);
    pin_call[2] = static_cast<uint8_t>((static_cast<uint32_t>(pin_rel) >> 8) & 0xFFu);
    pin_call[3] = static_cast<uint8_t>((static_cast<uint32_t>(pin_rel) >> 16) & 0xFFu);
    pin_call[4] = static_cast<uint8_t>((static_cast<uint32_t>(pin_rel) >> 24) & 0xFFu);
    CHECK(decode_title_tls_load(pin_call, pin_load, thunk) == 1);
    CHECK(thunk == base - 0x10000u);

    CHECK(classify_title_tls_load(nullptr, pin_load, nullptr) == kTitleTlsUnread);

    const uint8_t original[title_tls_load_size]{0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00};
    uint8_t slot14[title_tls_thunk_size]{0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x80,
                                         0x00, 0x00, 0x00, 0x00, 0xC3};
    fill_thunk_disp(slot14, 14u * 8u);
    CHECK(classify_title_tls_load(original, pin_load, slot14) == kTitleTlsNotRedirect);

    CHECK(classify_title_tls_load(behind, base, nullptr) == kTitleTlsUnread);
    CHECK(classify_title_tls_load(pin_call, pin_load, nullptr) == kTitleTlsUnread);
    CHECK(classify_title_tls_load(behind, base, slot14) == 14);

    uint8_t slot16[title_tls_thunk_size]{0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x80,
                                         0x00, 0x00, 0x00, 0x00, 0xC3};
    fill_thunk_disp(slot16, 16u * 8u);
    CHECK(classify_title_tls_load(behind, base, slot16) == 16);

    uint8_t slot0[title_tls_thunk_size]{0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x80,
                                        0x00, 0x00, 0x00, 0x00, 0xC3};
    CHECK(classify_title_tls_load(behind, base, slot0) == 0);

    slot14[16] = 0x90;
    CHECK(classify_title_tls_load(behind, base, slot14) == kTitleTlsNotRedirect);
}

void test_request_ready_poll_lifecycle()
{
    reset_fakes();
    vise::core::NativeRegistry registry;
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;
    native.natives = &registry;

    auto ctx = valid_call(0x11u, 1.0f, 2.0f, 3.0f, 0.25f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 1);
    const uint64_t id = ctx.return_u64(1);
    CHECK(id != 0u);
    CHECK(id == native.last_request_id);
    CHECK(vise::core::ped_spawn_ticket_state(native, id) == vise::core::PedSpawnTicketState::pending);
    CHECK(vise::core::ped_spawn_poll_handle(native, id) == 0u);

    CHECK(vise::core::ped_spawn_resolve_ticket(native, id, 0x55AAu));
    CHECK(vise::core::ped_spawn_ticket_state(native, id) == vise::core::PedSpawnTicketState::ready);
    CHECK(vise::core::ped_spawn_poll_handle(native, id) == 0x55AAu);

    CHECK(registry.contains(vise::core::ped_spawn_poll_native_hash));
    vise::core::NativeCallContext poll{};
    poll.push_u64(id);
    CHECK(registry.invoke(vise::core::ped_spawn_poll_native_hash, poll) == VISE_OK);
    CHECK(poll.return_u64() == 0x55AAu);
}

void test_ticket_ring_wraps_and_drops_the_oldest()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_ready;

    uint64_t first = 0u;
    for (std::size_t i = 0u; i < vise::core::ped_spawn_ticket_capacity; ++i) {
        auto ctx = valid_call(0x1000u + i, 1.0f, 2.0f, 3.0f, 0.0f);
        CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
        const uint64_t id = ctx.return_u64(1);
        if (i == 0u)
            first = id;
        CHECK(vise::core::ped_spawn_resolve_ticket(native, id, static_cast<uint32_t>(1000u + i)));
        CHECK(vise::core::ped_spawn_poll_handle(native, id) == static_cast<uint32_t>(1000u + i));
    }
    CHECK(first != 0u);
    auto overflow = valid_call(0x2000u, 1.0f, 2.0f, 3.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, overflow) == VISE_OK);
    const uint64_t newest = overflow.return_u64(1);
    CHECK(vise::core::ped_spawn_poll_handle(native, first) == 0u);
    CHECK(vise::core::ped_spawn_ticket_state(native, first) == vise::core::PedSpawnTicketState::empty);
    CHECK(vise::core::ped_spawn_resolve_ticket(native, newest, 42u));
    CHECK(vise::core::ped_spawn_poll_handle(native, newest) == 42u);
}

void test_failed_spawn_and_unknown_id_poll_as_zero()
{
    reset_fakes();
    g_create_result = 0u;
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.pin_task = &fake_pin_task;
    native.thread_ready = &thread_ready;

    auto ctx = valid_call(7u, 1.0f, 2.0f, 3.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 0);
    const uint64_t id = ctx.return_u64(1);
    CHECK(vise::core::ped_spawn_ticket_state(native, id) == vise::core::PedSpawnTicketState::failed);
    CHECK(vise::core::ped_spawn_poll_handle(native, id) == 0u);
    CHECK(!vise::core::ped_spawn_resolve_ticket(native, 0u, 1u));
    CHECK(vise::core::ped_spawn_poll_handle(native, 0xFFFFFFFFu) == 0u);
    CHECK(vise::core::ped_spawn_ticket_state(native, 0xFFFFFFFFu) == vise::core::PedSpawnTicketState::empty);
    CHECK(vise::core::ped_spawn_fail_ticket(native, id));
    CHECK(vise::core::ped_spawn_poll_handle(native, id) == 0u);

    vise::core::NativeCallContext poll{};
    CHECK(vise::core::ped_spawn_poll_native(&native, poll) == VISE_ERR_INVALID_ARG);
    CHECK(vise::core::ped_spawn_poll_native(nullptr, poll) == VISE_ERR_INTERNAL);
}

void test_repeat_model_skips_request_model()
{
    reset_fakes();
    vise::core::PedSpawnNative native{};
    native.game.request_model = reinterpret_cast<void*>(&fake_request_model);
    native.game.create_ped = reinterpret_cast<void*>(&fake_create_ped);
    native.thread_ready = &thread_ready;

    auto first = valid_call(0xABCDu, 1.0f, 2.0f, 3.0f, 0.0f);
    auto second = valid_call(0xABCDu, 4.0f, 5.0f, 6.0f, 0.5f);
    CHECK(vise::core::ped_spawn_native(&native, first) == VISE_OK);
    CHECK(vise::core::ped_spawn_native(&native, second) == VISE_OK);
    CHECK(g_request_calls == 1);
    CHECK(g_create_calls == 2);

    auto other = valid_call(0x9999u, 1.0f, 2.0f, 3.0f, 0.0f);
    CHECK(vise::core::ped_spawn_native(&native, other) == VISE_OK);
    CHECK(g_request_calls == 2);
    CHECK(g_create_calls == 3);
}

} // namespace

int main()
{
    test_submits_both_natives_with_expected_cells();
    test_rejects_bad_input_without_calling_the_game();
    test_refuses_game_bounds_without_calling_the_game();
    test_reports_game_refusal();
    test_refuses_off_thread();
    test_a_fault_disables_the_native();
    test_pin_fault_disables_the_native();
    test_dispatches_variant_with_token_and_pins();
    test_refuses_without_a_task_token();
    test_waits_for_collector_discovery();
    test_rejects_null_user_and_missing_handlers_without_side_effects();
    test_classifies_a_redirect_behind_the_image();
    test_request_ready_poll_lifecycle();
    test_ticket_ring_wraps_and_drops_the_oldest();
    test_failed_spawn_and_unknown_id_poll_as_zero();
    test_repeat_model_skips_request_model();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ped spawn tests passed\n");
    return 0;
}
