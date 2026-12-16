--!strict
local T = require("vise_test")
local Page = require("ui_kit_page")
local Pause = require("ui_kit_pause")

T.test("ui_kit_page creates tabbed page, switches tabs, and opens/closes", function()
    local p = Page.new({ title = "Garage" })
    p:add_tab({ name = "Cars", rows = {} })
    p:add_tab({ name = "Bikes", rows = {} })
    T.equal(#p:list(), 0)
    p:set_tab(2)
    p:open()
    p:update(0.016)
    p:draw(true)
    p:close()
end)

T.test("ui_kit_pause manages rows, values, and open/close lifecycle", function()
    local pm = Pause.new({
        title = "Settings",
        rows = {
            Pause.row({ id = "vol", kind = "slider", label = "Volume", min = 0, max = 10, value = 5 }),
            Pause.row({ id = "mute", kind = "toggle", label = "Mute", value = false }),
        },
    })
    T.equal(pm:value("vol"), 5)
    T.equal(pm:value("mute"), false)
    pm:clear()
    T.equal(pm:get("vol"), nil)
end)
