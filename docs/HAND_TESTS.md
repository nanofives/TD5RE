# Hand tests

One entry per player-visible change: one launch command from the game folder, at most three steps, one thing to see.
Things a self-test row already proves are not listed here.

### Free roam: a traffic car stuck nose to nose fades away   (about 2 min)
Launch: td5re.exe --Roam=1 --RoamSpawn=-34.9086,-57.9263 --SkipIntro=1 --Windowed=1 --SFXVolume=0 --MusicVolume=0 --RadioVolume=0
Do: drive until a traffic car comes toward you on a narrow street; put your car in its lane, nose to nose, and stop.
Expect: the traffic car stops short of you, and after about 10 seconds it fades away (before: it stood there 2 minutes).
If wrong: TD5RE_ROAM_TRAFFIC_STANDOFF_S=0 (old 120 s hold), TD5RE_ROAM_TRAFFIC_ONCOMING_CM=160 (old: it did not stop for you)
