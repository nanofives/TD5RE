# Hand tests

One entry per player-visible change. Launch from the game folder.

### AI cars get off walls (London)   (about 3 min)
Launch: td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=36 --DefaultOpponents=5 --Traffic=0 --Cops=0 --PlayerIsAI=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0
Do: watch the race for 3 minutes (your car drives itself); when a car ahead hits a wall, keep looking at it.
Expect: a car that stops against a wall steers away from it within about a second (it reverses first when it hit nose-in) and drives on; none sits on a wall for more than about 5 seconds.
If wrong: TD5RE_AI_WALL_RELEASE=0 (wall part), TD5RE_AI_LANE_AIM=0 (aim through forks and rejoins).
