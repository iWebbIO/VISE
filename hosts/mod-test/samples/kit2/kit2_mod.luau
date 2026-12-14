--!strict
-- Sample mod exercising Mod Test Kit 2.0 primitives: str/buf capture, out-buffer
-- native writes, sequenced polling, event emission, hot-reload state, and storage.

local state = vise.hot.take() or { reloads = 0, loads = 0 }
state.loads += 1

vise.hot.keep(function()
    return { loads = state.loads, reloads = state.reloads + 1 }
end)

vise.on_unload(function()
    vise.events.emit("kit2:unloaded", { reloads = state.reloads + 1 })
end)

vise.events.on("kit2:ping", function(payload: any)
    local msg = if type(payload) == "table" and payload.msg then tostring(payload.msg) else "hi"
    vise.native.call("VISE::_SET_TEXT_LABEL", "u32,str->b", vise.joaat("KIT2_MSG"), msg)

    local buf = buffer.create(8)
    buffer.writeu8(buf, 0, 0xDE)
    buffer.writeu8(buf, 1, 0xAD)
    buffer.writeu8(buf, 2, 0xBE)
    buffer.writeu8(buf, 3, 0xEF)
    vise.native.call("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", "v3,buf,buf->b", 10, 20, 30, buf, buffer.create(12))
    local ground_z = buffer.readf32(buf, 0)
    vise.events.emit("kit2:pong", { msg = msg, ground_z = ground_z, loads = state.loads, reloads = state.reloads })
end)

vise.events.on("kit2:poll_model", function()
    local ready = vise.native.call("STREAMING::HAS_MODEL_LOADED", "u64->b", 0x1234)
    vise.events.emit("kit2:model_status", { ready = ready })
end)

vise.events.on("kit2:save", function(payload: any)
    local val = if type(payload) == "table" then payload.value else nil
    vise.storage.set("saved_value", val)
end)

vise.events.on("kit2:load", function()
    local v = vise.storage.get("saved_value")
    vise.events.emit("kit2:loaded_storage", { value = v })
end)
