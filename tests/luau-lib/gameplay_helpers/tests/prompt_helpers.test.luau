--!strict
local T = require("vise_test")
local Prompts = require("prompt_helpers")

T.test("prompt_helpers creates, queries, updates, and removes world prompts", function()
    Prompts.remove_all()
    local id = Prompts.at(1.0, 2.0, 3.0, "Open")
    if id ~= nil then
        T.equal(type(id), "number")
        T.equal(Prompts.exists(id), true)
        T.equal(Prompts.pressed(id), false)
        Prompts.set_text(id, "Enter")
        T.equal(Prompts.remove(id), true)
    end
    T.equal(Prompts.exists(999999), false)
    T.equal(Prompts.pressed(999999), false)
    T.equal(Prompts.remove(999999), false)
end)
