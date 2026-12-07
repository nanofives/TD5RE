# Hand tests

One entry per player-visible change. Launch from the game folder.

### AI cars get off walls (London)   (about 3 min)
Launch: td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=36 --DefaultOpponents=5 --Traffic=0 --Cops=0 --PlayerIsAI=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0
Do: watch the race for 3 minutes (your car drives itself); when a car ahead hits a wall, keep looking at it.
Expect: a car that stops against a wall steers away from it within about a second (it reverses first when it hit nose-in) and drives on; none sits on a wall for more than about 5 seconds.
If wrong: TD5RE_AI_WALL_RELEASE=0 (wall part), TD5RE_AI_LANE_AIM=0 (aim through forks and rejoins).

### AI racing line on Pelton   (about 2 min)
Launch: td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=26 --PlayerIsAI=1 --DefaultOpponents=5 --Traffic=0 --Cops=0 --Windowed=1
Do: watch the race from the start until the leader finishes.
Expect: the six cars go round Pelton without crawling through the corners or spinning, and the leader finishes in about a minute.
If wrong: TD5RE_AI_SMART_LINE_EXCLUDE=0,3,9r,26,34,35,35r (the line off on Pelton and Rome, as before round H)

### AI brakes for your stopped car   (about 2 min)
Launch: td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=0 --DefaultOpponents=5 --Difficulty=0 --Traffic=0 --Cops=0 --Windowed=1
Do: drive past a few AI cars for about 40 s. Stop in the middle of your lane on a straight. Wait 20 s.
Expect: the cars that come up behind you slow down and steer round you; none hits you at speed.
If wrong: TD5RE_AI_YIELD_STOPPED=0
