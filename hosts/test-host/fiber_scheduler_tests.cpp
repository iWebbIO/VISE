#include <vise/fiber_scheduler.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

using vise::core::FiberScheduler;

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

#if defined(_WIN32) || defined(__linux__)

struct TraceContext {
    std::vector<int>* trace = nullptr;
    int fiber_tag = 0;
    int final_stack_checksum = 0;
    bool yield_ok = true;
};

void timed_loop_fiber(void* user)
{
    auto* ctx = static_cast<TraceContext*>(user);
    // Local stack variables whose values must survive across every yield.
    int acc = ctx->fiber_tag * 100;
    std::array<int, 4> local_vals{3, 5, 7, 11};

    ctx->trace->push_back(ctx->fiber_tag * 10 + 1);
    acc += local_vals[0];
    if (FiberScheduler::yield_ms(0.0) != VISE_OK) {
        ctx->yield_ok = false;
        return;
    }

    ctx->trace->push_back(ctx->fiber_tag * 10 + 2);
    acc += local_vals[1];
    if (FiberScheduler::yield_ms(250.0) != VISE_OK) {
        ctx->yield_ok = false;
        return;
    }

    ctx->trace->push_back(ctx->fiber_tag * 10 + 3);
    acc += local_vals[2];
    if (FiberScheduler::yield_ms(0.0) != VISE_OK) {
        ctx->yield_ok = false;
        return;
    }

    ctx->trace->push_back(ctx->fiber_tag * 10 + 4);
    acc += local_vals[3];
    ctx->final_stack_checksum = acc;
}

void zero_yield_loop_fiber(void* user)
{
    auto* ctx = static_cast<TraceContext*>(user);
    int local_counter = 10;

    for (int step = 1; step <= 4; ++step) {
        ctx->trace->push_back(ctx->fiber_tag * 10 + step);
        local_counter += step;
        if (step < 4) {
            if (FiberScheduler::yield_ms(0.0) != VISE_OK) {
                ctx->yield_ok = false;
                return;
            }
        }
    }
    ctx->final_stack_checksum = local_counter;
}

bool test_multi_step_fibers_and_timed_wakeups()
{
    FiberScheduler scheduler;
    CHECK(scheduler.active_count() == 0u);

    std::vector<int> trace;
    TraceContext ctx_a{&trace, 1, 0, true};
    TraceContext ctx_b{&trace, 2, 0, true};

    vise_handle_t handle_a{};
    vise_handle_t handle_b{};
    CHECK(scheduler.spawn(timed_loop_fiber, &ctx_a, &handle_a) == VISE_OK);
    CHECK(scheduler.spawn(zero_yield_loop_fiber, &ctx_b, &handle_b) == VISE_OK);
    CHECK(vise_handle_valid(handle_a));
    CHECK(vise_handle_valid(handle_b));
    CHECK(scheduler.active_count() == 2u);

    // Tick 1: both execute step 1 in registration order (A then B) and yield 0 ms.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21}));
    CHECK(scheduler.active_count() == 2u);

    // Tick 2: both wake from yield_ms(0); A now yields 250 ms, B yields 0 ms.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21, 12, 22}));
    CHECK(scheduler.active_count() == 2u);

    // Tick 3 (0.125s = 125ms): A is still waiting (125ms left), B runs step 3.
    CHECK(scheduler.tick(0.125) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21, 12, 22, 23}));
    CHECK(scheduler.active_count() == 2u);

    // Tick 4 (0.0s): A is still waiting (125ms left), B runs step 4 and finishes.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21, 12, 22, 23, 24}));
    CHECK(scheduler.active_count() == 1u);

    // Tick 5 (0.125s = 125ms): exact 250ms reached, A wakes for step 3 and yields 0 ms.
    CHECK(scheduler.tick(0.125) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21, 12, 22, 23, 24, 13}));
    CHECK(scheduler.active_count() == 1u);

    // Tick 6: A runs step 4 and completes naturally.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(trace == (std::vector<int>{11, 21, 12, 22, 23, 24, 13, 14}));
    CHECK(scheduler.active_count() == 0u);

    // Verify local stack state survived every yield intact.
    CHECK(ctx_a.yield_ok);
    CHECK(ctx_b.yield_ok);
    CHECK(ctx_a.final_stack_checksum == 100 + 3 + 5 + 7 + 11);
    CHECK(ctx_b.final_stack_checksum == 10 + 1 + 2 + 3 + 4);
    return true;
}

