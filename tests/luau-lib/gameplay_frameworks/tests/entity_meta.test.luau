--!strict
local T = require("vise_test")
local EntityMeta = require("entity_meta")

T.test("entity_meta scoped CRUD, filtering, stable ids, and pruning", function()
    local store = EntityMeta.scope("test_scope")
    store:clear_all()
    T.equal(store:count(), 0)

    local e1 = T.handle(1001)
    local e2 = T.handle(1002)
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)

    store:set(e1, "role", "guard")
    store:patch(e1, { hp = 100, alert = false })
    store:set(e2, "role", "civilian")

    T.equal(store:get(e1, "role"), "guard")
    T.equal(store:get(e1, "hp"), 100)
    T.equal(store:get(e1, "missing", "fallback"), "fallback")
    T.equal(store:has(e1, "role"), true)
    T.equal(store:has(e1, "missing"), false)
    T.equal(store:count(), 2)

    local guards = store:entities("role", "guard")
    T.equal(#guards, 1)
    T.equal(guards[1], e1)

    store:bind_id(e1, "hq_guard_1")
    T.equal(store:entity_for_id("hq_guard_1"), e1)
    store:forget_id("hq_guard_1")
    T.equal(store:entity_for_id("hq_guard_1"), nil)

    local pruned_reason = nil
    store:on_prune(function(_ent, _data, reason)
        pruned_reason = reason
    end)
    store:clear_entity(e1, "manual")
    T.equal(pruned_reason, "manual")
    T.equal(store:count(), 1)

    store:delete(e2, "role")
    T.equal(store:has(e2, "role"), false)
    store:clear_all()
    T.equal(store:count(), 0)
end)
