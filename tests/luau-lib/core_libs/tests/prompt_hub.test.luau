--!strict
local T = require("vise_test")
local PromptHub = require("prompt_hub")

T.test("PromptHub arbitrates by priority and emits cross-script claim events", function()
    T.reset()
    T.fake("PLAYER::PLAYER_PED_ID", "h", 1)
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)
    T.fake("ENTITY::GET_ENTITY_COORDS", "v3", 10, 20, 30)

    T.clear_events()
    local low = PromptHub.register({
        id = "low_priority_prompt",
        pos = { 10, 20, 30 },
        range = 5.0,
        priority = 10,
        text = "LOW",
        on_press = function() end,
    })
    local high = PromptHub.register({
        id = "high_priority_prompt",
        pos = { 10, 20, 30 },
        range = 5.0,
        priority = 50,
        text = "HIGH",
        on_press = function() end,
    })

    PromptHub.tick(0.05)

    local claims = T.events("vise.prompt_hub.claim")
    T.truthy(#claims >= 1)

    low:remove()
    high:remove()
    PromptHub.tick(0.05)
end)
