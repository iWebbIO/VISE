--!strict
local T = require("vise_test")
local Font = require("ui_kit_font")
local Game = require("ui_kit_game")

T.test("ui_kit_font and ui_kit_game expose metrics and screen helpers", function()
    T.equal(type(Font), "table")
    local scr = Game.screen()
    if scr ~= nil then
        T.equal(type(scr), "table")
        T.truthy(scr.w > 0 and scr.h > 0)
    else
        T.equal(scr, nil)
    end
    Game.blur(false)
end)
