--!strict
local T = require("vise_test")
local inspect = require("debug_inspect")

T.test("debug_inspect.probe_native rejects invalid names and handles unavailable/ok/error", function()
    local bad = inspect.probe_native("")
    T.equal(bad.ok, false)
    T.equal(#bad.results, 0)
    T.equal(bad.error, "native name must be a non-empty string")

    local orig_native = vise.native
    vise.native = {
        available = function()
            return true
        end,
        handle_valid = function(h)
            return h ~= nil and h ~= 0
        end,
        call = function(name, ...)
            if name == "OK::NATIVE" then
                return 42, "hi"
            end
            error("boom")
        end,
    }

    local ok_res = inspect.probe_native("OK::NATIVE", 1, 2)
    T.equal(ok_res.ok, true)
    T.equal(ok_res.results[1], 42)
    T.equal(ok_res.results[2], "hi")
    T.equal(ok_res.error, "")

    local err_res = inspect.probe_native("BAD::NATIVE")
    T.equal(err_res.ok, false)
    T.equal(#err_res.results, 0)
    T.truthy(string.find(err_res.error, "boom", 1, true) ~= nil)

    vise.native = orig_native
end)

T.test("debug_inspect.player reports snapshot and unavailable states", function()
    local orig_native = vise.native

    vise.native = {
        available = function()
            return false
        end,
        handle_valid = function(_h)
            return false
        end,
        call = function(_name, ...)
            return nil
        end,
    }
    local unavail = inspect.player()
    T.equal(unavail.ok, false)
    T.equal(unavail.natives_available, false)

    vise.native = {
        available = function()
            return true
        end,
        handle_valid = function(h)
            return h ~= nil and h ~= 0
        end,
        call = function(name, _sig, ...)
            if name == "PLAYER::PLAYER_PED_ID" then
                return 0x100
            elseif name == "ENTITY::DOES_ENTITY_EXIST" then
                return true
            elseif name == "ENTITY::GET_ENTITY_COORDS" then
                return 10.5, -20.25, 3.0
            elseif name == "ENTITY::GET_ENTITY_HEADING" then
                return 90.0
            elseif name == "ENTITY::GET_ENTITY_MODEL" then
                return 123456
            elseif name == "ENTITY::GET_ENTITY_HEALTH" then
                return 200
            elseif name == "ENTITY::GET_ENTITY_MAX_HEALTH" then
                return 250
            elseif name == "PED::IS_PED_IN_ANY_VEHICLE" then
                return true
            elseif name == "PED::GET_VEHICLE_PED_IS_USING" then
                return 0x200
            elseif name == "PLAYER::GET_PLAYER_WANTED_LEVEL" then
                return 2
            elseif name == "ENTITY::IS_ENTITY_DEAD" then
                return false
            end
            return nil
        end,
    }

    local snap = inspect.player()
    T.equal(snap.ok, true)
    T.equal(snap.ped, "0x100")
    T.equal(snap.exists, true)
    T.equal(snap.coords.x, 10.5)
    T.equal(snap.coords.y, -20.25)
    T.equal(snap.coords.z, 3.0)
    T.equal(snap.heading, 90.0)
    T.equal(snap.model, 123456)
    T.equal(snap.health, 200)
    T.equal(snap.max_health, 250)
    T.equal(snap.in_vehicle, true)
    T.equal(snap.vehicle, "0x200")
    T.equal(snap.wanted_level, 2)
    T.equal(snap.alive, true)

    vise.native = orig_native
end)

T.test("debug_inspect.anim and env summarize runtime capabilities", function()
    local orig_anim = (vise :: any).anim
    local orig_native = vise.native

    vise.native = {
        available = function()
            return true
        end,
        handle_valid = function(h)
            return h == 0x100
        end,
        call = function(name, ...)
            if name == "PLAYER::PLAYER_PED_ID" then
                return 0x100
            end
            return nil
        end,
    }

    ;(vise :: any).anim = {
        hash = function(s)
            return if s == "custom_dict" then 0xABCD else 0x1234
        end,
        dict_exists = function(_d)
            return true
        end,
        has_dict_loaded = function(_d)
            return true
        end,
        is_playing = function(_ped, _d, _c)
            return true
        end,
        list_custom = function()
            return { { name = "custom_dict", hash32 = 0xABCD } }
        end,
        pose = {
            is_available = function()
                return true
            end,
        },
    }

    local a = inspect.anim("custom_dict", "wave")
    T.equal(a.ok, true)
    T.equal(a.dict_hash, 0xABCD)
    T.equal(a.clip_hash, 0x1234)
    T.equal(a.dict_exists, true)
    T.equal(a.has_dict_loaded, true)
    T.equal(a.is_playing, true)
    T.equal(a.pose_available, true)
    T.equal(a.custom_pack_count, 1)
    T.equal(a.custom_match.name, "custom_dict")

    local e = inspect.env()
    T.equal(e.ok, true)
    T.equal(e.natives_available, true)
    T.equal(e.pose_available, true)
    T.equal(e.custom_anim_packs, 1)
    T.truthy(type(e.build) == "string" and #e.build > 0)

    ;(vise :: any).anim = orig_anim
    vise.native = orig_native
end)
