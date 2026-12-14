-- Cinematic director: eight shots over a 1800-frame loop. Each shot drives the camera rig, depth
-- of field, motion blur and grading; the timeline fires lightning, the skyway explosion and the
-- police dropship's searchlight.
Director = {}

local LOG_RANGE = math.log(4000)  -- far / near of the scene camera

local function clamp(v, lo, hi) return math.max(lo, math.min(hi, v)) end
local function smooth(t) t = clamp(t, 0, 1) return t * t * (3 - 2 * t) end
local function mix(a, b, t) return a + (b - a) * t end
local function focus_of(distance) return math.log(math.max(distance, 0.5) / 0.5) / LOG_RANGE end

-- Catmull-Rom through a list of {x, y, z} keys, t in [0, 1].
local function spline(keys, t)
  local n = #keys
  local f = clamp(t, 0, 1) * (n - 1)
  local i = math.min(math.floor(f), n - 2)
  local u = f - i
  local p0 = keys[math.max(i, 1)]
  local p1 = keys[i + 1]
  local p2 = keys[i + 2]
  local p3 = keys[math.min(i + 3, n)]
  local u2, u3 = u * u, u * u * u
  local out = {}
  for c = 1, 3 do
    out[c] = 0.5 * ((2 * p1[c]) + (-p0[c] + p2[c]) * u + (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * u2 +
      (-p0[c] + 3 * p1[c] - 3 * p2[c] + p3[c]) * u3)
  end
  return out
end

local function length(x, y, z) return math.sqrt(x * x + y * y + z * z) end

local EXPLOSION = { 390, 35, 20 }
local post = {}
local dropship = {}
local chase = {}

local function base_post()
  post.focus = 0.6
  post.focus_range = 0
  post.dof = 0
  post.motion_blur = 0
  post.letterbox = 1
  post.fade = 0
  post.flash = 0
  post.title = 0
  post.rain = 1
  post.sky_flash = 0
end

local shots = {
  { first = 0, frames = 240, subtitle = 1 },     -- 1 descent through the rain
  { first = 240, frames = 240, subtitle = 2 },   -- 2 skyway dolly through traffic
  { first = 480, frames = 240, subtitle = 3 },   -- 3 low plaza, crowd and reflections
  { first = 720, frames = 240, subtitle = 4 },   -- 4 hero close-up with rack focus
  { first = 960, frames = 300, subtitle = 5 },   -- 5 chase through the canyon
  { first = 1260, frames = 240, subtitle = 6 },  -- 6 orbit of the spire and drone swarm
  { first = 1500, frames = 180, subtitle = 7 },  -- 7 skyway explosion in slow motion
  { first = 1680, frames = 120, subtitle = 8 },  -- 8 reveal of the skyline and title
}

-- Linear scene colours. Fog density and vertical falloff are in inverse metres.
local defaults = {
  fog_density = 0.00145, fog_height = 0.006, moon_dir = { -0.48, 0.62, -0.62 },
  lamp_tint = { 1.25, 0.90, 0.62 }, ad_tint = { 0.95, 1.0, 1.0 },
  grain = 0.0225, vignette = 0.45, aberration = 0.006, saturation = 1.10,
}
local look = {
  { -- Descent: cobalt roofs against the pink light over the city.
    fog = { 0.43, 0.035, 0.19 }, sky = { 0.055, 0.155, 0.43 }, ground = { 0.045, 0.032, 0.096 },
    moon_color = { 0.15, 0.34, 0.67 }, fog_density = 0.00155, fog_height = 0.0045,
    exposure = 1.12, bloom_threshold = 0.53, bloom = 0.45,
  },
  { -- Skyway: ice-blue glass and a coral vanishing point.
    fog = { 0.46, 0.105, 0.065 }, sky = { 0.045, 0.18, 0.35 }, ground = { 0.055, 0.046, 0.11 },
    moon_dir = { 0.62, 0.68, -0.42 }, moon_color = { 0.19, 0.42, 0.65 },
    exposure = 1.12, bloom_threshold = 0.48, bloom = 0.42,
  },
  { -- Market: amber pools of street light and cyan signs.
    fog = { 0.35, 0.11, 0.042 }, sky = { 0.038, 0.19, 0.31 }, ground = { 0.21, 0.072, 0.024 },
    lamp_tint = { 2.6, 0.92, 0.26 }, ad_tint = { 0.095, 2.25, 1.65 },
    moon_color = { 0.085, 0.32, 0.48 }, fog_density = 0.0018, fog_height = 0.009,
    exposure = 1.18, bloom_threshold = 0.44, bloom = 0.49, saturation = 1.15,
  },
  { -- Courier: cool key and magenta bounce.
    fog = { 0.37, 0.038, 0.21 }, sky = { 0.065, 0.21, 0.38 }, ground = { 0.22, 0.035, 0.092 },
    moon_dir = { -0.68, 0.56, 0.47 }, moon_color = { 0.21, 0.49, 0.71 },
    exposure = 1.22, bloom_threshold = 0.58, bloom = 0.36, vignette = 0.60,
  },
  { -- Chase: warm horizon behind cool road decks.
    fog = { 0.49, 0.075, 0.055 }, sky = { 0.046, 0.14, 0.38 }, ground = { 0.065, 0.04, 0.105 },
    moon_dir = { 0.44, 0.69, 0.57 }, moon_color = { 0.15, 0.31, 0.57 },
    exposure = 1.06, bloom_threshold = 0.56, bloom = 0.41, aberration = 0.010,
  },
  { -- Spire: violet haze and a silver-blue key.
    fog = { 0.25, 0.065, 0.39 }, sky = { 0.066, 0.16, 0.47 }, ground = { 0.10, 0.035, 0.12 },
    moon_dir = { 0.81, 0.55, -0.18 }, moon_color = { 0.25, 0.44, 0.72 }, fog_height = 0.0035,
    exposure = 1.08, bloom_threshold = 0.54, bloom = 0.52,
  },
  { -- Blast: ember-red fill, retaining a cold edge opposite the fire.
    fog = { 0.68, 0.092, 0.021 }, sky = { 0.095, 0.13, 0.27 }, ground = { 0.55, 0.075, 0.016 },
    moon_dir = { -0.56, 0.48, 0.65 }, moon_color = { 0.15, 0.26, 0.48 },
    exposure = 0.98, bloom_threshold = 0.58, bloom = 0.55, saturation = 1.16,
  },
  { -- Reveal: violet horizon falling into midnight blue.
    fog = { 0.24, 0.055, 0.45 }, sky = { 0.048, 0.128, 0.46 }, ground = { 0.075, 0.034, 0.102 },
    moon_color = { 0.16, 0.31, 0.64 }, fog_density = 0.00115, fog_height = 0.005,
    exposure = 1.10, bloom_threshold = 0.52, bloom = 0.46,
  },
}

-- Blend around each cut, including the loop boundary. Reuse the vector tables in bench.post.
for _, preset in ipairs(look) do
  for key, value in pairs(defaults) do
    if preset[key] == nil then preset[key] = value end
  end
end
local function apply_look(index, offset)
  local a, b, t = index, index, 0
  local left = shots[index].frames - offset
  if offset < 12 then
    a, t = (index - 2) % #look + 1, smooth((offset + 12) / 24)
  elseif left < 12 then
    b, t = index % #look + 1, smooth((12 - left) / 24)
  end
  for key, value in pairs(look[a]) do
    local target = look[b][key]
    if type(value) == "table" then
      local out = post[key] or {}
      for i = 1, 3 do out[i] = mix(value[i], target[i], t) end
      post[key] = out
    else
      post[key] = mix(value, target, t)
    end
  end
end

local rigs = {}

rigs[1] = function(t)
  -- Clear the roof line before diving along the central avenue.
  local u = smooth(t)
  local eye = spline({ { -540, 940, 820 }, { -320, 685, 620 }, { -24, 360, 375 }, { 0, 73, 104 } }, u)
  local at = spline({ { 125, 180, -160 }, { 95, 230, -165 }, { 60, 165, -115 }, { 0, 12, 0 } }, u)
  bench.camera(eye[1], eye[2], eye[3], at[1], at[2], at[3], mix(62, 48, t), mix(-0.055, 0.025, u))
  post.fade = 1 - smooth(t * 5)
  post.motion_blur = 0.35
end

rigs[2] = function(t)
  -- Run between the two traffic levels, just above the deck's luminous rails.
  local z = mix(296, 65, t)
  bench.camera(mix(386, 393, smooth(t)), mix(40.5, 38.5, t), z, 390, 37, z - 84, 55, 0.035 * math.cos(t * math.pi))
  post.motion_blur = 0.62
  post.focus = focus_of(30)
end

rigs[3] = function(t)
  -- Skim the puddles with the nearest stall and a distant hologram on opposite sides.
  local u = smooth(t)
  bench.camera(mix(1, 10, u), 1.16, mix(6, 12, u), 24, 3.05, 38, 44, 0)
  post.dof = 0.4
  post.focus = focus_of(20)
  post.focus_range = 3.0
end

rigs[4] = function(t)
  local hx, hy, hz = bench.track("hero")
  local u = smooth(t)
  local angle = mix(1.04, 0.67, u)
  local dx, dz = math.sin(angle), math.cos(angle)
  local distance = mix(1.95, 1.54, u)
  local ex, ey, ez = hx + dx * distance, hy + 0.96, hz + dz * distance
  bench.camera(ex, ey, ez, hx - dz * 0.075, hy + 1.53, hz + dx * 0.075, 34, 0)
  -- Pull focus onto the visor before the courier raises a hand.
  local focus_distance = mix(0.95, length(ex - hx, ey - hy - 1.69, ez - hz) - 0.10, smooth(t * 4))
  post.dof = 1
  post.focus = focus_of(focus_distance)
  post.focus_range = 10
  bench.hero(clamp((t - 0.25) / 0.7, 0, 1))
end

rigs[5] = function(t)
  local x, y, z, fx, fy, fz = bench.track("herocar")
  local side = 2.8 * math.cos(t * math.pi * 1.6)
  local lag = chase.x and 0.48 or 1
  chase.x = mix(chase.x or x, x - fx * 7.4 - fz * side, lag)
  chase.y = mix(chase.y or y, y + 2.65, lag)
  chase.z = mix(chase.z or z, z - fz * 7.4 + fx * side, lag)
  bench.camera(chase.x, chase.y, chase.z, x + fx * 2, y + 0.68, z + fz * 2, 46, -0.02 * side)
  post.motion_blur = 0.56
  post.focus = focus_of(9)
end

rigs[6] = function(t)
  local sx, sy, sz = bench.track("spire")
  local u = smooth(t)
  bench.camera(mix(-65, 42, u), mix(245, 296, u), mix(-32, 55, u), sx - 42, 449, sz - 38, 67, mix(-0.04, 0.02, u))
  post.motion_blur = 0.25
end

rigs[7] = function(t)
  -- Stay inside the skyway corridor for the entire slow-motion pullback.
  local x, y, z = EXPLOSION[1], EXPLOSION[2], EXPLOSION[3]
  local u = smooth(t)
  local distance = mix(21, 36, u)
  bench.camera(x + mix(-5, 4, u), y + mix(5, 9, u), z + distance, x, y + mix(1, 4, u), z, 49, 0.025)
  post.focus = focus_of(distance)
  post.dof = 0.42
  post.focus_range = 2.5
end

rigs[8] = function(t)
  local u = smooth(t)
  local eye = spline({ { -80, 335, 395 }, { -295, 390, 675 }, { -495, 445, 875 }, { -635, 510, 1080 } }, u)
  bench.camera(eye[1], eye[2], eye[3], mix(-45, -265, u), 324, -125, mix(66, 56, u), 0)
  post.title = smooth((t - 0.15) * 3) * (1 - smooth((t - 0.8) * 6))
  post.fade = smooth((t - 0.8) * 5)
end

local function current_shot(frame)
  for i = #shots, 1, -1 do
    if frame >= shots[i].first then return i end
  end
  return 1
end

local function fly_dropship(frame, index, t)
  local target = {}
  if index <= 2 or index >= 6 then
    local a = frame * 0.004
    target.x, target.y, target.z = math.cos(a) * 240, 125, math.sin(a) * 200
    target.ax, target.ay, target.az = math.cos(a + 0.5) * 140, 0, math.sin(a + 0.5) * 120
  elseif index <= 4 then
    target.x, target.y, target.z = 46, 62, -24
    target.ax = 10 + math.sin(frame * 0.017) * 40
    target.ay = 0.3
    target.az = 20 + math.cos(frame * 0.013) * 34
  else
    local x, y, z, fx, fy, fz = bench.track("herocar")
    target.x, target.y, target.z = x - fx * 55, y + 26, z - fz * 55
    target.ax, target.ay, target.az = x, y, z
  end
  local k = dropship.x and 0.025 or 1
  for _, key in ipairs({ "x", "y", "z", "ax", "ay", "az" }) do
    dropship[key] = mix(dropship[key] or target[key], target[key], k)
  end
  bench.dropship(dropship.x, dropship.y, dropship.z, dropship.ax, dropship.ay, dropship.az)
end

function Director.reset()
  dropship = {}
  chase = {}
end

function Director.update(frame)
  local index = current_shot(frame)
  local shot = shots[index]
  local t = (frame - shot.first) / shot.frames
  base_post()
  apply_look(index, frame - shot.first)
  local scale = 1
  if index == 7 then
    scale = mix(1, 0.25, smooth((frame - 1518) / 14)) * 1 + mix(0, 0.75, smooth((frame - 1640) / 30))
  end
  bench.shot(index - 1, shot.subtitle, scale)
  if index ~= 4 then bench.hero(0) end
  rigs[index](t)
  fly_dropship(frame, index, t)

  if frame == 70 then bench.event("lightning", -420, 620, -900, 1.0) Signs.surge(1.2) end
  if frame == 610 then bench.event("lightning", 520, 640, -760, 0.8) Signs.surge(0.9) end
  if frame == 1330 then bench.event("lightning", -200, 700, 800, 1.0) Signs.surge(1.2) end
  if frame == 1520 then
    bench.event("explosion", EXPLOSION[1], EXPLOSION[2], EXPLOSION[3], 1.0)
    Crowd.panic(260)
  end
  if frame % 150 == 75 then bench.event("sparks", 390, 36, -200 + (frame % 600), 0.6) end
  local since = frame - 1520
  if since >= 0 and since < 40 then post.flash = 0.5 * (1 - since / 40) end
  bench.post(post)
end
