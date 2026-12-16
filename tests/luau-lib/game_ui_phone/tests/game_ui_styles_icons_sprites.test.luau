--!strict
local T = require("vise_test")
local Styles = require("game_ui_styles")
local Icons = require("game_ui_icons")
local Sprites = require("game_ui_sprites")

T.test("game_ui_styles, icons, and sprites export populated lookup tables", function()
    T.equal(type(Styles), "table")
    T.equal(type(Icons), "table")
    T.equal(type(Sprites), "table")
    T.expect(next(Styles)):to_be_truthy()
    T.expect(next(Icons)):to_be_truthy()
    T.expect(next(Sprites)):to_be_truthy()
end)
