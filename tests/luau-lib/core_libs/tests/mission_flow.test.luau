--!strict
local T = require("vise_test")
local MissionFlow = require("mission_flow")

T.test("runs multi-stage transitions and LIFO cleanup on complete", function()
    local order: { string } = {}
    local completed_payout = 0

    local job = MissionFlow.new("test_delivery", {
        on_complete = function(summary: any)
            completed_payout = summary and summary.payout or 0
        end,
    })

    job:state("approach", {
        on_enter = function(ctx: any)
            table.insert(order, "enter_approach")
            ctx:track_cleanup(function()
                table.insert(order, "cleanup_first")
            end)
            ctx:track_cleanup(function()
                table.insert(order, "cleanup_second")
            end)
        end,
        on_tick = function(ctx: any)
            if ctx:elapsed_ms() >= 100 then
                ctx:transition("handoff")
            end
        end,
        on_exit = function()
            table.insert(order, "exit_approach")
        end,
    })

    job:state("handoff", {
        on_enter = function()
            table.insert(order, "enter_handoff")
        end,
        on_tick = function(ctx: any)
            if ctx:elapsed_ms() >= 50 then
                ctx:complete({ payout = 500 })
            end
        end,
        on_exit = function()
            table.insert(order, "exit_handoff")
        end,
    })

    job:start("approach")
    job:tick(0.06)
    job:tick(0.06)
    job:tick(0.06)

    T.equal(completed_payout, 500)
    T.equal(order, {
        "enter_approach",
        "exit_approach",
        "enter_handoff",
        "exit_handoff",
        "cleanup_second",
        "cleanup_first",
    })
end)

T.test("fails stage when timeout expires and runs cleanup", function()
    local fail_reason = ""
    local cleaned = false

    local job = MissionFlow.new("timed_job", {
        on_fail = function(reason: string)
            fail_reason = reason
        end,
    })

    job:state("wait_stage", {
        on_enter = function(ctx: any)
            ctx:timeout(200, "Stage timed out")
            ctx:track_cleanup(function()
                cleaned = true
            end)
        end,
        on_tick = function() end,
    })

    job:start("wait_stage")
    job:tick(0.15)
    T.equal(fail_reason, "")
    job:tick(0.10)
    T.equal(fail_reason, "Stage timed out")
    T.equal(cleaned, true)
end)
