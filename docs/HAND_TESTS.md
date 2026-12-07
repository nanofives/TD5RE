# Hand tests

## Auto track (round H HE)

### Set piece keeps its own verge clear   (about 1 min)
Launch: cmd /c "set TD5RE_AUTOTRACK_SEED=99991&& td5re.exe --DefaultTrack=60 --StartSpanOffset=936 --PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0"
Do: watch (the AI drives your car); a low brown building (a set piece) passes on your right a few seconds in.
Expect: the pavement in front of the brown building is clear (no railing, no sign on it), and the left side across from it has its shopfronts.
If wrong: TD5RE_TG_SETPIECE_SIDE_FIX=0 (the old mirrored reservation: railing and sign in front of the piece)

### No black gap where the roundabout splits off   (about 1 min)
Launch: cmd /c "set TD5RE_AUTOTRACK_SEED=99991&& td5re.exe --DefaultTrack=60 --StartSpanOffset=955 --PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0"
Do: watch; about 5 s in the road splits round a grass island with a monument, the ring going off to the right.
Expect: the ground right of the road at the split is solid up to the kerb; no black wedge under the raised kerb on the right.
If wrong: TD5RE_TG_RA_MOUTH_GROUND=0 (the wedge comes back)
