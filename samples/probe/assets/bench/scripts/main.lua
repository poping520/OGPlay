-- Probe 3D game script entry points, called by the engine once per loop and once per frame.
-- All randomness is seeded in reset() so every loop replays the same frames.

function reset()
  math.randomseed(2087)
  Signs.reset()
  Traffic.reset()
  Crowd.reset()
  Director.reset()
  collectgarbage("collect")
end

function update(frame)
  Director.update(frame)
  Signs.update(frame)
  Traffic.update(frame)
  Crowd.update(frame)
end
