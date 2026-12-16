--!strict
local T = require("vise_test")
local Alert = require("ui_kit_alert")
local World = require("ui_kit_world")

T.test("ui_kit_alert creates modal alert and runs open/update/draw/close", function()
    local a = Alert.new({
        title = "Confirm",
        body = "Proceed with action?",
        buttons = { { label = "Yes" }, { label = "No" } },
    })
    a:open()
    a:update(0.016)
    a:draw(true)
    a:close()
end)

T.test("ui_kit_world notify, band, list, and tick run cleanly offline", function()
    World.notify("Saved!", { seconds = 1.0 })
    local b = World.band({ title = "Zone", subtitle = "Ocean Beach" })
    T.equal(type(b), "boolean")
    local l = World.list({ title = "Objectives", items = { "Reach point A" } })
    T.equal(type(l), "boolean")
    World.tick()
end)
