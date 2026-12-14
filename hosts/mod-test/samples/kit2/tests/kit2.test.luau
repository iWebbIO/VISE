--!strict
local T = require("vise_test")

T.test("captures str and buf arguments and applies fake_out_buf", function()
    T.fake("VISE::_SET_TEXT_LABEL", "b", true)
    T.fake("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", "b", true)
    T.fake_out_buf("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", 3, "f32", 42.25)

    T.clear_events()
    vise.events.emit("kit2:ping", { msg = "Leonida" })

    local label_calls = T.calls("VISE::_SET_TEXT_LABEL", "u32,str")
    T.equal(#label_calls, 1)
    T.equal(label_calls[1][2], "Leonida")

    local ground_calls = T.calls("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", "v3,buf:4,buf:4")
    T.equal(#ground_calls, 1)
    T.equal(ground_calls[1][2], { 0xDE, 0xAD, 0xBE, 0xEF })

    local pongs = T.events("kit2:pong")
    T.equal(#pongs, 1)
    T.equal(pongs[1].payload.msg, "Leonida")
    T.near(pongs[1].payload.ground_z, 42.25)
end)

T.test("fake_seq returns scripted values per call and clamps to last", function()
    T.fake_seq("STREAMING::HAS_MODEL_LOADED", "b", { false, false, true })
    T.clear_events()
    vise.events.emit("kit2:poll_model")
    vise.events.emit("kit2:poll_model")
    vise.events.emit("kit2:poll_model")
    vise.events.emit("kit2:poll_model")

    local evs = T.events("kit2:model_status")
    T.equal(#evs, 4)
    T.equal(evs[1].payload.ready, false)
    T.equal(evs[2].payload.ready, false)
    T.equal(evs[3].payload.ready, true)
    T.equal(evs[4].payload.ready, true)
end)

T.test("reload triggers on_unload and preserves vise.hot state", function()
    T.clear_events()
    local count = T.reload("kit2_mod")
    T.equal(count, 1)

    local unloads = T.events("kit2:unloaded")
    T.equal(#unloads, 1)
    T.equal(unloads[1].payload.reloads, 1)

    T.clear_events()
    vise.events.emit("kit2:ping", { msg = "after_reload" })
    local pongs = T.events("kit2:pong")
    T.equal(#pongs, 1)
    T.equal(pongs[1].payload.loads, 2)
    T.equal(pongs[1].payload.reloads, 1)
end)

T.test("storage_seed and storage_read inspect persistent storage", function()
    T.storage_seed("kit2_mod", { saved_value = "seeded_ok" })
    T.reload("kit2_mod")

    T.clear_events()
    vise.events.emit("kit2:load")
    local loaded = T.events("kit2:loaded_storage")
    T.equal(#loaded, 1)
    T.equal(loaded[1].payload.value, "seeded_ok")

    vise.events.emit("kit2:save", { value = "written_by_mod" })
    local data, exists = T.storage_read("kit2_mod")
    T.equal(exists, true)
    T.equal(data.saved_value, "written_by_mod")
end)
