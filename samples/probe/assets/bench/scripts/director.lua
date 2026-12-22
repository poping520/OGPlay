-- Cinematic director: eight shots of 300 frames. Each shot drives the camera rig, grading and the
-- actors it is about; the timeline fires the events between them. Metres, Y up, clouds at y = 0.
Director = {}

local CITY, DESCENT, BRIDGE = 1, 2, 4
local LENGTH = 300

local function clamp(v, lo, hi) return math.max(lo, math.min(hi, v)) end
local function smooth(t) t = clamp(t, 0, 1) return t * t * (3 - 2 * t) end
local function mix(a, b, t) return a + (b - a) * t end
local function ramp(t, from, to) return smooth((t - from) / (to - from)) end

-- Catmull-Rom through a list of {x, y, z} keys, t in [0, 1].
local function spline(keys, t)
  local n = #keys
  local f = clamp(t, 0, 1) * (n - 1)
  local i = math.min(math.floor(f), n - 2)
  local u = f - i
  local p0, p1, p2, p3 = keys[math.max(i, 1)], keys[i + 1], keys[i + 2], keys[math.min(i + 3, n)]
  local u2, u3 = u * u, u * u * u
  local out = {}
  for c = 1, 3 do
    out[c] = 0.5 * ((2 * p1[c]) + (-p0[c] + p2[c]) * u + (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * u2 +
      (-p0[c] + 3 * p1[c] - 3 * p2[c] + p3[c]) * u3)
  end
  return out
end

-- Three skies: morning over the city, the low sun behind the ship, and the battle's afternoon.
local MORNING = {
  sun = { 0.93, 0.27, -0.10 }, sun_color = { 1, 0.70, 0.40 }, sun_power = 14.5,
  warm = { 1.25, 0.74, 0.40 }, cool = { 0.36, 0.56, 0.92 }, zenith = { 0.03, 0.115, 0.36 },
  cloud_lit = { 1.45, 1.02, 0.80 }, cloud_shade = { 0.36, 0.35, 0.44 },
  ambient = 0.62, density = 4.6e-5, height_fog = 2.6, height_scale = 110, glow = 1,
}
local EVENING = {
  sun = { 0.30, 0.085, -0.95 }, sun_color = { 1, 0.55, 0.26 }, sun_power = 15,
  warm = { 1.55, 0.62, 0.24 }, cool = { 0.26, 0.34, 0.52 }, zenith = { 0.03, 0.06, 0.16 },
  cloud_lit = { 1.30, 0.74, 0.50 }, cloud_shade = { 0.34, 0.24, 0.24 },
  ambient = 0.55, density = 5.8e-5, height_fog = 2.2, height_scale = 140, glow = 1.5,
}
local BATTLE = {
  sun = { 0.88, 0.26, -0.38 }, sun_color = { 1, 0.70, 0.42 }, sun_power = 12,
  warm = { 1.15, 0.66, 0.38 }, cool = { 0.30, 0.48, 0.86 }, zenith = { 0.03, 0.10, 0.32 },
  cloud_lit = { 1.35, 0.96, 0.76 }, cloud_shade = { 0.34, 0.33, 0.41 },
  ambient = 0.5, density = 5e-5, height_fog = 2.2, height_scale = 110, glow = 1,
}

-- The last shot looks towards the sun, which the retreating ship uncovers.
local VICTORY = {}
for key, value in pairs(MORNING) do VICTORY[key] = value end
VICTORY.sun, VICTORY.glow, VICTORY.ambient = { 0.60, 0.24, -0.76 }, 1.0, 0.72
VICTORY.density = 3.2e-5

local function grade(exposure, bloom, shafts, contrast, saturation, blur)
  return { exposure = exposure, bloom = bloom, bloom_threshold = 1.4, shafts = shafts, contrast = contrast,
    saturation = saturation, motion_blur = blur, vignette = 0.22, grain = 0.012, fade = 0, flash = 0, title = 0 }
end

local shots = {
  { set = CITY, clouds = 20, look = MORNING, post = grade(1.02, 0.07, 0.30, 1.16, 1.22, 0.35) },     -- 1 breaking the clouds
  { set = CITY, clouds = 20, look = MORNING, post = grade(1.02, 0.08, 0.25, 1.16, 1.22, 0.75) },     -- 2 through the city
  { set = CITY, clouds = 20, look = MORNING, post = grade(1.00, 0.08, 0.30, 1.14, 1.18, 0.25) },     -- 3 the sky plaza
  { set = DESCENT, clouds = 0, look = EVENING, post = grade(0.80, 0.09, 0.50, 1.14, 1.15, 0.20) },   -- 4 the descent
  { set = CITY, clouds = 20, look = BATTLE, post = grade(0.95, 0.09, 0.30, 1.16, 1.18, 0.35) },      -- 5 lift-off
  { set = CITY, clouds = 20, look = BATTLE, post = grade(0.95, 0.09, 0.30, 1.18, 1.20, 0.70) },      -- 6 dogfight
  { set = BRIDGE, clouds = -40, look = BATTLE, post = grade(0.90, 0.085, 0.22, 1.18, 1.20, 0.30) },  -- 7 the skyway falls
  { set = CITY, clouds = 20, look = VICTORY, post = grade(0.92, 0.09, 0.50, 1.16, 1.20, 0.20) },        -- 8 the shield holds
}

local post, chase = {}, {}

local function no_ship() bench.ship(0, 0, 0, 0, 0, 0) end

local function no_beam() bench.beam(0, 0, 0, 0, 1, 0, 1, 0) end

-- Mechs wait on their pads along the plaza rim unless a shot flies them.
local function park_mechs(frame)
  for i = 1, 3 do bench.mech(i, -40 + (i - 2) * 92, 340, 1634, 0, 0, "kneel", frame / 60 + i * 0.4, 0) end
end

local rigs = {}

rigs[1] = function(frame, t)
  local u = smooth(t)
  local eye = spline({ { -760, -45, 4700 }, { -690, 40, 4330 }, { -600, 330, 3850 }, { -520, 580, 3500 }, { -470, 640, 3330 } }, u)
  local at = spline({ { -260, 420, 1200 }, { -120, 700, 700 }, { 0, 900, 200 }, { 20, 920, 0 }, { 30, 950, -100 } }, u)
  bench.camera(eye[1], eye[2], eye[3], at[1], at[2], at[3], mix(46, 40, u), mix(-0.05, 0.0, u), 2, 90000)
  bench.shadow(0, 500, 700, 2700, 0, 340, 1180, 260)
  post.fade = 1 - smooth(t * 6)
  if frame == 120 then
    Battle.arena(0, 900, 600, 2200, false)
    for k = 0, 2 do
      local side = k == 0 and 0 or (k == 1 and 1 or -1)
      bench.spawn(k * 2 + 1, -560 + side * 34, 470 + k * 8, 4200 + math.abs(side) * 40, 40, 34, -250)
      Battle.script(k * 2 + 1, "seek", 260, 1.4, 0, 0)
      bench.aim(k * 2 + 1, 300 + side * 80, 1100, 200)
    end
    bench.sound("pass", 0.9, 0.9, 0.2)
  end
end

rigs[2] = function(frame, t)
  -- Behind the hero car, swinging from one side of its wake to the other.
  local _, _, _, speed, _, _, _, x, y, z, fx, fy, fz = bench.car(1)
  local side = 9 * math.cos(t * math.pi * 1.4)
  local back = mix(46, 30, smooth(t * 1.6))
  local lag = chase.x and 0.22 or 1
  local ex, ey, ez = x - fx * back - fz * side, y + mix(16, 7.5, smooth(t * 1.4)), z - fz * back + fx * side
  chase.x, chase.y, chase.z = mix(chase.x or ex, ex, lag), mix(chase.y or ey, ey, lag), mix(chase.z or ez, ez, lag)
  -- The lag trails a fast car by a constant distance, so close it again along the heading.
  local fix = speed / 60 * (1 - lag) / lag * math.min(1, t * 10)
  bench.camera(chase.x + fx * fix, chase.y, chase.z + fz * fix, x + fx * 40, y + 3, z + fz * 40, 56, -0.012 * side, 1.5, 80000)
  bench.shadow(180, 500, -700, 1900, x, y, z, 160)
  if frame % 47 == 12 then bench.sound("pass", 0.4, 1.1, (frame % 3 - 1) * 0.7) end
end

rigs[3] = function(frame, t)
  -- Down the avenue towards the dome, at head height and rising.
  local u = smooth(t)
  local r = mix(392, 306, u)
  local cx, cz = -0.5, 0.866
  local eye_y = 340 + mix(1.75, 7.5, u * u)
  bench.camera(-40 + cx * r, eye_y, 1180 + cz * r, -40 + cx * 60 + 14, 340 + mix(28, 64, u), 1180 + cz * 60, mix(50, 56, u), 0, 0.5, 60000)
  bench.shadow(-200, 360, 1430, 420, -40 + cx * (r - 45), 342, 1180 + cz * (r - 45), 62)
  bench.wind(9, 0, 5)
  if frame == 170 then Crowd.alarm("plaza", 180, -4000, 0.12) end
  if frame == 175 then bench.sound("horn", 0.8, 0.8, 0) end
end

-- The ship slides over the terrace until its cannon stands above the elevator.
rigs[4] = function(frame, t)
  local u = smooth(t)
  local rest = 1 - ramp(t, 0, 0.85)
  bench.ship(60, 2620 + 900 * rest, -5600 - 3400 * rest, 3.0892, -0.0384, 1.75)
  local charge = ramp(t, 0.55, 1)
  bench.camera(mix(-5, 3, u), 603 + mix(-0.9, 0.9, u), mix(-14, -19, u), 12, mix(790, 826, u), -1000, mix(43, 46, u), 0, 0.5, 60000)
  bench.shadow(0, 600, -60, 150, 0, 601, -46, 34)
  bench.wind(4, 0, 9)
  post.exposure = 0.80 + 0.08 * charge
  if frame == 0 then
    Crowd.alarm("terrace", 60, -4000, 0)
    Battle.arena(100, 1250, -2200, 1300, false)
    for i = 1, 20 do
      bench.spawn(i, -900 + (i * 397 % 1900), 880 + (i * 211 % 620), -1200 - (i * 173 % 1800), 120 - (i * 61 % 240), 0, -140)
    end
    bench.sound("horn", 1, 0.55, 0)
  end
  if frame == 170 then bench.sound("charge", 0.9, 0.8, 0) end
  if frame == 205 then Crowd.alarm("terrace", 60, -4000, 0.35) end
end

local function far_ship(t) bench.ship(900, 3150 - 60 * t, -7600 + 500 * t, 3.05, -0.05, 1.45) end

rigs[5] = function(frame, t)
  far_ship(0)
  local seconds = frame / 60
  local lead
  for i = 1, 3 do
    -- Kneel, spring up and burn; the middle one goes first.
    local start = i == 2 and 1.25 or (i == 1 and 1.65 or 1.95)
    local x, y, z, yaw, pitch, thrust = -40 + (i - 2) * 92, 340, 1634, 0, 0, 0
    local clip, time = "kneel", seconds + i * 0.4
    if seconds >= start then clip, time = "launch", seconds - start end
    if seconds >= start + 1.2 then
      local f = seconds - start - 1.2
      clip, time = "fly", f
      y = y + 24 * f + 22 * f * f
      z = z + 6 * f * f
      x = x + (i - 2) * 6 * f * f
      yaw, pitch, thrust = (i - 2) * 0.2 * smooth(f), 0.28 * smooth(f), 1
    elseif seconds >= start + 0.55 then
      thrust = smooth((seconds - start - 0.55) / 0.5)
    end
    bench.mech(i, x, y, z, yaw, pitch, clip, time, thrust)
    if i == 2 then lead = { x, y, z } end
    if math.abs(seconds - start - 0.6) < 0.0084 then bench.sound("missile", 1, 0.5, (i - 2) * 0.5) end
  end
  -- Low on the deck, craning up as they leave.
  local u = smooth(t)
  local rise = ramp(t, 0.45, 1)
  local ex, ey, ez = mix(-100, 8, u), 340 + mix(9, 14, u) + 46 * rise * rise, mix(1752, 1768, u)
  bench.camera(ex, ey, ez, mix(-52, lead[1], u), mix(360, lead[2] + 16, ramp(t, 0.1, 0.8)), lead[3], mix(46, 54, rise),
    0.04 * math.sin(t * 5), 0.8, 60000)
  bench.shadow(-40, 360, 1600, 420, -40, 356, 1640, 105)
  if frame == 0 then
    Battle.arena(100, 1500, 300, 1700, true)
    for i = 1, 20 do
      bench.spawn(i, -1100 + (i * 397 % 2300), 1150 + (i * 211 % 700), -200 - (i * 173 % 1500), 150 - (i * 61 % 300), 10, 110)
    end
    bench.sound("horn", 0.7, 1, 0)
  end
  if frame >= 20 and frame <= 230 and frame % 14 == 6 then
    local k = (frame - 6) / 14
    bench.crate(16 + k % 16 + 1, -190 + (k * 53 % 300), 380 + (k * 17 % 40), 1566 + (k * 29 % 26))
  end
end

rigs[6] = function(frame, t)
  far_ship(0.4)
  if frame == 0 then
    chase = {}
    Battle.arena(180, 1050, -500, 1900, true)
    for i = 3, 20 do
      local a = i * 2.4
      bench.spawn(i, 180 + math.cos(a) * (700 + i * 40), 700 + (i * 211 % 900), -700 + math.sin(a) * (700 + i * 40),
        -math.sin(a) * 160, 0, math.cos(a) * 160)
    end
    bench.spawn(2, 1180, 760, 260, -90, 12, -190)
    bench.spawn(1, 1290, 735, 520, -90, 12, -190)
    Battle.script(2, "seek", 205, 1.8, 0, 0)
    Battle.script(1, "pursue", 212, 2.2, 0, 2)
  end
  -- The raider flees around the elevator, jinking; the interceptor stays on it.
  local a = 0.72 + t * 3.4
  bench.aim(2, 180 + math.cos(a) * 1060, 800 + 170 * math.sin(t * 9), -700 - math.sin(a) * 950, 0, 1, 0)
  local x, y, z, vx, vy, vz = bench.fighter(1)
  local tx, ty, tz = bench.fighter(2)
  local speed = math.sqrt(vx * vx + vy * vy + vz * vz) + 1e-3
  local fx, fy, fz = vx / speed, vy / speed, vz / speed
  chase.fx, chase.fy, chase.fz = mix(chase.fx or fx, fx, 0.08), mix(chase.fy or fy, fy, 0.08), mix(chase.fz or fz, fz, 0.08)
  local side = 13 * math.sin(t * 5 + 0.6)
  bench.camera(x - chase.fx * 44 - chase.fz * side, y - chase.fy * 44 + 11, z - chase.fz * 44 + chase.fx * side,
    mix(x, tx, 0.35), mix(y, ty, 0.35) + 2, mix(z, tz, 0.35), 54, clamp((chase.fx * fz - chase.fz * fx) * 1.5, -0.4, 0.4), 1.5, 80000)
  bench.shadow(180, 700, -600, 2300, x, y, z, 70)
  if frame > 60 and frame % 40 < 18 and frame % 3 == 0 then
    bench.fire(1)
    if frame % 9 == 0 then bench.sound("laser", 0.35, 1, 0.1) end
  end
  if frame == 110 or frame == 215 then bench.launch(1, 2) end
  if frame % 60 == 35 then
    bench.event("explosion", x + chase.fx * 500 + (frame * 7 % 300) - 150, y + (frame * 5 % 160), z + chase.fz * 500, 0.35)
  end
end

local HIT = { 40, 720, -510 }

rigs[7] = function(frame, t)
  bench.ship(1500, 2680, -8800, 2.7925, -0.0524, 1.45)
  local u = smooth(t)
  local STRIKE = 42
  local held = frame >= STRIKE and 1 - ramp(frame, STRIKE + 70, STRIKE + 100) or 0
  if held > 0 then
    bench.beam(1320, 2050, -8000, HIT[1] + (frame - STRIKE) * 0.5, HIT[2] - 6, HIT[3], 13, held)
  else
    no_beam()
  end
  bench.camera(mix(305, 235, u), mix(790, 815, u), mix(690, 780, u), mix(10, 24, u), mix(700, 664, u), -520, 41.5,
    mix(0.0, 0.05, u), 2, 90000)
  bench.shadow(40, 650, -420, 1000, HIT[1], HIT[2] - 60, HIT[3], 330)
  if frame == 0 then
    bench.sound("charge", 1, 1.4, 0)
    Battle.arena(40, 900, 0, 900, true)
    for i = 1, 20 do
      bench.spawn(i, -700 + (i * 397 % 1500), 760 + (i * 211 % 420), 100 - (i * 173 % 1300), 170 - (i * 61 % 340), 0, 90)
    end
    bench.spawn(1, 120, 600, 620, -40, 14, -170)
    Battle.script(1, "seek", 180, 1.2, 0, 0)
    bench.aim(1, -400, 900, -900)
  end
  if frame == STRIKE then bench.event("collapse", HIT[1], HIT[2], HIT[3], 2.7) end
  local since = frame - STRIKE
  if since == 9 or since == 22 or since == 38 or since == 61 or since == 90 then
    local k = since * 0.7
    bench.event("explosion", HIT[1] + 110 * math.sin(k), HIT[2] - 20 + 40 * math.cos(k * 2), HIT[3] + 50 * math.cos(k), 1.5)
  end
  if since > 0 and since % 26 == 0 then bench.event("sparks", HIT[1] - 150 + since, HIT[2], HIT[3], 3) end
  if since >= 0 and since < 26 then post.flash = 0.35 * (1 - since / 26) ^ 2 end
end

rigs[8] = function(frame, t)
  local u = smooth(t)
  if frame == 0 then
    Battle.arena(200, 1700, 300, 2600, true)
    bench.sound("charge", 1, 0.7, 0)
  end
  -- The second salvo breaks on the shield; then the ship climbs away from the sun.
  local leave = ramp(t, 0.42, 1)
  bench.ship(1100 + 900 * leave, 4350 + 2300 * leave, -2600 - 4200 * leave, 2.9, -0.05 + 0.14 * leave, 1.5)
  local level = ramp(t, 0.08, 0.13) * (1 - ramp(t, 0.42, 0.50))
  local hx, hy, hz = 420, 2625, 60
  if level > 0 then
    bench.beam(1100 - 430 + 900 * leave, 3650 + 2300 * leave, -2600 + 1780 - 4200 * leave, hx, hy, hz, 34, level)
  else
    no_beam()
  end
  bench.shield(180, 100, -300, 2560, (0.12 + 0.9 * ramp(t, 0.06, 0.12)) * (1 - ramp(t, 0.55, 0.85)), hx, hy, hz)
  if frame >= 30 and frame < 140 and frame % 22 == 8 then bench.event("explosion", hx, hy + 20, hz + 40, 0.9) end
  local eye = spline({ { -2700, 900, 4700 }, { -3300, 1050, 5400 }, { -4000, 1180, 6100 } }, u)
  bench.camera(eye[1], eye[2], eye[3], mix(420, 100, u), mix(2250, 1700, u), -900, mix(47, 42, u), 0, 4, 90000)
  bench.shadow(0, 500, 300, 2900, 0, 340, 1180, 260)
  post.title = ramp(t, 0.52, 0.68) * (1 - ramp(t, 0.92, 0.99))
  post.exposure = 0.98 - 0.16 * level
  post.fade = ramp(t, 0.92, 1)
end

function Director.reset() chase = {} end

function Director.update(frame)
  local index = math.floor(frame / LENGTH) + 1
  local at = frame % LENGTH
  local shot = shots[index]
  for key, value in pairs(shot.post) do post[key] = value end
  bench.shot(index - 1, index, shot.set, shot.clouds)
  if at == 0 then
    chase = {}
    bench.shield(0, 0, 0, 1, 0, 0, 0, 0)
    bench.wind(6, 0, 2)
    no_beam()
    if index < 4 then no_ship() end
  end
  if index ~= 5 then park_mechs(frame) end
  rigs[index](at, at / LENGTH)
  bench.look(shot.look)
  bench.post(post)
end
