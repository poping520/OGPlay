-- Pilots and drones. Each pilot runs a small state machine that picks targets, breaks off, fires and
-- launches missiles; the steering itself is a kernel in generated code that the state selects.
Battle = {}

local pilots = {}
local drones = {}
local arena = { x = 0, y = 1500, z = -600, radius = 2600 }
local weapons = false

local function distance2(ax, ay, az, bx, by, bz)
  local x, y, z = ax - bx, ay - by, az - bz
  return x * x + y * y + z * z
end

local function enemy(i, j) return (i + j) % 2 == 1 end

function Battle.arena(x, y, z, radius, armed)
  arena = { x = x, y = y, z = z, radius = radius }
  weapons = armed
  for i = 1, #pilots do
    pilots[i].timer = 0
    pilots[i].scripted = nil
  end
end

-- The director owns a scripted pilot's behaviour until the next arena.
function Battle.script(i, behaviour, speed, gain, phase, target)
  pilots[i].scripted = true
  bench.steer(i, behaviour, speed, gain, phase, target)
end

function Battle.reset()
  pilots, drones = {}, {}
  local _, _, _, fighters, swarm = bench.counts()
  for i = 1, fighters do
    pilots[i] = { state = "patrol", timer = math.random(0, 60), skill = 0.6 + math.random() * 0.4, reload = 0, wreck = 0 }
  end
  for i = 1, swarm do
    drones[i] = { ring = (i - 1) % 6, slot = i / swarm * math.pi * 2, mode = "", rate = 0.8 + math.random() * 0.4 }
  end
  Battle.arena(0, 1500, -600, 2600, false)
end

local function respawn(i)
  local angle = math.random() * math.pi * 2
  local x, z = math.cos(angle), math.sin(angle)
  bench.spawn(i, arena.x + x * arena.radius, arena.y + math.random(-200, 400), arena.z + z * arena.radius, -x * 150, 0, -z * 150)
end

local function closest_enemy(i, x, y, z, state)
  local best, found = 1e12, nil
  for j = 1, #state do
    local other = state[j]
    if enemy(i, j) and other.health > 0 then
      local d = distance2(x, y, z, other.x, other.y, other.z)
      if d < best then best, found = d, j end
    end
  end
  return found, math.sqrt(best)
end

function Battle.update(frame)
  local state = {}
  for i = 1, #pilots do
    local x, y, z, vx, vy, vz, health, target = bench.fighter(i)
    state[i] = { x = x, y = y, z = z, vx = vx, vy = vy, vz = vz, health = health, target = target }
  end
  for i = 1, #pilots do
    local p, s = pilots[i], state[i]
    p.timer, p.reload = p.timer - 1, p.reload - 1
    if s.health <= 0 then
      p.wreck = p.wreck + 1
      if p.wreck > 260 then
        p.wreck = 0
        respawn(i)
      end
    elseif not p.scripted then
      local target, range = closest_enemy(i, s.x, s.y, s.z, state)
      local home = distance2(s.x, s.y, s.z, arena.x, arena.y, arena.z)
      if home > arena.radius * arena.radius then
        if p.state ~= "return" then
          p.state = "return"
          bench.steer(i, "seek", 190, 1.1, 0, 0)
        end
        bench.aim(i, arena.x, arena.y + (i % 5) * 60, arena.z)
      elseif p.timer <= 0 then
        -- Someone on my tail within reach? Break. Otherwise hunt.
        local hunted = false
        for j = 1, #state do
          if enemy(i, j) and state[j].target == i and state[j].health > 0 then
            hunted = hunted or distance2(s.x, s.y, s.z, state[j].x, state[j].y, state[j].z) < 420 * 420
          end
        end
        local side = math.random() < 0.5 and -1 or 1
        if hunted and math.random() < p.skill then
          p.state = math.random() < 0.6 and "evade" or "weave"
          bench.steer(i, p.state, 205, 2.4, side, target or 0)
          bench.aim(i, s.x + s.vx * 4, s.y + 120 * side, s.z + s.vz * 4, s.vz, 60 * side, -s.vx)
          p.timer = math.random(40, 90)
        elseif target then
          p.state = "hunt"
          bench.steer(i, range > 260 and "pursue" or "weave", 175 + 40 * p.skill, 1.2 + p.skill, 0.25 * side, target)
          bench.aim(i, 0, 0, 0, -s.vz, 20, s.vx)
          p.timer = math.random(50, 120)
        end
      end
    end
    -- Weapons need the target ahead and in range.
    if weapons and s.health > 0 and s.target > 0 then
      local t = state[s.target]
      local dx, dy, dz = t.x - s.x, t.y - s.y, t.z - s.z
      local range = math.sqrt(dx * dx + dy * dy + dz * dz) + 1e-3
      local speed = math.sqrt(s.vx * s.vx + s.vy * s.vy + s.vz * s.vz) + 1e-3
      local aim = (dx * s.vx + dy * s.vy + dz * s.vz) / (range * speed)
      if enemy(i, s.target) and t.health > 0 and aim > 0.93 and range < 900 then
        if (frame + i * 3) % 7 == 0 then bench.fire(i) end
        if aim > 0.97 and range > 180 and p.reload <= 0 and bench.launch(i, s.target) then
          p.reload = math.random(150, 320)
        end
      end
    end
  end

  -- Delivery drones hold six rings around the plaza dome and scatter for a while now and then.
  for i = 1, #drones do
    local d = drones[i]
    local phase = d.slot + frame * 0.0045 * (d.ring % 2 == 0 and 1 or -1)
    local radius, height = 150 + d.ring * 22, 470 + d.ring * 38 + 14 * math.sin(frame * 0.03 + i)
    local mode = "seek"
    if (frame + i * 37) % 700 < 90 then mode = "weave" end
    if (frame + i * 53) % 900 < 30 then mode = "brake" end
    d.mode = mode
    bench.swarm(i, mode, -40 + math.cos(phase) * radius, height, 1180 + math.sin(phase) * radius, 34 * d.rate, 1.6, 0.4)
  end
end
