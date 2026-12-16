--!strict
local T = require("vise_test")
local GameUI = require("game_ui")

T.test("game_ui exposes notice, hint, menu, ask, and page APIs cleanly", function()
    T.equal(type(GameUI.notice), "function")
    T.equal(type(GameUI.hint), "function")
    T.equal(type(GameUI.menu), "function")
    T.equal(type(GameUI.ask), "function")
    T.equal(type(GameUI.page), "function")

    local id, err = GameUI.notice("info", "Hello", "Offline notice")
    if id ~= nil then
        T.equal(type(id), "number")
    else
        T.equal(type(err), "string")
    end
    GameUI.close_menu()
    T.equal(GameUI.is_menu_open(), false)
end)
