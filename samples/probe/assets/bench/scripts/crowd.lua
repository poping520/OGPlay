-- Plaza crowd behaviour: pedestrians wander between points of interest, pause to look at the
-- holograms, and some of them run when something explodes over the skyway.
Crowd = {}

local waypoints = {}
local agents = {}

function Crowd.reset()
  waypoints = {}
  for k = 1, 24 do
    local angle = k / 24 * math.pi * 2
    local radius = 26 + (k % 3) * 24
    waypoints[k] = { x = math.cos(angle) * radius, z = math.sin(angle) * radius }
  end
  agents = {}
  local _, count = bench.counts()
  for i = 1, count do
    agents[i] = {
      goal = math.random(#waypoints),
      wait = math.random(0, 200),
      speed = 1.05 + math.random() * 0.6,
      panic = 0,
    }
  end
end

function Crowd.panic(frames)
  for i = 1, #agents do
    if math.random() < 0.45 then
      agents[i].panic = frames
      agents[i].goal = math.random(#waypoints)
    end
  end
end

function Crowd.update(frame)
  for i = 1, #agents do
    local a = agents[i]
    local x, z = bench.agent(i)
    local goal = waypoints[a.goal]
    local dx, dz = goal.x - x, goal.z - z
    local distance = math.sqrt(dx * dx + dz * dz)
    if a.panic > 0 then
      a.panic = a.panic - 1
      bench.walk(i, goal.x, goal.z, 3.7, 2)
    elseif distance < 2.5 then
      if a.wait > 0 then
        a.wait = a.wait - 1
        bench.walk(i, x, z, 0, 0)
      else
        a.goal = math.random(#waypoints)
        a.wait = math.random(60, 420)
      end
    else
      -- A fresh table per agent per frame, as typical script code allocates; the GC collects it.
      local sway = { x = math.sin(frame * 0.011 + i) * 1.6, z = math.cos(frame * 0.013 + i * 0.7) * 1.6 }
      bench.walk(i, goal.x + sway.x, goal.z + sway.z, a.speed, 1)
    end
  end
end
