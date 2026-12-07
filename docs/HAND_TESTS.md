# Hand tests

## Auto track (round H HE)

### Pavement across from a set piece is dressed again   (about 1 min)
Launch: set TD5RE_AUTOTRACK_SEED=99991 && td5re.exe --DefaultTrack=60 --StartSpanOffset=868 --PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0
Do: watch (the AI drives your car); about 4 s after GO the car runs toward the STAGE 2 gantry.
Expect: just before the gantry the pavement on your LEFT has a railing and people walking on it (a set piece stands behind the buildings on your right).
If wrong: TD5RE_TG_SETPIECE_SIDE_FIX=0 (the old mirrored reservation: that left pavement is bare)

### No black gap where the roundabout splits off   (about 1 min)
Launch: set TD5RE_AUTOTRACK_SEED=99991 && td5re.exe --DefaultTrack=60 --StartSpanOffset=955 --PlayerIsAI=1 --DefaultOpponents=0 --AutoRace=1 --SkipIntro=1 --TutorialOverlay=0
Do: watch; about 5 s in the road splits round a grass island with a monument, the ring going off to the right.
Expect: the ground right of the road at the split is solid up to the kerb; no black wedge under the raised kerb on the right.
If wrong: TD5RE_TG_RA_MOUTH_GROUND=0 (the wedge comes back)
