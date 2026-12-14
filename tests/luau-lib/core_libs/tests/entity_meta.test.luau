--!strict
local T = require("vise_test")
local EntityMeta = require("entity_meta")

T.test("EntityMeta scopes track metadata, prune despawned handles, and persist via bind_id", function()
    local alive = true
    local now_s = 10.0
    EntityMeta.hooks.entity_exists = function()
        return alive
    end
    EntityMeta.hooks.entity_dead = function()
        return false
    end
    EntityMeta.hooks.clock = function()
        return now_s
    end

    local fuel = EntityMeta.scope("fuel_test", {
        prune_interval_s = 0.5,
        prune_dead = false,
        auto_save = false,
    })

    local pruned_reason = ""
    fuel:on_prune(function(_ent: any, _data: any, reason: string)
        pruned_reason = reason
    end)

    local veh = T.handle(99)
    T.equal(fuel:bind_id(veh, "personal_car"), true)
    T.equal(fuel:patch(veh, { liters = 42.5, grade = "premium" }), true)

    T.near(fuel:get(veh, "liters"), 42.5)
    T.equal(fuel:get(veh, "grade"), "premium")

    T.equal(fuel:save(), true)

    -- Verify persisted snapshot restores onto a fresh handle after reload.
    local reloaded = EntityMeta.scope("fuel_test_reload", {
        storage_key = fuel.storage_key,
        prune_interval_s = 0.5,
        prune_dead = false,
        auto_save = false,
    })
    reloaded:load()
    local veh2 = T.handle(100)
    T.equal(reloaded:bind_id(veh2, "personal_car"), true)
    T.near(reloaded:get(veh2, "liters"), 42.5)
    T.equal(reloaded:get(veh2, "grade"), "premium")

    -- Despawn the entity and advance clock past prune_interval_s.
    alive = false
    now_s = 11.0
    EntityMeta.tick(1.0)
    T.equal(pruned_reason, "despawned")
    T.equal(fuel:get(veh, "liters"), nil)
end)
