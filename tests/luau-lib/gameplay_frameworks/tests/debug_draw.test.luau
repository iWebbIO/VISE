--!strict
local T = require("vise_test")
local DebugDraw = require("debug_draw")

T.test("debug_draw toggles enabled state, records watches, and draws primitives", function()
    DebugDraw.clear()
    DebugDraw.set_enabled(true)
    T.equal(DebugDraw.enabled(), true)

    DebugDraw.line({ 0, 0, 0 }, { 10, 0, 0 })
    DebugDraw.box({ 0, 0, 0 }, 2.0, { heading = 0.0 })
    DebugDraw.sphere({ 1, 2, 3 }, 1.5)
    DebugDraw.point({ 4, 5, 6 }, { size = 0.5 })
    DebugDraw.text({ 4, 5, 7 }, "hello", { lift = 0.5 })

    DebugDraw.watch("speed", 42)
    DebugDraw.unwatch("speed")

    DebugDraw.set_enabled(false)
    T.equal(DebugDraw.enabled(), false)
    DebugDraw.line({ 0, 0, 0 }, { 1, 1, 1 })
    DebugDraw.clear()
    DebugDraw.set_enabled(true)
end)