void oneshot_fiber(void* user)
{
    auto* runs = static_cast<int*>(user);
    ++(*runs);
}

bool test_completion_slot_reuse_and_generation()
{
    FiberScheduler scheduler;

    int runs_first = 0;
    vise_handle_t first{};
    CHECK(scheduler.spawn(oneshot_fiber, &runs_first, &first) == VISE_OK);
    CHECK(first.id == 1u);
    CHECK(first.generation == 1u);
    CHECK(scheduler.active_count() == 1u);

    CHECK(scheduler.tick(0.016) == VISE_OK);
    CHECK(runs_first == 1);
    CHECK(scheduler.active_count() == 0u);

    // Completed handle is immediately stale.
    CHECK(scheduler.cancel(first) == VISE_ERR_NOT_FOUND);

    // Next spawn reuses slot 1 with a bumped generation.
    int runs_second = 0;
    vise_handle_t second{};
    CHECK(scheduler.spawn(oneshot_fiber, &runs_second, &second) == VISE_OK);
    CHECK(second.id == first.id);
    CHECK(second.generation == first.generation + 1u);
    CHECK(scheduler.active_count() == 1u);

    // Canceling the stale handle must not disturb the reused slot.
    CHECK(scheduler.cancel(first) == VISE_ERR_NOT_FOUND);
    CHECK(scheduler.active_count() == 1u);

    CHECK(scheduler.tick(0.016) == VISE_OK);
    CHECK(runs_second == 1);
    CHECK(scheduler.active_count() == 0u);
    return true;
}

struct CancelTargetContext {
    int step = 0;
};

void yielding_target_fiber(void* user)
{
    auto* ctx = static_cast<CancelTargetContext*>(user);
    ctx->step = 1;
    (void)FiberScheduler::yield_ms(0.0);
    ctx->step = 2;
    (void)FiberScheduler::yield_ms(0.0);
    ctx->step = 3;
}

struct PeerCancelContext {
    FiberScheduler* scheduler = nullptr;
    vise_handle_t target{};
    vise_status_t cancel_status = VISE_ERR_INTERNAL;
    int runs = 0;
};

void peer_canceler_fiber(void* user)
{
    auto* ctx = static_cast<PeerCancelContext*>(user);
    ctx->runs = 1;
    (void)FiberScheduler::yield_ms(0.0);
    ctx->runs = 2;
    ctx->cancel_status = ctx->scheduler->cancel(ctx->target);
}

struct SelfCancelContext {
    FiberScheduler* scheduler = nullptr;
    vise_handle_t self{};
    vise_status_t first_cancel_status = VISE_ERR_INTERNAL;
    vise_status_t second_cancel_status = VISE_ERR_INTERNAL;
    int step = 0;
};

void self_canceling_fiber(void* user)
{
    auto* ctx = static_cast<SelfCancelContext*>(user);
    ctx->step = 1;
    ctx->first_cancel_status = ctx->scheduler->cancel(ctx->self);
    ctx->second_cancel_status = ctx->scheduler->cancel(ctx->self);
    (void)FiberScheduler::yield_ms(0.0);
    // Must never resume after self-cancel + yield.
    ctx->step = 2;
}

