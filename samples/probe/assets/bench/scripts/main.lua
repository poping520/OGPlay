-- Probe 3D game script entry points, called by the engine once per loop and once per frame.
-- All randomness is seeded in reset() so every loop replays the same frames.

function reset()
  math.randomseed(2087)
  Traffic.reset()
  Crowd.reset()
  Battle.reset()
  Director.reset()
  collectgarbage("collect")
end

function update(frame)
  Director.update(frame)
  Traffic.update(frame)
  Crowd.update(frame)
  Battle.update(frame)
end
