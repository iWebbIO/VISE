--!strict
local T = require("vise_test")
local Draw = require("ui_kit_draw")

T.test("ui_kit_draw screen dimensions, frame lifecycle, and draw primitives", function()
    Draw.set_screen(1920, 1080)
    T.equal(Draw.width(), 1920)
    T.equal(Draw.height(), 1080)
    T.equal(type(Draw.full()), "boolean")

    Draw.begin_frame(0.016)
    Draw.set_alpha(0.75)
    Draw.rect(10, 20, 100, 40)
    Draw.round_rect(10, 70, 100, 40, 6)
    Draw.line(0, 0, 100, 100, 2)
    Draw.frame(5, 5, 50, 50, 1)
    Draw.end_frame()
    T.equal(type(Draw.backend()), "string")
end)