bool test_mid_flight_cancel_other_and_self()
{
    FiberScheduler scheduler;

    // 1. Host cancels a suspended fiber mid-flight.
    CancelTargetContext host_target{};
    vise_handle_t h_host_target{};
    CHECK(scheduler.spawn(yielding_target_fiber, &host_target, &h_host_target) == VISE_OK);
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(host_target.step == 1);
    CHECK(scheduler.active_count() == 1u);

    CHECK(scheduler.cancel(h_host_target) == VISE_OK);
    CHECK(scheduler.active_count() == 0u);
    CHECK(scheduler.cancel(h_host_target) == VISE_ERR_NOT_FOUND);

    CHECK(scheduler.tick(1.0) == VISE_OK);
    CHECK(host_target.step == 1);

    // 2. One fiber cancels another fiber mid-flight during the same tick.
    CancelTargetContext peer_target{};
    PeerCancelContext peer_canceler{&scheduler, {}, VISE_ERR_INTERNAL, 0};

    vise_handle_t h_canceler{};
    vise_handle_t h_peer_target{};
    CHECK(scheduler.spawn(peer_canceler_fiber, &peer_canceler, &h_canceler) == VISE_OK);
    CHECK(scheduler.spawn(yielding_target_fiber, &peer_target, &h_peer_target) == VISE_OK);
    peer_canceler.target = h_peer_target;

    // Tick 1: both execute step 1 and yield 0 ms.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(peer_canceler.runs == 1);
    CHECK(peer_target.step == 1);
    CHECK(scheduler.active_count() == 2u);

    // Tick 2: canceler runs first, cancels peer_target immediately, then finishes.
    // peer_target must NOT run step 2 during this tick or any later tick.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(peer_canceler.runs == 2);
    CHECK(peer_canceler.cancel_status == VISE_OK);
    CHECK(peer_target.step == 1);
    CHECK(scheduler.active_count() == 0u);
    CHECK(scheduler.cancel(h_peer_target) == VISE_ERR_NOT_FOUND);

    CHECK(scheduler.tick(1.0) == VISE_OK);
    CHECK(peer_target.step == 1);

    // 3. Self-cancel from inside the running fiber followed by yield_ms(0.0).
    SelfCancelContext self_ctx{&scheduler, {}, VISE_ERR_INTERNAL, VISE_ERR_INTERNAL, 0};
    CHECK(scheduler.spawn(self_canceling_fiber, &self_ctx, &self_ctx.self) == VISE_OK);
    CHECK(scheduler.active_count() == 1u);

    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(self_ctx.step == 1);
    CHECK(self_ctx.first_cancel_status == VISE_OK);
    CHECK(self_ctx.second_cancel_status == VISE_ERR_NOT_FOUND);
    CHECK(scheduler.active_count() == 0u);
    CHECK(scheduler.cancel(self_ctx.self) == VISE_ERR_NOT_FOUND);

    // Subsequent ticks must never resume the self-canceled fiber.
    CHECK(scheduler.tick(1.0) == VISE_OK);
    CHECK(self_ctx.step == 1);
    return true;
}

struct InFiberValidationContext {
    FiberScheduler* scheduler = nullptr;
    vise_status_t neg_status = VISE_OK;
    vise_status_t over_max_status = VISE_OK;
    vise_status_t nan_status = VISE_OK;
    vise_status_t inf_status = VISE_OK;
    vise_status_t reentrant_tick_status = VISE_OK;
    vise_status_t max_wait_status = VISE_ERR_INTERNAL;
    int stage = 0;
};

void validation_probe_fiber(void* user)
{
    auto* ctx = static_cast<InFiberValidationContext*>(user);
    ctx->stage = 1;

    ctx->neg_status = FiberScheduler::yield_ms(-0.5);
    ctx->over_max_status = FiberScheduler::yield_ms(FiberScheduler::max_wait_ms + 1.0);
    ctx->nan_status = FiberScheduler::yield_ms(std::numeric_limits<double>::quiet_NaN());
    ctx->inf_status = FiberScheduler::yield_ms(std::numeric_limits<double>::infinity());
    ctx->reentrant_tick_status = ctx->scheduler->tick(0.016);

    // Exact max_wait_ms boundary must succeed and wait 60 seconds.
    ctx->max_wait_status = FiberScheduler::yield_ms(FiberScheduler::max_wait_ms);
    ctx->stage = 2;
}

