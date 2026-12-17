--!strict
local T = require("vise_test")
local MissionFlow = require("mission_flow")

T.test("mission_flow transitions states, tracks timeout, and cleans up resources", function()
    local events: { string } = {}
    local cleaned = false

    local flow = MissionFlow.new("test_mission")
    flow:state("start", {
        on_enter = function()
            table.insert(events, "enter:start")
        end,
        on_exit = function()
            table.insert(events, "exit:start")
        end,
    })
    flow:state("active", {
        on_enter = function()
            table.insert(events, "enter:active")
        end,
    })

    local ctx = flow:context()
    ctx:track_cleanup(function()
        cleaned = true
    end)
    flow:start("start")
    flow:transition("active")
    ctx:timeout(5000, "time_up")
    T.truthy((ctx:remaining_ms() or 0) > 0)
    ctx:clear_timeout()
    T.equal(ctx:remaining_ms(), nil)

    flow:complete("done")
    T.equal(cleaned, true)
    T.equal(#events, 3)
    T.equal(events[1], "enter:start")
    T.equal(events[2], "exit:start")
    T.equal(events[3], "enter:active")
end)

T.test("mission_flow fail and abort run cleanup hooks", function()
    local cleaned = 0
    local f1 = MissionFlow.new("fail_flow")
    f1:state("init", {})
    f1:context():track_cleanup(function() cleaned += 1 end)
    f1:start("init")
    f1:fail("boom")
    T.equal(cleaned, 1)

    local f2 = MissionFlow.new("abort_flow")
    f2:state("init", {})
    f2:context():track_cleanup(function() cleaned += 1 end)
    f2:start("init")
    f2:abort("cancelled")
    T.equal(cleaned, 2)
end)
