--!strict
local T = require("vise_test")
local NpcDirector = require("npc_director")

T.test("Director.spawn_async streams model with fake_seq, spawns ped, and cleans up", function()
    T.reset()
    T.fake("STREAMING::IS_MODEL_VALID", "b", true)
    T.fake_seq("STREAMING::HAS_MODEL_LOADED", "b", { false, true })
    T.fake("VISE::_CREATE_PED", "b", true)
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)

    local spawned_handle = T.handle(77)
    local model_hex = "0x0000000012345678" -- vise-validate: model-hash
    T.fake("ENTITY::GET_ENTITY_MODEL", "u64", 0x12345678)

    local created_seen = false
    local cast = NpcDirector.Director.new({ default_cleanup_mode = "delete" })
    local got_ped: any = nil
    local got_err: any = nil

    cast:spawn_async({
        model = model_hex,
        x = 10,
        y = 20,
        z = 30,
        heading = 0.5,
        snap_ground = false,
        behavior = "none",
        async_candidates = function()
            if created_seen then
                return { spawned_handle }
            end
            return {}
        end,
    }, function(ped: any, err: any)
        got_ped = ped
        got_err = err
    end)

    -- Tick 1: model still loading (fake_seq returns false)
    cast:tick(0.05)
    T.equal(got_ped, nil)

    -- Tick 2: model loaded (fake_seq returns true), VISE::_CREATE_PED runs
    cast:tick(0.05)
    local create_calls = T.calls("VISE::_CREATE_PED")
    T.equal(#create_calls, 1)
    created_seen = true

    -- Tick 3: async_candidates adopts the newly spawned handle
    cast:tick(0.05)
    T.equal(got_err, nil)
    T.equal(got_ped, spawned_handle)

    cast:cleanup("delete")
    local deletes = T.calls("PED::DELETE_PED")
    T.truthy(#deletes >= 1)
end)