void sleeper_fiber(void* user)
{
    auto* runs = static_cast<int*>(user);
    ++(*runs);
    (void)FiberScheduler::yield_ms(1000.0);
    ++(*runs);
}

bool test_validation_and_capacity()
{
    // yield_ms outside any scheduled fiber is rejected.
    CHECK(FiberScheduler::yield_ms(0.0) == VISE_ERR_UNAVAILABLE);
    CHECK(FiberScheduler::yield_ms(100.0) == VISE_ERR_UNAVAILABLE);
    CHECK(FiberScheduler::yield_ms(-1.0) == VISE_ERR_UNAVAILABLE);

    FiberScheduler scheduler;

    // Null argument checks & handle zeroing on error.
    CHECK(scheduler.spawn(oneshot_fiber, nullptr, nullptr) == VISE_ERR_INVALID_ARG);
    vise_handle_t bad_handle{99u, 77u};
    CHECK(scheduler.spawn(nullptr, nullptr, &bad_handle) == VISE_ERR_INVALID_ARG);
    CHECK(bad_handle.id == 0u);
    CHECK(bad_handle.generation == 0u);

    // Invalid handles on cancel.
    CHECK(scheduler.cancel(vise_handle_t{0u, 0u}) == VISE_ERR_NOT_FOUND);
    CHECK(scheduler.cancel(vise_handle_t{1u, 1u}) == VISE_ERR_NOT_FOUND);
    CHECK(scheduler.cancel(vise_handle_t{999u, 1u}) == VISE_ERR_NOT_FOUND);

    // Invalid dt_seconds on tick.
    CHECK(scheduler.tick(-0.001) == VISE_ERR_INVALID_ARG);
    CHECK(scheduler.tick(-10.0) == VISE_ERR_INVALID_ARG);
    CHECK(scheduler.tick(std::numeric_limits<double>::quiet_NaN()) == VISE_ERR_INVALID_ARG);
    CHECK(scheduler.tick(std::numeric_limits<double>::infinity()) == VISE_ERR_INVALID_ARG);
    CHECK(scheduler.tick(-std::numeric_limits<double>::infinity()) == VISE_ERR_INVALID_ARG);

    // In-fiber validation: invalid yield_ms values, re-entrant tick(), and max_wait_ms boundary.
    InFiberValidationContext probe{&scheduler};
    vise_handle_t h_probe{};
    CHECK(scheduler.spawn(validation_probe_fiber, &probe, &h_probe) == VISE_OK);

    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(probe.stage == 1);
    CHECK(probe.neg_status == VISE_ERR_INVALID_ARG);
    CHECK(probe.over_max_status == VISE_ERR_INVALID_ARG);
    CHECK(probe.nan_status == VISE_ERR_INVALID_ARG);
    CHECK(probe.inf_status == VISE_ERR_INVALID_ARG);
    CHECK(probe.reentrant_tick_status == VISE_ERR_UNAVAILABLE);
    CHECK(scheduler.active_count() == 1u);

    // Still waiting at 59.875s; resumes at exact 60.0s (exact binary64 fractions).
    CHECK(scheduler.tick(59.875) == VISE_OK);
    CHECK(probe.stage == 1);
    CHECK(scheduler.tick(0.125) == VISE_OK);
    CHECK(probe.stage == 2);
    CHECK(probe.max_wait_status == VISE_OK);
    CHECK(scheduler.active_count() == 0u);

    // Capacity exhaustion at max_fibers.
    std::array<int, FiberScheduler::max_fibers> run_counts{};
    std::array<vise_handle_t, FiberScheduler::max_fibers> handles{};
    for (std::size_t i = 0; i < FiberScheduler::max_fibers; ++i) {
        CHECK(scheduler.spawn(sleeper_fiber, &run_counts[i], &handles[i]) == VISE_OK);
        CHECK(vise_handle_valid(handles[i]));
    }
    CHECK(scheduler.active_count() == FiberScheduler::max_fibers);

    vise_handle_t overflow{55u, 66u};
    CHECK(scheduler.spawn(sleeper_fiber, &run_counts[0], &overflow) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(overflow.id == 0u);
    CHECK(overflow.generation == 0u);
    CHECK(scheduler.active_count() == FiberScheduler::max_fibers);

    // Advance one tick so all fibers are actively suspended on their own stacks,
    // then verify clear() destroys all non-running fibers cleanly.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    for (std::size_t i = 0; i < FiberScheduler::max_fibers; ++i)
        CHECK(run_counts[i] == 1);

    scheduler.clear();
    CHECK(scheduler.active_count() == 0u);
    for (std::size_t i = 0; i < FiberScheduler::max_fibers; ++i)
        CHECK(scheduler.cancel(handles[i]) == VISE_ERR_NOT_FOUND);

    // Slots are immediately reusable after clear() with bumped generations.
    vise_handle_t reused{};
    int reused_runs = 0;
    CHECK(scheduler.spawn(oneshot_fiber, &reused_runs, &reused) == VISE_OK);
    CHECK(reused.id == handles[0].id);
    CHECK(reused.generation == handles[0].generation + 1u);
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(reused_runs == 1);
    CHECK(scheduler.active_count() == 0u);
    return true;
}

bool test_preexisting_host_fiber_preserved()
{
    // Outer scheduler converts the host thread to a fiber on its first tick.
    FiberScheduler outer;
    int outer_runs = 0;
    vise_handle_t h_outer{};
    CHECK(outer.spawn(sleeper_fiber, &outer_runs, &h_outer) == VISE_OK);
    CHECK(outer.tick(0.0) == VISE_OK);
    CHECK(outer_runs == 1);

    // Inner scheduler attaches to the thread that is ALREADY a fiber and must
    // NOT call ConvertFiberToThread() when destroyed.
    {
        FiberScheduler inner;
        int inner_runs = 0;
        vise_handle_t h_inner{};
        CHECK(inner.spawn(oneshot_fiber, &inner_runs, &h_inner) == VISE_OK);
        CHECK(inner.tick(0.0) == VISE_OK);
        CHECK(inner_runs == 1);
    }

    // Outer scheduler continues resuming suspended fibers cleanly.
    CHECK(outer.tick(1.0) == VISE_OK);
    CHECK(outer_runs == 2);
    CHECK(outer.active_count() == 0u);
    return true;
}

struct ThrowFiberContext {
    int stage = 0;
    bool should_throw = true;
    bool throw_std_exception = true;
    bool yield_before_throw = false;
    double wait_ms = 0.0;
    bool yield_ok = true;
    bool unwound = false;
    bool reached_after_throw = false;
};

struct UnwindRecorder {
    bool* unwound = nullptr;

    ~UnwindRecorder() noexcept
    {
        if (unwound != nullptr)
            *unwound = true;
    }
};

void throwing_fiber(void* user)
{
    auto* ctx = static_cast<ThrowFiberContext*>(user);
    UnwindRecorder recorder{&ctx->unwound};
    ctx->stage = 1;

    if (ctx->yield_before_throw) {
        if (FiberScheduler::yield_ms(ctx->wait_ms) != VISE_OK) {
            ctx->yield_ok = false;
            return;
        }
        ctx->stage = 2;
    }

    if (ctx->should_throw) {
        if (ctx->throw_std_exception)
            throw std::runtime_error("intentional fiber fault");
        throw 42;
    }

    ctx->reached_after_throw = true;
}

bool test_trampoline_exception_isolation_immediate()
{
    FiberScheduler scheduler;

    ThrowFiberContext std_fault{};
    std_fault.throw_std_exception = true;

    ThrowFiberContext int_fault{};
    int_fault.throw_std_exception = false;

    CancelTargetContext sibling{};

    vise_handle_t h_std{};
    vise_handle_t h_int{};
    vise_handle_t h_sibling{};
    CHECK(scheduler.spawn(throwing_fiber, &std_fault, &h_std) == VISE_OK);
    CHECK(scheduler.spawn(throwing_fiber, &int_fault, &h_int) == VISE_OK);
    CHECK(scheduler.spawn(yielding_target_fiber, &sibling, &h_sibling) == VISE_OK);
    CHECK(scheduler.active_count() == 3u);

    // Tick 1: both throwing fibers fault immediately and are isolated + reclaimed;
    // the sibling fiber still runs step 1 and yields normally.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(std_fault.stage == 1);
    CHECK(std_fault.unwound);
    CHECK(!std_fault.reached_after_throw);
    CHECK(int_fault.stage == 1);
    CHECK(int_fault.unwound);
    CHECK(!int_fault.reached_after_throw);
    CHECK(sibling.step == 1);
    CHECK(scheduler.active_count() == 1u);

    // Faulting fibers transitioned to finished and their handles are now stale.
    CHECK(scheduler.cancel(h_std) == VISE_ERR_NOT_FOUND);
    CHECK(scheduler.cancel(h_int) == VISE_ERR_NOT_FOUND);

    // Subsequent spawns reuse the reclaimed slots with bumped generations.
    int reused_std_runs = 0;
    int reused_int_runs = 0;
    vise_handle_t h_reused_std{};
    vise_handle_t h_reused_int{};
    CHECK(scheduler.spawn(oneshot_fiber, &reused_std_runs, &h_reused_std) == VISE_OK);
    CHECK(scheduler.spawn(oneshot_fiber, &reused_int_runs, &h_reused_int) == VISE_OK);
    CHECK(h_reused_std.id == h_std.id);
    CHECK(h_reused_std.generation == h_std.generation + 1u);
    CHECK(h_reused_int.id == h_int.id);
    CHECK(h_reused_int.generation == h_int.generation + 1u);
    CHECK(scheduler.active_count() == 3u);

    // Tick 2: sibling advances to step 2 and both reused-slot fibers execute cleanly.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(sibling.step == 2);
    CHECK(reused_std_runs == 1);
    CHECK(reused_int_runs == 1);
    CHECK(scheduler.active_count() == 1u);

    // Tick 3: sibling completes cleanly.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(sibling.step == 3);
    CHECK(scheduler.active_count() == 0u);
    return true;
}

bool test_trampoline_exception_isolation_after_yield()
{
    FiberScheduler scheduler;

    ThrowFiberContext std_fault{};
    std_fault.throw_std_exception = true;
    std_fault.yield_before_throw = true;
    std_fault.wait_ms = 0.0;

    ThrowFiberContext int_fault{};
    int_fault.throw_std_exception = false;
    int_fault.yield_before_throw = true;
    int_fault.wait_ms = 100.0;

    CancelTargetContext sibling{};

    vise_handle_t h_std{};
    vise_handle_t h_int{};
    vise_handle_t h_sibling{};
    CHECK(scheduler.spawn(throwing_fiber, &std_fault, &h_std) == VISE_OK);
    CHECK(scheduler.spawn(throwing_fiber, &int_fault, &h_int) == VISE_OK);
    CHECK(scheduler.spawn(yielding_target_fiber, &sibling, &h_sibling) == VISE_OK);
    CHECK(scheduler.active_count() == 3u);

    // Tick 1: all three fibers execute step 1 and yield.
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(std_fault.stage == 1);
    CHECK(!std_fault.unwound);
    CHECK(int_fault.stage == 1);
    CHECK(!int_fault.unwound);
    CHECK(sibling.step == 1);
    CHECK(scheduler.active_count() == 3u);

    // Tick 2 (0.05s = 50ms): std_fault resumes and throws std::runtime_error;
    // int_fault is still waiting (50ms remaining); sibling advances to step 2.
    CHECK(scheduler.tick(0.05) == VISE_OK);
    CHECK(std_fault.stage == 2);
    CHECK(std_fault.yield_ok);
    CHECK(std_fault.unwound);
    CHECK(!std_fault.reached_after_throw);
    CHECK(int_fault.stage == 1);
    CHECK(!int_fault.unwound);
    CHECK(sibling.step == 2);
    CHECK(scheduler.active_count() == 2u);
    CHECK(scheduler.cancel(h_std) == VISE_ERR_NOT_FOUND);

    // Tick 3 (0.05s = 50ms): int_fault wakes after 100ms total and throws int;
    // sibling completes step 3 cleanly.
    CHECK(scheduler.tick(0.05) == VISE_OK);
    CHECK(int_fault.stage == 2);
    CHECK(int_fault.yield_ok);
    CHECK(int_fault.unwound);
    CHECK(!int_fault.reached_after_throw);
    CHECK(sibling.step == 3);
    CHECK(scheduler.active_count() == 0u);
    CHECK(scheduler.cancel(h_int) == VISE_ERR_NOT_FOUND);

    // Reclaimed slots remain reusable after yield-then-throw isolation.
    int follow_up_runs = 0;
    vise_handle_t h_follow_up{};
    CHECK(scheduler.spawn(oneshot_fiber, &follow_up_runs, &h_follow_up) == VISE_OK);
    CHECK(h_follow_up.id == h_std.id);
    CHECK(h_follow_up.generation == h_std.generation + 1u);
    CHECK(scheduler.tick(0.0) == VISE_OK);
    CHECK(follow_up_runs == 1);
    CHECK(scheduler.active_count() == 0u);
    return true;
}


#else

void stub_fiber(void*)
{
}

bool test_unsupported_platform_stub()
{
    FiberScheduler scheduler;
    CHECK(scheduler.active_count() == 0u);

    CHECK(scheduler.spawn(stub_fiber, nullptr, nullptr) == VISE_ERR_INVALID_ARG);
    vise_handle_t handle{12u, 34u};
    CHECK(scheduler.spawn(nullptr, nullptr, &handle) == VISE_ERR_INVALID_ARG);
    CHECK(handle.id == 0u);
    CHECK(handle.generation == 0u);

    handle = vise_handle_t{12u, 34u};
    CHECK(scheduler.spawn(stub_fiber, nullptr, &handle) == VISE_ERR_NOT_SUPPORTED);
    CHECK(handle.id == 0u);
    CHECK(handle.generation == 0u);

    CHECK(scheduler.cancel(vise_handle_t{1u, 1u}) == VISE_ERR_NOT_SUPPORTED);
    CHECK(scheduler.tick(0.016) == VISE_ERR_NOT_SUPPORTED);
    CHECK(FiberScheduler::yield_ms(0.0) == VISE_ERR_NOT_SUPPORTED);
    scheduler.clear();
    CHECK(scheduler.active_count() == 0u);
    return true;
}

#endif

} // namespace

int main()
{
#if defined(_WIN32) || defined(__linux__)
    if (!test_multi_step_fibers_and_timed_wakeups())
        return 1;
    if (!test_completion_slot_reuse_and_generation())
        return 1;
    if (!test_mid_flight_cancel_other_and_self())
        return 1;
    if (!test_validation_and_capacity())
        return 1;
    if (!test_preexisting_host_fiber_preserved())
        return 1;
    if (!test_trampoline_exception_isolation_immediate())
        return 1;
    if (!test_trampoline_exception_isolation_after_yield())
        return 1;
#else
    if (!test_unsupported_platform_stub())
        return 1;
#endif

    std::puts("VISE fiber scheduler tests passed");
    return 0;
}
