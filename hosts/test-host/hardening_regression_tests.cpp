#include <vise/code_locator.hpp>
#include <vise/core_config.hpp>
#include <vise/fiber_scheduler.hpp>
#include <vise/offline_core.hpp>
#include <vise/offline_module.hpp>
#include <vise/overlay_asset_validation.hpp>

#include <limits>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

#define CHECK(...)                                                                 \
    do {                                                                           \
        if (!(__VA_ARGS__)) {                                                      \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                          \
        }                                                                          \
    } while (false)

bool test_offline_module_empty_path_and_symbol()
{
    OfflineModule empty_mod(std::filesystem::path{});
    CHECK(!empty_mod.loaded());
    CHECK(!static_cast<bool>(empty_mod));
    CHECK(empty_mod.load_error_message() == "module path is empty");
    CHECK(empty_mod.symbol<void(*)()>(nullptr) == nullptr);
    CHECK(empty_mod.symbol<void(*)()>("") == nullptr);
    return true;
}

bool test_core_config_luau_section_isolation()
{
    const std::string_view ini =
        "[vise]\n"
        "tick_hz = 75\n"
        "log_level = warn\n"
        "[luau]\n"
        "tick_hz = 120\n"
        "log_level = error\n"
        "custom_luau_option = enabled\n"
        "max_scripts = 32\n"
        "[vise]\n"
        "poll_interval_ms = 50\n";

    const auto res = vise::core::parse_core_config(ini);
    CHECK(res.ok);
    CHECK(res.config.tick_hz == 75u);
    CHECK(res.config.min_log_level == VISE_LOG_WARN);
    CHECK(res.config.poll_interval_ms == 50u);

    const auto bad_vise = vise::core::parse_core_config(
        "[luau]\n"
        "custom_luau_option = enabled\n"
        "[vise]\n"
        "unknown_vise_key = 1\n");
    CHECK(!bad_vise.ok);
    CHECK(bad_vise.error.find("unknown key") != std::string::npos);
    return true;
}

const vise_host_api_v1* g_captured_api = nullptr;

vise_status_t VISE_CALL capture_api_init(const vise_host_api_v1* host,
                                         vise_plugin_info_v1* info)
{
    g_captured_api = host;
    if (!info)
        return VISE_ERR_INVALID_ARG;
    info->size = sizeof(*info);
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = VISE_ABI_MINOR;
    info->name = {"abi-null-ctx-test", 17};
    info->version = {"0.1.0", 5};
    info->author = {"VISE", 4};
    return VISE_OK;
}

struct LogRecorder {
    int count = 0;
    vise_str_view_t last_msg{};
};

void record_log(void* ctx, vise_log_level_t, vise_str_view_t msg) noexcept
{
    auto* rec = static_cast<LogRecorder*>(ctx);
    if (rec) {
        ++rec->count;
        rec->last_msg = msg;
    }
}

void VISE_CALL dummy_tick(void*, double) noexcept {}
void VISE_CALL dummy_ui(void*) noexcept {}

bool test_offline_core_c_abi_null_ctx_guards()
{
    g_captured_api = nullptr;
    LogRecorder rec{};
    vise::offline::Core core(&record_log, &rec, true);
    vise::offline::Core::Plugin plugin(core);
    CHECK(plugin.start(&capture_api_init, nullptr) == VISE_OK);
    CHECK(g_captured_api != nullptr);

    // Null ctx must be safely rejected across all 9 callbacks.
    g_captured_api->log(nullptr, VISE_LOG_INFO, {"hello", 5});
    CHECK(rec.count == 0);

    // Sanitize {nullptr, non_zero} log message view even with valid ctx.
    g_captured_api->log(g_captured_api->ctx, VISE_LOG_INFO, {nullptr, 12});
    CHECK(rec.count == 1);
    CHECK(rec.last_msg.data == nullptr);
    CHECK(rec.last_msg.len == 0u);

    vise_handle_t h{99u, 99u};
    CHECK(g_captured_api->register_tick(nullptr, &dummy_tick, nullptr, &h) == VISE_ERR_INVALID_ARG);
    CHECK(h.id == 0u && h.generation == 0u);
    CHECK(g_captured_api->unregister_tick(nullptr, {1u, 1u}) == VISE_ERR_INVALID_ARG);

    int32_t supported = 1;
    CHECK(g_captured_api->query_capability(nullptr, {"script_tick", 11}, &supported) == VISE_ERR_INVALID_ARG);

    h = {99u, 99u};
    CHECK(g_captured_api->register_ui(nullptr, {"Tab", 3}, &dummy_ui, nullptr, &h) ==
          VISE_ERR_INVALID_ARG);
    CHECK(h.id == 0u && h.generation == 0u);
    CHECK(g_captured_api->unregister_ui(nullptr, {1u, 1u}) == VISE_ERR_INVALID_ARG);

    vise_native_ctx_v1 nctx{};
    nctx.size = sizeof(nctx);
    CHECK(g_captured_api->invoke_native(nullptr, 0x1234ULL, &nctx) == VISE_ERR_INVALID_ARG);
    CHECK(g_captured_api->invoke_interface(nullptr, 1u, 0u, &nctx) == VISE_ERR_INVALID_ARG);

    uint64_t out_hash = 123u;
    CHECK(g_captured_api->resolve_native_name(nullptr, {"FOO", 3}, &out_hash) ==
          VISE_ERR_INVALID_ARG);
    CHECK(out_hash == 0u);

    plugin.stop();
    return true;
}

