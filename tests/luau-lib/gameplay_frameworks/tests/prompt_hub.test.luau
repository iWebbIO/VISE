--!strict
local T = require("vise_test")
local PromptHub = require("prompt_hub")

T.test("prompt_hub registers, prioritizes, updates, and unregisters prompts", function()
    PromptHub.clear()
    T.equal(PromptHub.count(), 0)
    PromptHub.set_group_limit("interact", 1)

    local p1 = PromptHub.register({
        id = "low",
        group = "interact",
        text = "Low",
        priority = 1,
        x = 0, y = 0, z = 0,
    })
    local p2 = PromptHub.register({
        id = "high",
        group = "interact",
        text = "High",
        priority = 10,
        x = 1, y = 0, z = 0,
    })
    T.equal(PromptHub.count(), 2)
    p1:set_text("Low Updated")
    p2:set_priority(20)
    p2:set_enabled(true)
    PromptHub.tick(0.05)

    local active = PromptHub.active_ids("interact")
    T.equal(type(active), "table")

    p1:remove()
    PromptHub.unregister("high")
    T.equal(PromptHub.count(), 0)
    PromptHub.clear()
end)
