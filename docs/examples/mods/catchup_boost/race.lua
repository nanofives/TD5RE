-- CATCH-UP BOOST: changes the race (script_scope "race", the default), so it counts in the
-- multiplayer mod check: every player must run the same version.
-- on_lap(slot, lap) fires when a car starts lap 2, 3, ... of a circuit race.
function on_lap(slot, lap)
  if is_player(slot) and place(slot) >= 4 then
    boost(slot, 110, 150)            -- +10 % drive force for 150 ticks (5 s)
    hud_text("CATCH-UP BOOST", 60)
  end
end
