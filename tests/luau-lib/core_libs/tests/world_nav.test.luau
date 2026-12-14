--!strict
local T = require("vise_test")
local WorldNav = require("world_nav")

T.test("math helpers compute 2D/3D distances, headings, and offsets", function()
    T.near(WorldNav.dist2d(0, 0, 3, 4), 5.0)
    T.near(WorldNav.dist3d(0, 0, 0, 2, 3, 6), 7.0)
    T.near(WorldNav.heading_between(0, 0, 0, 10), 0.0)
    T.near(WorldNav.heading_between(0, 0, -10, 0), math.pi * 0.5)

    local ox, oy, oz = WorldNav.offset_from_heading(10, 20, 5, 0.0, 15.0, 3.0, 1.0)
    T.near(ox, 13.0)
    T.near(oy, 35.0)
    T.near(oz, 6.0)
    T.equal(WorldNav.is_within(0, 0, 0, 3, 4, 100, 6.0, true), true)
    T.equal(WorldNav.is_within(0, 0, 0, 3, 4, 100, 6.0, false), false)
end)

T.test("ZoneWatch enforces hysteresis without edge flicker", function()
    local zone = WorldNav.ZoneWatch.new(100, 200, 10, 5.0, 9.0, { use_2d = true, max_dz = 4.0 })
    T.equal(zone:update(120, 200, 10), "outside")
    T.equal(zone:update(102, 200, 20), "outside") -- fails max_dz
    T.equal(zone:update(102, 200, 10), "entered")
    T.equal(zone:update(107, 200, 10), "inside") -- between enter (5) and exit (9)
    T.equal(zone:update(110, 200, 10), "exited")
    T.equal(zone:update(112, 200, 10), "outside")
end)

T.test("resolve_ground_z reads faked out-buffer ground height", function()
    T.reset()
    T.fake("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", "b", true)
    T.fake_out_buf("MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD", 3, "f32", 27.5)

    local gz, exact = WorldNav.resolve_ground_z(50, 60, 30, 25)
    T.equal(exact, true)
    T.near(gz, 27.5)
end)

T.test("BlipTracker creates and cleans up tracked blips", function()
    T.reset()
    T.fake("MAP::BLIP_ADD_FOR_COORDS", "i32", 42)
    T.fake("MAP::DOES_BLIP_EXIST", "b", true)

    local blips = WorldNav.BlipTracker.new()
    local id = blips:add_coord_blip(10, 20, 30, { color = WorldNav.COLORS.YELLOW, scale = 1.2 })
    T.equal(id, 42)

    blips:cleanup()
    local removals = T.calls("MAP::REMOVE_BLIP")
    T.truthy(#removals >= 1)
end)
