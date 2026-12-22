-- Sky traffic: an intelligent-driver model per car with lane changes when stuck behind slower
-- traffic. Runs for every car every frame.
Traffic = {}

local HERO = 1
local drivers = {}

local function idm(v, desired, gap, closing, headway)
  local a, b, s0 = 14.0, 22.0, 26.0
  local wanted = s0 + math.max(0, v * headway + v * closing / (2 * math.sqrt(a * b)))
  local free = 1 - (v / desired) ^ 4
  local near = wanted / math.max(gap, 1)
  return a * (free - near * near)
end

function Traffic.reset()
  drivers = {}
  for i = 1, (bench.counts()) do
    drivers[i] = {
      desired = 56 + math.random() * 34,
      headway = 0.5 + math.random() * 0.6,
      aggression = math.random(),
      cooldown = math.random(0, 400),
    }
  end
  drivers[HERO].desired, drivers[HERO].headway = 128, 0.2
end

function Traffic.update(frame)
  for i = 1, #drivers do
    local d = drivers[i]
    local lane, sublane, s, v, length, gap, lead = bench.car(i)
    local accel = idm(v, d.desired, gap, v - lead, d.headway)
    d.cooldown = d.cooldown - 1
    if d.cooldown <= 0 and gap < 90 and lead < d.desired * 0.9 and d.aggression > 0.3 then
      -- Sublanes -1, 0 and 1: the outer ones can only move inwards.
      if sublane == 0 then sublane = math.random() < 0.5 and -1 or 1 else sublane = 0 end
      d.cooldown = i == HERO and 45 or math.random(160, 460)
    end
    bench.drive(i, math.max(-34, math.min(18, accel)), sublane)
  end
end
