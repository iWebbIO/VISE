--!strict
local T = require("vise_test")
local M = require("math_helpers")

T.test("math_helpers scalar operations clamp, lerp, inv_lerp, remap, smoothstep", function()
    T.equal(M.clamp(15, 0, 10), 10)
    T.equal(M.clamp(-5, 0, 10), 0)
    T.equal(M.clamp(5, 0, 10), 5)

    T.near(M.lerp(10, 20, 0.25), 12.5)
    T.near(M.inv_lerp(10, 20, 12.5), 0.25)
    T.equal(M.inv_lerp(10, 10, 10), 0)

    T.near(M.remap(5, 0, 10, 100, 200), 150)
    T.near(M.remap(15, 0, 10, 100, 200, true), 200)
    T.near(M.remap(15, 0, 10, 100, 200, false), 250)

    T.near(M.smoothstep(0, 1, 0), 0)
    T.near(M.smoothstep(0, 1, 0.5), 0.5)
    T.near(M.smoothstep(0, 1, 1), 1)

    T.near(M.deg_to_rad(180), math.pi, 1e-5)
    T.near(M.rad_to_deg(math.pi), 180, 1e-4)
    T.equal(M.round(2.6), 3)
    T.equal(M.round(-2.6), -3)
end)

T.test("math_helpers vec3 operations distance, lerp, dot, len, normalize", function()
    T.near(M.vec3_dist_sq(0, 0, 0, 3, 4, 0), 25)
    T.near(M.vec3_dist(0, 0, 0, 3, 4, 0), 5)

    local lx, ly, lz = M.vec3_lerp(0, 0, 0, 10, 20, 30, 0.5)
    T.near(lx, 5)
    T.near(ly, 10)
    T.near(lz, 15)

    T.near(M.vec3_dot(1, 2, 3, 4, -5, 6), 12)
    T.near(M.vec3_len(0, 3, 4), 5)

    local nx, ny, nz = M.vec3_normalize(0, 3, 4)
    T.near(nx, 0)
    T.near(ny, 0.6)
    T.near(nz, 0.8)

    local zx, zy, zz = M.vec3_normalize(0, 0, 0)
    T.equal(zx, 0)
    T.equal(zy, 0)
    T.equal(zz, 0)
end)
