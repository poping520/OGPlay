-- Neon sign and street light flicker. Each light plays a brightness pattern where 'a' is off and
-- 'm' is full brightness; lightning makes every sign surge for a moment.
Signs = {}

local patterns = {
  "mmnmmommommnonmmonqnmmo",
  "mmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmma",
  "mmmaaaabcdefgmmmmaaaammmaamm",
  "nmonqnmomnmomomnomnmonmmmnmnmonnmmonqnmmomnmmonmmonm",
  "mmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmaaaammmmmmmmmmm",
  "mamamamamamamamammmmmmmmmmmmmmmmmmmm",
  "abcdefghijklmnopqrrqponmlkjihgfedcba",
  "mmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmm",
}

local lights = {}

function Signs.reset()
  lights = {}
  local _, _, count = bench.counts()
  for i = 1, count do
    lights[i] = {
      pattern = patterns[(i * 7) % #patterns + 1],
      offset = math.random(0, 60),
      rate = math.random(4, 8),
      surge = 0,
    }
  end
end

function Signs.surge(amount)
  for i = 1, #lights do
    lights[i].surge = amount * (0.4 + math.random() * 0.8)
  end
end

function Signs.update(frame)
  for i = 1, #lights do
    local light = lights[i]
    local pattern = light.pattern
    local k = math.floor(frame / light.rate + light.offset) % #pattern + 1
    local level = (string.byte(pattern, k) - 97) / 12
    if light.surge > 0.01 then
      level = level + light.surge
      light.surge = light.surge * 0.88
    end
    bench.light(i, level)
  end
end
