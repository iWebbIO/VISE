--!strict
local T = require("vise_test")
local SpawnHooks = require("spawn_hooks")

T.test("spawn_hooks resolves model hashes and checks availability", function()
    local h1 = SpawnHooks.resolve_hash("adder")
    local h2 = SpawnHooks.resolve_hash("ADDER")
    T.equal(h1, h2)
    T.equal(SpawnHooks.resolve_hash(12345), "0x0000000000003039") -- vise-validate: model-hash
    T.equal(type(SpawnHooks.available()), "boolean")
    T.equal(type(SpawnHooks.is_enabled()), "boolean")
end)

T.test("spawn_hooks clear and remove handle invalid tokens safely", function()
    SpawnHooks.clear()
    T.equal(SpawnHooks.remove(999999), false)
end)
