-- Pedestrians. People on the plaza stroll between points of interest; people on the terrace have
-- gathered at the rail. Both stop, look up and point when the director calls their attention, and
-- some of them run from it.
Crowd = {}

local PLAZA_X, PLAZA_Z = -190, 1440
local agents = {}
local plaza, terrace = 0, 0

-- Places at the terrace rail that frame the ship, then a looser second row.
local rail = {
  { -10.2, -35 }, { -8.0, -35.8 }, { -6.2, -35.2 }, { 5.5, -40 }, { 7.4, -40.5 }, { 16.2, -33 }, { 18.0, -33.6 },
  { -21.5, -43 }, { -19.8, -43.6 }, { 27.5, -46 }, { -1.0, -49 }, { 1.0, -49.5 }, { -31, -49 }, { 12.5, -52 },
  { 35, -44 }, { -14.5, -52.5 }, { 21, -53 }, { -33.5, -49.5 },
}

local function stroll(a)
  -- Up and down the avenue the camera takes: distance from the dome and offset from its axis.
  local radius, side = 235 + math.random() * 140, (math.random() - 0.5) * 44
  a.x, a.z = -40 - 0.5 * radius + 0.866 * side, 1180 + 0.866 * radius + 0.5 * side
end

function Crowd.reset()
  agents = {}
  local _
  _, plaza, terrace = bench.counts()
  for i = 1, plaza + terrace do
    local a = { state = "walk", wait = math.random(0, 160), speed = 1.05 + math.random() * 0.7, nerve = math.random() }
    if i <= plaza then
      stroll(a)
    else
      local spot = rail[i - plaza] or { -42 + math.random() * 84, -36 - math.random() * 24 }
      a.x, a.z, a.speed = spot[1], spot[2], 1.6 + math.random() * 0.8
    end
    agents[i] = a
  end
end

-- Everyone in the group turns to (x, z); share of them point, the least steady run away.
function Crowd.alarm(group, x, z, runners)
  local first, last = 1, plaza
  if group == "terrace" then first, last = plaza + 1, plaza + terrace end
  for i = first, last do
    local a = agents[i]
    a.state = "watch"
    a.wait = math.random(0, 50)
    a.look_x, a.look_z = x, z
    a.gesture = math.random() < 0.22 and 2 or 1
    if a.nerve < runners then
      a.state = "run"
      a.wait = math.random(0, 90)
      if group == "terrace" then
        a.x, a.z = a.x * 0.6 + (a.x < 0 and -8 or 8), 6
      else
        a.x, a.z = PLAZA_X + (a.nerve * 13 % 1 - 0.5) * 130, PLAZA_Z + 105
      end
    end
  end
end

function Crowd.update(frame)
  for i = 1, #agents do
    local a = agents[i]
    if a.wait > 0 then
      a.wait = a.wait - 1
    elseif a.state == "watch" then
      bench.watch(i, a.look_x, a.look_z, a.gesture)
    elseif a.state == "run" then
      bench.walk(i, a.x, a.z, 3.4 + a.nerve)
    else
      local x, z = bench.citizen(i)
      local dx, dz = a.x - x, a.z - z
      if dx * dx + dz * dz < 6 then
        if i <= plaza then
          stroll(a)
          a.wait = math.random(20, 200)
        end
        bench.walk(i, x, z, 0)
      else
        -- A fresh table per agent per frame, as typical script code allocates; the GC collects it.
        local sway = { x = math.sin(frame * 0.011 + i) * 1.4, z = math.cos(frame * 0.013 + i * 0.7) * 1.4 }
        bench.walk(i, a.x + sway.x, a.z + sway.z, a.speed)
      end
    end
  end
end
