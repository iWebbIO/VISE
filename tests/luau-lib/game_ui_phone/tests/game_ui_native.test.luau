--!strict
local T = require("vise_test")
local GameUINative = require("game_ui_native")

T.test("game_ui_native returns nil when bridge is missing or offline", function()
    T.equal(GameUINative.provider_from(nil), nil)
    T.equal(GameUINative.provider_from({}), nil)
    T.equal(GameUINative.provider_from({ available = function() return false end }), nil)
end)
