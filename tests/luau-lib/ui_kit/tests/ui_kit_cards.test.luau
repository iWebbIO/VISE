--!strict
local T = require("vise_test")
local Cards = require("ui_kit_cards")

T.test("ui_kit_cards identifies tab kinds and builds filter rows", function()
    T.equal(type(Cards.kind({})), "string")
    Cards.bar({ "All", "Cars", "Bikes" }, 1)
    local rows = Cards.filter_rows({ filters = { "All", "Cars" }, filter = 1, cards = { { name = "Infernus", tag = "Cars" } } })
    T.equal(type(rows), "table")
end)
