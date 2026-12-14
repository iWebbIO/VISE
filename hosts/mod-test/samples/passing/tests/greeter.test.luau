--!strict
local T = require("vise_test")

T.test("greets by name", function()
    vise.events.emit("greeter:hello", { name = "Lucia" })
    T.logged("hello Lucia")
    T.equal(T.log_count("hello"), 1)
end)

T.test("warps the player with a faked handle", function()
    T.fake("PLAYER::PLAYER_PED_ID", "h", 7)
    vise.events.emit("greeter:warp")
    local calls = T.calls("ENTITY::SET_ENTITY_COORDS", "h,v3,b,b,b,b")
    T.equal(#calls, 1)
    T.equal(calls[1][1], 7)
    T.near(calls[1][2].x, 10)
    T.near(calls[1][2].z, 30)
    T.equal(calls[1][6], true)
end)

T.test("reports where the player is once a second", function()
    T.equal(T.log_count("player at"), 0, "nobody exists until faked")
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)
    T.fake("ENTITY::GET_ENTITY_COORDS", "v3", { 1.5, -2, 30 })
    T.wait(1500)
    T.logged("player at 1.5 -2.0 30.0 (greeted 1)")
    T.equal(T.handle(7), vise.native.call("PLAYER::PLAYER_PED_ID", "->h"))
end)

T.test("VISE's own natives answer offline and can be faked", function()
    vise.events.emit("greeter:sign")
    T.logged("sign refused")
    T.fake("VISE::_SET_TEXT_LABEL", "b", true)
    vise.events.emit("greeter:sign")
    T.logged("sign shown")
    local calls = T.calls("VISE::_SET_TEXT_LABEL", "u32,str")
    T.equal(#calls, 2)
    T.equal(calls[2][1], vise.joaat("GREETER_SIGN"))
    T.equal(calls[2][2], "Welcome", "a string argument is captured as text")
end)

T.test("compares tables by what they hold", function()
    local cycle = { 1 }
    cycle.self = cycle
    local same = { 1 }
    same.self = same
    T.equal({ 1, 2, { x = 3, tags = { "a" } } }, { 1, 2, { x = 3, tags = { "a" } } })
    T.equal(cycle, same)
end)
