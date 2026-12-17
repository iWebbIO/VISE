--!strict
local T = require("vise_test")
local NpcDirector = require("npc_director")

T.test("npc_director resolves hashes and tracks peds by tag", function()
    local h1 = NpcDirector.resolve_model_hash("a_m_y_beach_01")
    local h2 = NpcDirector.resolve_model_hash("A_M_Y_BEACH_01")
    T.equal(h1, h2)
    T.expect(h1):to_be_truthy()

    local dir = NpcDirector.Director.new()
    T.equal(dir:count(), 0)
    T.equal(dir:pending_count(), 0)

    local ped1 = T.handle(2001)
    local ped2 = T.handle(2002)
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)
    T.fake("ENTITY::IS_ENTITY_DEAD", "b", false)

    dir:track(ped1, "guard")
    dir:track(ped2, "vip")
    T.equal(dir:count(), 2)
    T.equal(#dir:peds("guard"), 1)
    T.equal(#dir:peds("vip"), 1)

    dir:untrack(ped1)
    T.equal(dir:count(), 1)
    dir:tick(0.05)
    T.equal(dir:count(), 1)
end)
