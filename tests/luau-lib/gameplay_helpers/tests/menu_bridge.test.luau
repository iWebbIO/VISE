--!strict
local T = require("vise_test")
local MenuBridge = require("menu_bridge")

T.test("menu_bridge sanitizes ids/text, encodes json, and dispatches commands", function()
    T.equal(MenuBridge.sanitize_id("Hello World!"), "HelloWorld")
    T.equal(MenuBridge.sanitize_text("  hi \n there  ", 20), "hi  there")
    T.equal(MenuBridge.escape_json('a"b\\c'), 'a\\"b\\\\c')

    local bridge = MenuBridge.new()
    local page = bridge:add_menu("test_mod", "Test Mod", "Desc")
    local fired = 0
    local toggle_val = false
    page:add_action("act_one", "Action One", "Desc", function()
        fired += 1
    end)
    page:add_toggle("tog_one", "Toggle One", "Desc", false, function(v)
        toggle_val = v
    end)
    T.equal(bridge:is_dirty(), true)
    local json_str = bridge:to_json()
    T.expect(json_str):to_contain("act_one"):to_contain("tog_one")

    local parsed = MenuBridge.parse_command('{"seq":1,"menu_id":"test_mod","item_id":"act_one","type":"action"}')
    T.expect(parsed):to_be_truthy()
    bridge:dispatch_command_json('{"seq":1,"menu_id":"test_mod","item_id":"act_one","type":"action"}')
    T.equal(fired, 1)

    bridge:dispatch_command_json('{"seq":2,"menu_id":"test_mod","item_id":"tog_one","type":"toggle","value":true}')
    T.equal(toggle_val, true)
    T.equal(page:get_toggle("tog_one"), true)
    page:set_toggle("tog_one", false)
    T.equal(page:get_toggle("tog_one"), false)
end)
