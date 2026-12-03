-- FINAL LAP BANNER: presentation only (script_scope "cosmetic"): it may read the race and draw
-- text, never change the race, and it does not count in the multiplayer mod check.
local lap_start = {}   -- tick each car started its current lap
local best = {}        -- best lap per car, in ticks (30 ticks = 1 second)

local function note_lap(slot)
  local now = tick()
  if lap_start[slot] then
    local t = now - lap_start[slot]
    if best[slot] == nil or t < best[slot] then best[slot] = t end
  end
  lap_start[slot] = now
end

function on_race_start()
  for slot = 0, racers() - 1 do lap_start[slot] = 0 end
end

function on_lap(slot, lap)
  note_lap(slot)
  if is_player(slot) and lap == laps() then hud_text("FINAL LAP", 90) end
end

function on_finish(slot, place, ticks)
  note_lap(slot)
  if is_player(slot) and best[slot] then
    hud_text(string.format("BEST LAP %d.%02d", best[slot] // 30, (best[slot] % 30) * 100 // 30), 150)
  end
end
