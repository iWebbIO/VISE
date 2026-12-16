--!strict
local T = require("vise_test")
local PhoneApp = require("phone_app")

T.test("phone_app canvas pixel drawing and lifecycle handle offline overlay safely", function()
    local canvas = PhoneApp.create_canvas(16, 16)
    if canvas ~= nil then
        T.equal(canvas:is_valid(), true)
        canvas:clear(10, 20, 30, 255)
        canvas:set_pixel(4, 5, 255, 0, 0, 255)
        canvas:fill_rect(1, 1, 4, 4, 0, 255, 0, 255)
        canvas:present()
        canvas:destroy()
        T.equal(canvas:is_valid(), false)
    else
        T.equal(PhoneApp.create_canvas(0, 16), nil)
    end
end)

T.test("phone_app screen_pixels, calibrate, and create_app state navigation", function()
    PhoneApp.calibrate(100, 200, 300, 500)
    local rect = PhoneApp.screen_pixels()
    T.equal(type(rect.x), "number")
    T.equal(type(rect.y), "number")
    T.truthy(rect.w > 0)
    T.truthy(rect.h > 0)

    local activated = 0
    local app = PhoneApp.create_app({
        title = "TestApp",
        rows = {
            { label = "One", on_select = function() activated += 1 end },
            { label = "Two" },
        },
    })
    app:move_selection(1)
    app:move_selection(-1)
    app:activate_selected()
    T.equal(activated, 1)
    app:draw()
end)
