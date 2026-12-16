--!strict
local T = require("vise_test")
local ListMenu = require("list_menu_helpers")

T.test("list_menu_helpers handles open, enabled state, and close safely", function()
    ListMenu.close()
    T.equal(ListMenu.is_open(), false)

    ListMenu.open({
        { label = "First" },
        { label = "Second", enabled = false },
    }, { title = "Test Menu" })

    T.equal(type(ListMenu.is_open()), "boolean")
    ListMenu.set_enabled(2, true)
    T.equal(type(ListMenu.is_enabled(2)), "boolean")
    T.equal(type(ListMenu.highlighted()), "number")

    ListMenu.close()
    T.equal(ListMenu.is_open(), false)
end)