struct NestedFiberCtx {
    vise::core::FiberScheduler* outer = nullptr;
    vise_handle_t outer_handle{};
    bool use_clear = false;
    bool inner_ran = false;
    bool outer_completed_after_inner = false;
    vise_status_t cancel_status = VISE_ERR_INTERNAL;
};

void nested_inner_fiber(void* raw)
{
    auto* ctx = static_cast<NestedFiberCtx*>(raw);
    ctx->inner_ran = true;
    if (ctx->use_clear)
        ctx->outer->clear();
    else
        ctx->cancel_status = ctx->outer->cancel(ctx->outer_handle);
}

void nested_outer_fiber(void* raw)
{
    auto* ctx = static_cast<NestedFiberCtx*>(raw);
    vise::core::FiberScheduler inner;
    vise_handle_t inner_handle{};
    if (inner.spawn(&nested_inner_fiber, ctx, &inner_handle) == VISE_OK)
        (void)inner.tick(0.016);
    // Outer fiber stack must remain valid after inner scheduler cancelled/cleared it.
    ctx->outer_completed_after_inner = true;
}

bool test_nested_fiber_cancel_and_clear_running_outer()
{
    for (bool use_clear : {false, true}) {
        vise::core::FiberScheduler outer;
        NestedFiberCtx ctx{};
        ctx.outer = &outer;
        ctx.use_clear = use_clear;
        CHECK(outer.spawn(&nested_outer_fiber, &ctx, &ctx.outer_handle) == VISE_OK);
        CHECK(outer.tick(0.016) == VISE_OK);
        CHECK(ctx.inner_ran);
        CHECK(ctx.outer_completed_after_inner);
        if (!use_clear)
            CHECK(ctx.cancel_status == VISE_OK);
        CHECK(outer.active_count() == 0u);
    }
    return true;
}

bool test_code_locator_full_u32_range_merge_no_truncation()
{
    std::array<std::byte, 64> bytes{};
    bytes[30] = std::byte{0xAA};
    bytes[31] = std::byte{0xBB};
    bytes[32] = std::byte{0xCC};
    bytes[33] = std::byte{0xDD};

    vise::core::LocatorStep step{};
    step.name = "probe";
    step.scan = "AA BB CC DD";
    const std::array<vise::core::LocatorStep, 1> steps{step};

    // Overlapping ranges within image bounds merge cleanly without double counting.
    const std::array<vise::core::CodeRange, 2> overlap_ranges{{
        {0u, 32u},
        {16u, 32u},
    }};
    const auto ok_result = vise::core::locate_code(steps, {bytes, overlap_ranges});
    CHECK(ok_result.ok);
    CHECK(ok_result.rva("probe") == 30u);

    // Out-of-bounds 4 GiB union is cleanly rejected.
    const std::array<vise::core::CodeRange, 2> oob_ranges{{
        {0u, 0x80000000u},
        {0x00000010u, 0xFFFFFFF0u},
    }};
    const auto oob_result = vise::core::locate_code(steps, {bytes, oob_ranges});
    CHECK(!oob_result.ok);
    CHECK(oob_result.error == "a code range lies outside the image");
    return true;
}

