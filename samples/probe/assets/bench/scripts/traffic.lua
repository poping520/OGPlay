-- Traffic AI: an intelligent-driver model per vehicle with lane changes when stuck behind
-- slower traffic. Runs for every vehicle every frame.
Traffic = {}

local drivers = {}
local hero = 0

local function idm(v, desired, gap, closing, headway)
  local a, b, s0 = 5.0, 8.0, 7.0
  local wanted = s0 + math.max(0, v * headway + v * closing / (2 * math.sqrt(a * b)))
  return a * (1 - (v / desired) ^ 4 - (wanted / math.max(gap, 0.5)) ^ 2)
end

function Traffic.reset()
  drivers = {}
  local count
  count, _, _, _, hero = bench.counts()
  for i = 1, count do
    drivers[i] = {
      desired = 19 + math.random() * 14,
      headway = 0.9 + math.random() * 0.9,
      aggression = math.random(),
      cooldown = math.random(0, 600),
    }
  end
  drivers[hero].desired = 44
  drivers[hero].headway = 0.4
end

function Traffic.update(frame)
  for i = 1, #drivers do
    local d = drivers[i]
    local lane, sublane, s, v, length, gap, lead = bench.car(i)
    local accel = idm(v, d.desired, gap, v - lead, d.headway)
    d.cooldown = d.cooldown - 1
    if d.cooldown <= 0 and gap < 45 and lead < d.desired * 0.85 and d.aggression > 0.35 then
      sublane = 1 - sublane
      d.cooldown = 240 + math.random(0, 480)
    end
    if i == hero then accel = math.max(accel, 2.0) end
    bench.drive(i, math.max(-14, math.min(6, accel)), sublane)
  end
end
