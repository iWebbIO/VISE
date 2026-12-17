--!strict
local T = require("vise_test")
local Nav = require("world_nav")

T.test("world_nav geometry helpers distance, heading, offset, and is_within", function()
    T.near(Nav.dist2d(0, 0, 3, 4), 5.0)
    T.near(Nav.dist3d(0, 0, 0, 0, 3, 4), 5.0)
    T.near(Nav.normalize_heading(math.pi * 2), 0.0, 1e-4)
    T.near(Nav.angle_delta(0, math.pi / 2), math.pi / 2, 1e-4)
    T.equal(Nav.is_within(0, 0, 0, 3, 4, 0, 5.1, true), true)
    T.equal(Nav.is_within(0, 0, 0, 3, 4, 0, 4.9, true), false)

    local ox, oy, oz = Nav.offset_from_heading(10, 20, 30, 0, 5, 0, 2)
    T.equal(type(ox), "number")
    T.equal(type(oy), "number")
    T.near(oz, 32.0)
end)

T.test("world_nav zone watcher enter/exit hysteresis", function()
    local zone = Nav.ZoneWatch.new(0, 0, 0, 5.0, 8.0)
    T.equal(zone:is_inside(), false)
    local ev1 = zone:update(10, 0, 0)
    T.equal(ev1, "outside")
    T.equal(zone:is_inside(), false)

    local ev2 = zone:update(3, 0, 0)
    T.equal(ev2, "entered")
    T.equal(zone:is_inside(), true)

    -- Within hysteresis band (6.0 is between enter 5.0 and exit 8.0)
    local ev3 = zone:update(6, 0, 0)
    T.equal(ev3, "inside")
    T.equal(zone:is_inside(), true)

    local ev4 = zone:update(9, 0, 0)
    T.equal(ev4, "exited")
    T.equal(zone:is_inside(), false)

    zone:set_center(50, 50, 0)
    zone:reset()
    T.equal(zone:is_inside(), false)
end)