bool test_overlay_live_canvas_and_rect_validation()
{
    // Live canvas dimensions: boundaries and overflow rejection.
    CHECK(!vise::core::validate_live_canvas_dimensions(0u, 16u));
    CHECK(!vise::core::validate_live_canvas_dimensions(16u, 0u));
    CHECK(vise::core::validate_live_canvas_dimensions(1u, 1u));
    CHECK(vise::core::validate_live_canvas_dimensions(1024u, 1024u));
    CHECK(!vise::core::validate_live_canvas_dimensions(1025u, 1u));
    CHECK(!vise::core::validate_live_canvas_dimensions(1u, 1025u));
    CHECK(!vise::core::validate_live_canvas_dimensions(
        (std::numeric_limits<uint32_t>::max)(), 1u));

    // Live canvas update: tight stride, padded stride, last-row exact bytes, and bounds errors.
    uint32_t eff_stride = 0u;
    CHECK(vise::core::validate_live_canvas_update(16u, 8u, 16u * 8u * 4u, 0u, eff_stride));
    CHECK(eff_stride == 64u);

    // Padded stride: 7 rows * 128 + final tight row (64) = 960 bytes.
    CHECK(vise::core::validate_live_canvas_update(16u, 8u, 7u * 128u + 64u, 128u, eff_stride));
    CHECK(eff_stride == 128u);
    CHECK(!vise::core::validate_live_canvas_update(16u, 8u, 7u * 128u + 63u, 128u, eff_stride));
    CHECK(eff_stride == 0u);

    // Height == 1 with padded stride still requires only tight_row bytes.
    CHECK(vise::core::validate_live_canvas_update(4u, 1u, 16u, 64u, eff_stride));
    CHECK(eff_stride == 64u);

    // Stride smaller than tight row or larger than max stride is rejected.
    CHECK(!vise::core::validate_live_canvas_update(16u, 8u, 16u * 8u * 4u, 60u, eff_stride));
    CHECK(!vise::core::validate_live_canvas_update(
        16u, 8u, 1024u * 1024u, vise::core::kMaxLiveCanvasDim * 16u + 4u, eff_stride));
    CHECK(!vise::core::validate_live_canvas_update(0u, 8u, 1024u, 0u, eff_stride));

    // Normalized rect validation: valid rects vs off-screen edge & NaN/Inf.
    const float nan_f = std::numeric_limits<float>::quiet_NaN();
    const float inf_f = std::numeric_limits<float>::infinity();
    CHECK(vise::core::validate_normalized_rect(0.0f, 0.0f, 1.0f, 1.0f));
    CHECK(vise::core::validate_normalized_rect(0.775f, 0.445f, 0.175f, 0.485f));
    CHECK(!vise::core::validate_normalized_rect(1.0f, 0.0f, 0.00005f, 0.5f));
    CHECK(!vise::core::validate_normalized_rect(0.0f, 1.0f, 0.5f, 0.00005f));
    CHECK(!vise::core::validate_normalized_rect(-0.01f, 0.0f, 0.5f, 0.5f));
    CHECK(!vise::core::validate_normalized_rect(0.0f, 0.0f, 0.0f, 0.5f));
    CHECK(!vise::core::validate_normalized_rect(0.0f, 0.0f, 0.5f, -0.1f));
    CHECK(!vise::core::validate_normalized_rect(0.8f, 0.0f, 0.3f, 0.5f));
    CHECK(!vise::core::validate_normalized_rect(nan_f, 0.0f, 0.5f, 0.5f));
    CHECK(!vise::core::validate_normalized_rect(0.0f, inf_f, 0.5f, 0.5f));
    return true;
}

} // namespace

int main()
{
    if (!test_offline_module_empty_path_and_symbol())
        return 1;
    if (!test_core_config_luau_section_isolation())
        return 1;
    if (!test_offline_core_c_abi_null_ctx_guards())
        return 1;
    if (!test_nested_fiber_cancel_and_clear_running_outer())
        return 1;
    if (!test_code_locator_full_u32_range_merge_no_truncation())
        return 1;
    if (!test_overlay_live_canvas_and_rect_validation())
        return 1;
    return 0;
}
