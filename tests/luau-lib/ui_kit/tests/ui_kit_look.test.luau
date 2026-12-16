--!strict
local T = require("vise_test")
local Look = require("ui_kit_look")

T.test("ui_kit_look density switching updates compact mode cleanly", function()
    Look.set_density("compact")
    T.equal(Look.is_compact(), true)
    T.equal(Look.density(), "compact")

    Look.set_density("normal")
    T.equal(Look.is_compact(), false)
    T.equal(Look.density(), "normal")
end)
