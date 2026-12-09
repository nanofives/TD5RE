"""net_loopback.py -- round F FA: loopback netplay harness (host + N clients on 127.0.0.1).

    py -3.12 -I verify/net_loopback.py --row ffa-ls-clean-2p
    py -3.12 -I verify/net_loopback.py --row ffa-ls-burst20-4p --repeat 3
    py -3.12 -I verify/net_loopback.py --rows all --repeat 3
    py -3.12 -I verify/net_loopback.py --peers 3 --loss 5 --jitter 100 --dup 2 --tag custom

(A PowerShell runner would be the house style, but writing .ps1 is blocked by the managed policy on
this account, so the launch recipe lives here.)

What one run does
  * Copies td5re.exe + td5re.ini.default into verify/out/net_<tag>/r<k>/p<i>/ per peer, so INI and
    log/ are per peer (the game reads both next to its exe). The CWD stays the worktree (re/assets).
  * Host: TD5RE_NET_LOBBY=1 + TD5RE_NET_AUTOSTART=<peers> (fires START once every client joined).
    Clients: TD5RE_NET_LOBBY=join, Direct IP 127.0.0.1:<port>. With an impairment, every client
    dials its own UDP relay (below) instead of the host, so each client<->host path is impaired.
  * Every peer: TD5RE_NET_TEST_INPUT=1 (input = f(lockstep round, slot)), TD5RE_RACE_SEED pinned,
    TD5RE_TICK_HASH=1 to p<i>/tickhash.csv, --RaceTraceMaxSimTicks=<ticks> (quits after the cap),
    windowed, sent to the back, RT off, minimum graphics, all audio muted.
  * Verdict: every peer's tick-hash rows identical on their common prefix (>= ticks - 2 rows), and,
    with --ref, identical to the reference run's rows (loss/jitter must not change the sim at all).
    Reads the [NETSTAT] line of each peer's log/engine.log (worst round wait, re-sends, ...).

The relay ("shim"): one UDP socket the client dials + one upstream socket to the host. Per
direction: Bernoulli loss (--loss %), or Gilbert-Elliott burst loss (--loss % with --burst <mean
burst length>), fixed --delay ms + uniform --jitter ms per datagram (so datagrams reorder), and
--dup % duplicates sent again after a further random delay. Seeded (--shim-seed).

Prints one line per row as it finishes: "[N/M] <row> PASS|FAIL ...".
Exit code 0 = every row passed.
"""
import argparse
import ctypes
import heapq
import os
import random
import re
import select
import shutil
import socket
import subprocess
import sys
import threading
import time

WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(WT, "verify", "out")
GFX = ["--Lighting=0", "--Quality=0", "--SunShadows=0", "--Reflections=0", "--WetRoads=0",
       "--StreetLights=0", "--CarLights=0", "--LegacyShadows=0", "--GIQuality=0",
       "--ShadowRays=0", "--ReflectionQuality=0", "--CarShadows=0", "--VFX=0",
       "--WorldBillboards=0", "--FoliageAA=0", "--RenderScale=50"]
MUTE = ["--SFXVolume=0", "--MusicVolume=0", "--RadioVolume=0"]

# name -> (peers, loss %, burst, delay ms, jitter ms, dup %, extra)
ROWS = {
    "ffa-ls-clean-2p":      dict(peers=2),
    "ffa-ls-clean-4p":      dict(peers=4),
    "ffa-ls-loss5-2p":      dict(peers=2, loss=5),
    "ffa-ls-loss5-4p":      dict(peers=4, loss=5),
    "ffa-ls-burst20-2p":    dict(peers=2, loss=20, burst=4),
    "ffa-ls-burst20-4p":    dict(peers=4, loss=20, burst=4),
    "ffa-ls-jitter100-2p":  dict(peers=2, delay=5, jitter=100),
    "ffa-ls-jitter100-4p":  dict(peers=4, delay=5, jitter=100),
    "ffa-ls-dup-2p":        dict(peers=2, dup=10, jitter=20),
    "ffa-ls-mix-4p":        dict(peers=4, loss=10, burst=3, jitter=60, dup=5),
    # one client quits cleanly at half the race (DXPDISCONNECT path) / is killed (silence path)
    "ffa-ls-leave-3p":      dict(peers=3, leave=1),
    "ffa-ls-kill-3p":       dict(peers=3, kill=1),
    # the client runs a sim knob the host does not: the join must be refused (JOIN_NAK 5), no race
    # every datagram both ways lost for 3 s mid-race (under the 4 s drop): the race must resume and
    # still equal the clean run; frames are dumped so the WAITING FOR overlay can be looked at
    "ffa-ls-blackout3s-2p": dict(peers=2, blackout=(22.0, 3.0), framedump=1),
    "ffa-ls-knobs-2p":      dict(peers=2, client_env={"TD5RE_ACTOR_ORDER_FAITHFUL": "0"}, refuse=5),
    # the host runs a race-affecting mod (car + tuning) the client lacks: refused (JOIN_NAK 6)
    "ffa-ls-mods-sim-2p":   dict(peers=2, host_mods=["example_car_pack"], refuse=6),
    # only a cosmetic mod differs (hub textures): the join goes through, the race matches the clean run
    "ffa-ls-mods-cos-2p":   dict(peers=2, host_mods=["viper_gold_hubs"], ref="ffa-ls-clean-2p"),
    # ---- feature 2: COP CHASE over the net (mode 3). host_env reaches the host only (it composes
    # the replicated config); all_env reaches every peer (sim-affecting, part of the knob hash).
    # Each row also requires the cop-chase log lines (roles, arrests, infections, results) to be
    # IDENTICAL on every peer, and the race to end the same way everywhere.
    "ffa-cc-random-2p":     dict(peers=2, host_env={"TD5RE_NET_FORCE_MODE": "3"}, cc=1),
    "ffa-cc-random-4p":     dict(peers=4, host_env={"TD5RE_NET_FORCE_MODE": "3"}, cc=1),
    # host-picked roles: slots 1+2 cops, 0+3 suspects; both suspects arrested -> race ends
    "ffa-cc-roles-4p":      dict(peers=4, host_env={"TD5RE_NET_FORCE_MODE": "3", "TD5RE_NET_FORCE_COP_WIN": "0", "TD5RE_NET_FORCE_COP_MASK": "6"},
                                 all_env={"TD5RE_TEST_ARREST": "300:0,420:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"}, cc=1, ends=1, max_wall=75,
                                 expect=["net cop roles from the host: cops 0x6", "wanted_arrest: suspect slot=0",
                                         "wanted_arrest: suspect slot=3", "suspects arrested -> race end"]),
    # INFECT: slot 0 cop, the three suspects arrested one by one -> converted -> cops win
    "ffa-cc-infect-4p":     dict(peers=4, host_env={"TD5RE_NET_FORCE_MODE": "3", "TD5RE_NET_FORCE_COP_WIN": "0", "TD5RE_NET_FORCE_COP_MASK": "1",
                                                    "TD5RE_NET_FORCE_INFECT": "1"},
                                 all_env={"TD5RE_TEST_ARREST": "300:1,360:2,420:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"}, cc=1, ends=1, max_wall=75,
                                 expect=["INFECT: slot=1 converted", "INFECT: slot=2 converted",
                                         "INFECT: slot=3 converted", "all suspects converted to cops -> race end"]),
    # results screen: the suspect is arrested, the race ends and both peers stay on the
    # COPS / SUSPECTS results (no quit on finish); frames are dumped for a look
    # (ending rows stay on the results screen: a host that quit the moment its results were built
    #  left a client under burst loss short of the last rounds, a harness artifact, not the game)
    "ffa-cc-results-2p":    dict(peers=2, host_env={"TD5RE_NET_FORCE_MODE": "3", "TD5RE_NET_FORCE_COP_WIN": "0",
                                                    "TD5RE_NET_FORCE_COP_MASK": "1"},
                                 all_env={"TD5RE_TEST_ARREST": "300:1", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"},
                                 cc=1, ends=1, framedump=1, max_wall=75, gfx_full=1,
                                 expect=["wanted_arrest: suspect slot=1", "suspects arrested -> race end"]),
    # ---- feature 4: PAUSE AND RESUME. A paused round and the resume 3-2-1 freeze the sim (no
    # tick-hash row), so a paused race must hash exactly like the clean run, and every peer
    # must log the same NET PAUSE on/off ticks and the same countdown.
    "ffa-pause-2p":         dict(peers=2, all_env={"TD5RE_NET_TEST_PAUSE": "1:400:500"}, no_ref=1,
                                 cc=1, expect=["NET PAUSE: on at sim tick", "by slot 1",
                                               "-> resume countdown", "Resume countdown: GO"]),
    # two players pause, overlapping, under burst loss; one pause covers the other's resume
    "ffa-pause-4p":         dict(peers=4, no_ref=1, all_env={"TD5RE_NET_TEST_PAUSE": "2:400:460,0:450:520"},
                                 cc=1, expect=["NET PAUSE: on", "-> resume countdown", "Resume countdown: GO"]),
    "ffa-pause-burst20-4p": dict(peers=4, loss=20, burst=4, ref="ffa-pause-4p",
                                 all_env={"TD5RE_NET_TEST_PAUSE": "2:400:460,0:450:520"},
                                 cc=1, expect=["NET PAUSE: on", "-> resume countdown", "Resume countdown: GO"]),
    # the pausing player is killed while holding the pause: the host drops it, the pause
    # ends, the others get the 3-2-1 and finish the race
    "ffa-pause-kill-3p":    dict(peers=3, kill=1, kill_after=24, all_env={"TD5RE_NET_TEST_PAUSE": "2:300:99999"},
                                 cc=1, expect=["NET PAUSE: on", "-> resume countdown"]),
    # host-only pause: the client's pause request is stripped at the host merge
    "ffa-pause-hostonly-2p": dict(peers=2, ref="ffa-ls-clean-2p", all_env={"TD5RE_NET_TEST_PAUSE": "1:400:500"},
                                  host_env={"TD5RE_NET_PAUSE_HOST_ONLY": "1"}, cc=1, expect_none=["NET PAUSE: on"]),
    # ---- follow-up: pause-menu race actions ride the lockstep (TD5RE_NET_TEST_ACTION=
    # "slot:round:code", 1 RESTART (host only), 2 BACK TO LOBBY, 3 END RACE). Every peer must log
    # the same NET ACTION line and keep identical tick hashes (the restarted race included).
    "ffa-act-restart-2p":   dict(peers=2, no_ref=1, all_env={"TD5RE_NET_TEST_ACTION": "0:400:1"},
                                 cc=1, expect=["NET ACTION: RESTART"]),
    "ffa-act-restart-burst20-4p": dict(peers=4, loss=20, burst=4, no_ref=1,
                                 all_env={"TD5RE_NET_TEST_ACTION": "0:400:1"},
                                 cc=1, expect=["NET ACTION: RESTART"]),
    "ffa-act-lobby-2p":     dict(peers=2, no_ref=1, all_env={"TD5RE_NET_TEST_ACTION": "1:400:2"},
                                 cc=1, ends=1, max_wall=60, expect=["NET ACTION: BACK TO LOBBY"]),
    "ffa-act-lobby-burst20-4p": dict(peers=4, loss=20, burst=4, no_ref=1,
                                 all_env={"TD5RE_NET_TEST_ACTION": "2:400:2"},
                                 cc=1, ends=1, max_wall=60, expect=["NET ACTION: BACK TO LOBBY"]),
    "ffa-act-endrace-2p":   dict(peers=2, no_ref=1, all_env={"TD5RE_NET_TEST_ACTION": "1:400:3",
                                                             "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"},
                                 cc=1, ends=1, max_wall=75, expect=["NET ACTION: END RACE"]),
    "ffa-act-endrace-burst20-4p": dict(peers=4, loss=20, burst=4, no_ref=1,
                                 all_env={"TD5RE_NET_TEST_ACTION": "3:400:3",
                                          "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"},
                                 cc=1, ends=1, max_wall=75, expect=["NET ACTION: END RACE"]),
    "ffa-cc-infect-burst20-4p": dict(peers=4, loss=20, burst=4, ref="ffa-cc-infect-4p",
                                 host_env={"TD5RE_NET_FORCE_MODE": "3", "TD5RE_NET_FORCE_COP_WIN": "0", "TD5RE_NET_FORCE_COP_MASK": "1",
                                           "TD5RE_NET_FORCE_INFECT": "1"},
                                 all_env={"TD5RE_TEST_ARREST": "300:1,360:2,420:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"}, cc=1, ends=1, max_wall=75,
                                 expect=["INFECT: slot=3 converted", "all suspects converted to cops -> race end"]),
    # ---- round G GB item 1: a dropped player's car is driven by the AI from the drop round on,
    # on every peer at the same sim tick, and keeps racing (its span high-water climbs).
    "g-gb-drop-ai-3p":      dict(peers=3, kill=1, cc=1, drop_ai=2,
                                 expect=["NET DRIVER: slot 2 -> AI"]),
    "g-gb-drop-ai-burst20-3p": dict(peers=3, kill=1, loss=20, burst=4, no_ref=1, cc=1, drop_ai=2,
                                 expect=["NET DRIVER: slot 2 -> AI"]),
    # deterministic drop (host drops slot 2 at round 300: TD5RE_NET_TEST_DROP), so 3 runs repeat;
    # the host then ends the race (END RACE at round 900): the dropped player who never came
    # back is DNF (Mariano 2026-12-06), the AI's run does not count
    "g-gb-drop-dnf-3p":     dict(peers=3, victim=1, cc=1, drop_ai=2, ends=1, max_wall=90,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300"},
                                 all_env={"TD5RE_NET_TEST_ACTION": "0:900:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET ACTION: END RACE", "NET DNF: slot 2"]),
    # TD5RE_NET_DROP_RESULT=1: the AI's run counts for the slot (no DNF)
    "g-gb-drop-airesult-3p": dict(peers=3, victim=1, cc=1, drop_ai=2, ends=1, max_wall=90,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300"},
                                 all_env={"TD5RE_NET_TEST_ACTION": "0:900:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0",
                                          "TD5RE_NET_DROP_RESULT": "1"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET ACTION: END RACE"], expect_none=["NET DNF:"]),
    # ---- round G GB item 1: REJOIN. The host drops slot 2 at round 300; 20 s after the start the
    # harness closes that player and starts a NEW process under the same nickname (a player who
    # crashed and restarted). It replays the race from round 0 and takes its car back at round
    # 1100 (pinned so 3 runs repeat). Proof of sync: its tick-hash rows equal the host's, all of
    # them (the replayed ones too), and every peer hands the car back at the same sim tick.
    "g-gb-rejoin-3p":       dict(peers=3, victim=1, cc=1, rejoin=20, ticks=1600,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300", "TD5RE_NET_TEST_REJOIN_ROUND": "1100"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET DRIVER: slot 2 -> player"]),
    # (rejoin at 30 s: under loss the race starts later, and the victim must be past its
    #  pinned drop round 300 before the harness closes it, or the drop round varies by run)
    "g-gb-rejoin-burst20-3p": dict(peers=3, victim=1, cc=1, rejoin=30, ticks=1600, loss=20, burst=4, no_ref=1,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300", "TD5RE_NET_TEST_REJOIN_ROUND": "1100"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET DRIVER: slot 2 -> player"]),
    # ---- round G GB item 2: the DEFAULT 10 s drop. Client 2 loses every datagram both ways from
    # 22 s on: the others show WAITING FOR Peer2 (DROPPED IN N S) and the host drops it after
    # 10 s of silence; the race goes on with the AI driving that car.
    "g-gb-timeout10-3p":    dict(peers=3, blackout_client=2, blackout=(22.0, 30.0), victim=1, cc=1, ticks=1400,
                                 all_env={"TD5RE_NET_DROP_MS": "10000"}, framedump=1,
                                 expect=["NET DRIVER: slot 2 -> AI"], drop_wait=(9500, 11500),
                                 expect_log=[(1, "frontend.log", "net wait overlay: WAITING FOR Peer2")]),
    # ---- round G GB item 3: INPUT DELAY. 40 ms each way on every client link (80 ms round
    # trip): the host must pick 2 rounds from its lobby pings and the race must stay in sync.
    "g-gb-delay-auto-2p":   dict(peers=2, delay=40, no_ref=1, delay_auto=80),
    "g-gb-delay-auto-4p":   dict(peers=4, delay=40, jitter=10, no_ref=1, delay_auto=80),
    # forced by the host knob, then the same forced delay under 20% burst loss: identical sim
    "g-gb-delay-forced-4p": dict(peers=4, no_ref=1, host_env={"TD5RE_NET_INPUT_DELAY": "3"},
                                 expect_log=[(0, "engine.log", "input delay: 3 round(s) (forced")]),
    "g-gb-delay-forced-burst20-4p": dict(peers=4, loss=20, burst=4, ref="g-gb-delay-forced-4p",
                                 host_env={"TD5RE_NET_INPUT_DELAY": "3"},
                                 expect_log=[(0, "engine.log", "input delay: 3 round(s) (forced")]),
    # a rejoin with input delay 2: the rejoiner submits its first inputs 2 rounds early
    "g-gb-rejoin-delay2-3p": dict(peers=3, victim=1, cc=1, rejoin=20, ticks=1600, no_ref=1,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300", "TD5RE_NET_TEST_REJOIN_ROUND": "1100",
                                           "TD5RE_NET_INPUT_DELAY": "2"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET DRIVER: slot 2 -> player"]),
    # ---- round G GB item 4: MODS. The host runs a race-affecting mod the client lacks: the client is
    # refused (JOIN_NAK 6 with a download token), is offered the mod, accepts (dev knob), downloads
    # it into mods/, reloads, joins again and races in sync. Its mods/ ends with the mod and no .download.
    "g-gb-mods-dl-2p":      dict(peers=2, host_mods=["example_car_pack"], no_ref=1,
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1"},
                                 mods_after={1: ["example_car_pack", "example_car_pack/mod.json"]},
                                 mods_absent={1: [".download"]},
                                 expect_log=[(1, "engine.log", "mods download: installed example_car_pack"),
                                             (0, "engine.log", "mods share: download token")]),
    # the player says NO: refused, nothing downloaded
    "g-gb-mods-decline-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "0"},
                                 mods_empty=[1], expect_log=[(1, "frontend.log", "mods download: the player said NO")]),
    # the host sends a bad offer / bad bytes (dev tamper): the client refuses the download and
    # leaves its mods/ exactly as it was (empty; .download removed)
    "g-gb-mods-bad-traversal-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 host_env={"TD5RE_NET_TEST_MODS_TAMPER": "traversal"},
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1"}, mods_empty=[1],
                                 expect_log=[(1, "engine.log", "mods download: refused: example_car_pack: path leaves the mod folder")]),
    "g-gb-mods-bad-reserved-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 host_env={"TD5RE_NET_TEST_MODS_TAMPER": "reserved"},
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1"}, mods_empty=[1],
                                 expect_log=[(1, "engine.log", "mods download: refused: example_car_pack: Windows reserved name")]),
    "g-gb-mods-bad-ext-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 host_env={"TD5RE_NET_TEST_MODS_TAMPER": "ext"},
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1"}, mods_empty=[1],
                                 expect_log=[(1, "engine.log", "mods download: refused: example_car_pack: file type not allowed")]),
    "g-gb-mods-bad-cap-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 host_env={"TD5RE_NET_TEST_MODS_TAMPER": "cap"},
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1", "TD5RE_NET_MOD_DL_MAX_MB": "16"}, mods_empty=[1],
                                 expect_log=[(1, "engine.log", "over the 16 MB limit")]),
    "g-gb-mods-bad-hash-2p": dict(peers=2, host_mods=["example_car_pack"], refuse=6,
                                 host_env={"TD5RE_NET_TEST_MODS_TAMPER": "hash"},
                                 client_env={"TD5RE_NET_TEST_MODS_ACCEPT": "1"}, mods_empty=[1],
                                 expect_log=[(1, "engine.log", "does not match its checksum")]),
    # ---- rejoin measurements (orchestrator 2026-12-06): catch-up 5 and 15 minutes into a race
    # (READY lines give the replay speed; the host's wait_max shows the race did not wait)
    "g-gb-rejoin-5min-3p":  dict(peers=3, victim=1, cc=1, rejoin=310, ticks=12000, timeout=700,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300"},
                                 all_env={"TD5RE_NET_DROP_AI": "0"},   # parked: the AI would finish 4 laps first
                                 expect=["NET DRIVER: slot 2 -> player"]),
    "g-gb-rejoin-15min-3p": dict(peers=3, victim=1, cc=1, rejoin=910, ticks=30000, timeout=1500,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300"},
                                 all_env={"TD5RE_NET_DROP_AI": "0"},   # parked: the AI would finish 4 laps first
                                 expect=["NET DRIVER: slot 2 -> player"]),
    # another player is dropped while the rejoiner waits for its takeover round
    "g-gb-rejoin-otherdrop-4p": dict(peers=4, victim=1, also_dropped=[1], cc=1, rejoin=20, ticks=1600,
                                 host_env={"TD5RE_NET_TEST_DROP": "3:300,1:900", "TD5RE_NET_TEST_REJOIN_ROUND": "1300"},
                                 expect=["NET DRIVER: slot 3 -> AI", "NET DRIVER: slot 1 -> AI",
                                         "NET DRIVER: slot 3 -> player"]),
    # the rejoined player is dropped a second time: the AI takes the car again
    "g-gb-rejoin-redrop-3p": dict(peers=3, victim=1, cc=1, rejoin=20, ticks=1700, rj_min_rows=1390,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300,2:1400", "TD5RE_NET_TEST_REJOIN_ROUND": "1100"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET DRIVER: slot 2 -> player"],
                                 expect_count=[("NET DRIVER: slot 2 -> AI at", 2)]),
    # the race ends while the rejoiner still replays it (replay capped at 40 rounds/s, END RACE
    # at round 1100): it leaves the replay to the lobby like everyone, the host keeps it in the
    # lobby, the race lists it DNF; its rows equal the host's as far as it got
    "g-gb-rejoin-raceend-3p": dict(peers=3, victim=1, cc=1, rejoin=30, ticks=1600, rj_ends=1, ends=1, max_wall=110,
                                 host_env={"TD5RE_NET_TEST_DROP": "2:300"},
                                 client_env={"TD5RE_NET_TEST_REPLAY_RATE": "40"},
                                 all_env={"TD5RE_NET_TEST_ACTION": "0:1100:3", "TD5RE_TRACE_CAP_QUIT_ON_FINISH": "0"},
                                 expect=["NET DRIVER: slot 2 -> AI", "NET ACTION: END RACE", "NET DNF: slot 2"],
                                 expect_log=[(3, "engine.log", "rejoin: the race ended during the replay"),
                                             (3, "race.log", "NET ACTION: BACK TO LOBBY"),
                                             (0, "engine.log", "replayed it: it comes back to the lobby")]),
    # TD5RE_NET_DROP_AI=0: the old behaviour, the dropped car gets no driver at all
    "g-gb-drop-noai-3p":    dict(peers=3, kill=1, cc=1, all_env={"TD5RE_NET_DROP_AI": "0"},
                                 expect_none=["NET DRIVER:"]),
}
# The clean run of the same peer count is the reference for the impaired rows.
REF_OF = {"2": "ffa-ls-clean-2p", "3": None, "4": "ffa-ls-clean-4p"}


def send_to_back(title, deadline):
    u = ctypes.windll.user32
    while time.time() < deadline:
        h = u.FindWindowW(None, title)
        if h:
            u.SetWindowPos(h, 1, 0, 0, 0, 0, 0x0013)   # HWND_BOTTOM | NOSIZE|NOMOVE|NOACTIVATE
            return True
        time.sleep(0.2)
    return False


def close_window(title):
    u = ctypes.windll.user32
    h = u.FindWindowW(None, title)
    if h:
        u.PostMessageW(h, 0x0010, 0, 0)   # WM_CLOSE
        return True
    return False


def free_udp_port(start):
    for p in range(start, start + 400):
        ok = True
        for _ in range(1):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                s.bind(("127.0.0.1", p))
            except OSError:
                ok = False
            finally:
                s.close()
        if ok:
            return p
    raise RuntimeError("no free UDP port")


class Impair:
    def __init__(self, loss=0.0, burst=0.0, delay=0.0, jitter=0.0, dup=0.0, seed=1, blackout=None):
        self.loss, self.burst, self.delay, self.jitter, self.dup = loss, burst, delay, jitter, dup
        self.blackout = blackout          # (start s, length s) after the relay starts: lose everything
        self.t0 = time.time()
        self.rng = random.Random(seed)
        self.bad = {"up": False, "down": False}
        self.bad_since = {"up": 0.0, "down": 0.0}

    def active(self):
        return self.loss > 0 or self.delay > 0 or self.jitter > 0 or self.dup > 0 or self.blackout

    def lost(self, d):
        if self.blackout:
            t = time.time() - self.t0
            if self.blackout[0] <= t < self.blackout[0] + self.blackout[1]:
                return True
        p = self.loss / 100.0
        if p <= 0:
            return False
        if self.burst and self.burst > 1:
            # Gilbert-Elliott: everything in BAD is lost; mean bad run = burst; bad share = p.
            p_bg = 1.0 / self.burst
            p_gb = p * p_bg / max(1e-9, 1.0 - p)
            # round G GB: the burst state moves per datagram, so on a near-idle link (a join
            # request every 500 ms) one "4-datagram" burst lasted seconds and ate all 12 join
            # attempts. A burst is capped at 0.5 s of wall time: in a race (30 datagrams/s)
            # bursts stay ~130 ms as before, an idle link no longer goes dark for seconds.
            now = time.time()
            if self.bad[d]:
                if self.rng.random() < p_bg or now - self.bad_since[d] > 0.5:
                    self.bad[d] = False
            elif self.rng.random() < p_gb:
                self.bad[d] = True
                self.bad_since[d] = now
            return self.bad[d]
        return self.rng.random() < p

    def delay_s(self):
        return (self.delay + self.rng.uniform(0, self.jitter)) / 1000.0


class Relay(threading.Thread):
    """UDP relay between ONE client and the host, impairing both directions."""

    def __init__(self, listen_port, host_port, imp):
        super().__init__(daemon=True)
        self.imp = imp
        self.ls = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.ls.bind(("127.0.0.1", listen_port))
        self.us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.us.bind(("127.0.0.1", 0))
        self.host = ("127.0.0.1", host_port)
        self.client = None
        self.q = []
        self.seq = 0
        self.stop = False
        self.st = {"up": 0, "down": 0, "up_lost": 0, "down_lost": 0, "dups": 0}

    def _sched(self, sock, data, addr, d):
        self.st[d] += 1
        if self.imp.lost(d):
            self.st[d + "_lost"] += 1
            return
        now = time.perf_counter()
        self.seq += 1
        heapq.heappush(self.q, (now + self.imp.delay_s(), self.seq, sock, data, addr))
        if self.imp.dup > 0 and self.imp.rng.random() < self.imp.dup / 100.0:
            self.seq += 1
            self.st["dups"] += 1
            heapq.heappush(self.q, (now + self.imp.delay_s() + self.imp.rng.uniform(0, 0.03),
                                    self.seq, sock, data, addr))

    def run(self):
        while not self.stop:
            now = time.perf_counter()
            while self.q and self.q[0][0] <= now:
                _, _, sock, data, addr = heapq.heappop(self.q)
                if addr:
                    try:
                        sock.sendto(data, addr)
                    except OSError:
                        pass
            to = 0.005
            if self.q:
                to = max(0.0, min(to, self.q[0][0] - now))
            try:
                r, _, _ = select.select([self.ls, self.us], [], [], to)
            except OSError:
                break
            for s in r:
                try:
                    data, src = s.recvfrom(4096)
                except OSError:
                    continue   # WSAECONNRESET from an ICMP port-unreachable
                if s is self.ls:
                    self.client = src
                    self._sched(self.us, data, self.host, "up")
                else:
                    self._sched(self.ls, data, self.client, "down")

    def close(self):
        self.stop = True
        self.join(2)
        self.ls.close()
        self.us.close()


def peer_env(i, title, hashfile, seed, role, autostart, extra):
    e = {k: v for k, v in os.environ.items() if not k.startswith("TD5RE_")}
    e.update({
        "TD5RE_RT": "0",
        "TD5RE_WINDOW_TITLE": title,
        "TD5RE_TICK_HASH": "1",
        "TD5RE_TICK_HASH_FILE": hashfile,
        "TD5RE_RACE_SEED": str(seed),
        "TD5RE_NET_TEST_INPUT": "1",
        "TD5RE_NET_DROP_MS": "4000",
        "TD5RE_NET_BIND_ADDR": "127.0.0.1",   # loopback-only sockets: no firewall prompt
        "TD5RE_NET_LOBBY": "1" if role == "host" else "join",
    })
    if role == "host":
        e["TD5RE_NET_AUTOSTART"] = str(autostart)
    for k, v in extra.items():
        e[k if k.startswith("TD5RE_") else "TD5RE_" + k] = v
    return e


def read_hash_rows(path):
    rows, heads = [], []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for ln in f:
                ln = ln.strip()
                if not ln:
                    continue
                if ln.startswith("#"):
                    heads.append(ln)
                    continue
                p = ln.split(",")
                if len(p) >= 6:
                    # seq, simtick, phase, hash (cam + rand columns are render-side, not compared)
                    rows.append((p[0], p[1], p[2], p[5]))
    except FileNotFoundError:
        pass
    return rows, heads


PEERS = os.path.join(OUT, "net_peers")


PEER_COLORS = [0xE03030, 0x2060E0, 0x30B040, 0xE0C020, 0xA040D0, 0xF08020]


def write_peer_ini(pdir, ini_src, i, name_index=None):
    """td5re.ini for peer i: its own nickname (Peer<i>) and car colour, so names and
    colours are distinguishable on every machine (feature 3)."""
    with open(ini_src, "r", encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    out, sect = [], ""
    for ln in lines:
        st = ln.strip()
        if st.startswith("[") and st.endswith("]"):
            sect = st
        key = st.split("=", 1)[0].strip().lower() if "=" in st else ""
        if sect == "[Network]" and key == "nickname":
            continue
        if sect == "[CarSelection]" and key == "td6paintcolor":
            continue
        out.append(ln)
        if st == "[Network]":
            out.append("Nickname=Peer%d" % (i if name_index is None else name_index))
        if st == "[CarSelection]":
            out.append("TD6PaintColor=%d" % PEER_COLORS[i % len(PEER_COLORS)])
    crlf = chr(13) + chr(10)
    with open(os.path.join(pdir, "td5re.ini"), "w", encoding="utf-8", newline="") as f:
        f.write(crlf.join(out) + crlf)


def prepare_peer_dir(pdir, exe_src, ini_src):
    """Reset a fixed peer folder for a new run. Returns an error text, or "" on success."""
    os.makedirs(pdir, exist_ok=True)
    try:
        exe = os.path.join(pdir, "td5re.exe")
        shutil.copy2(exe_src, exe)   # same path every run: the firewall has seen it
        shutil.copy2(ini_src, os.path.join(pdir, "td5re.ini.default"))
        for name in os.listdir(pdir):
            full = os.path.join(pdir, name)
            if name in ("td5re.exe", "td5re.ini.default"):
                continue
            if os.path.isdir(full):
                shutil.rmtree(full)
            else:
                os.remove(full)
        os.makedirs(os.path.join(pdir, "mods"))   # each peer's own (empty) mods folder
    except OSError as ex:
        return "cannot reset %s: %s" % (pdir, ex)
    return ""


def collect_peer_dir(pdir, dest):
    """Copy a finished peer's log/, tickhash.csv and framedumps to the row folder."""
    os.makedirs(dest, exist_ok=True)
    for name in os.listdir(pdir):
        full = os.path.join(pdir, name)
        if name == "log" and os.path.isdir(full):
            shutil.copytree(full, os.path.join(dest, "log"), dirs_exist_ok=True)
        elif name == "tickhash.csv" or (name.startswith("fd_") and name.endswith(".png")):
            shutil.copy2(full, os.path.join(dest, name))
    if not os.path.exists(os.path.join(dest, "tickhash.csv")):
        open(os.path.join(dest, "tickhash.csv"), "w").close()   # read as EMPTY-HASH, never as a pass
    return dest


def stale_processes(rdir):
    """PIDs of td5re.exe processes whose command line points into rdir (an earlier run's leftovers)."""
    try:
        out = subprocess.run(["powershell", "-NoProfile", "-Command",
                              "Get-CimInstance Win32_Process -Filter \"Name='td5re.exe'\" | "
                              "ForEach-Object { \"$($_.ProcessId)`t$($_.CommandLine)\" }"],
                             capture_output=True, text=True, timeout=30).stdout
    except Exception:
        return []
    key = os.path.normcase(os.path.abspath(rdir))
    pids = []
    for ln in out.splitlines():
        if "\t" in ln:
            pid, cmd = ln.split("\t", 1)
            if key in os.path.normcase(cmd):
                pids.append(pid.strip())
    return pids


def names_log(peerdir):
    """feature 3: the race names + colours every peer logs at InitRace (NET NAMES)."""
    out = []
    try:
        with open(os.path.join(peerdir, "log", "race.log"), "r", encoding="utf-8", errors="replace") as f:
            for ln in f:
                if "NET NAMES:" in ln:
                    out.append(ln.strip()[ln.strip().find("NET NAMES:"):])
    except FileNotFoundError:
        pass
    return out


CC_KEYS = ("NET DNF:", "NET DRIVER:", "NET ACTION:", "NET PAUSE:", "Resume countdown", "RANDOM COP assigned", "net cop roles", "COP CHASE RESULT", "wanted_arrest:",
           "INFECT: slot=", "Cop chase", "TEST ARREST: tick")


def cclog(peerdir):
    """Cop-chase decisions in race.log, in order: must be identical on every peer."""
    out = []
    try:
        with open(os.path.join(peerdir, "log", "race.log"), "r", encoding="utf-8", errors="replace") as f:
            for ln in f:
                if any(k in ln for k in CC_KEYS) and "queued" not in ln:
                    out.append(ln.strip())
    except FileNotFoundError:
        pass
    return out


def netstat(peerdir):
    out = []
    try:
        with open(os.path.join(peerdir, "log", "engine.log"), "r", encoding="utf-8", errors="replace") as f:
            for ln in f:
                if "[NETSTAT]" in ln or "lockstep: dropping" in ln or "connection lost" in ln or "READY" in ln \
                        or "Join rejected" in ln or "JOIN_NAK" in ln or "sim knob hash" in ln                         or "mods:" in ln:
                    out.append(ln.strip())
    except FileNotFoundError:
        pass
    return out


def stat_fields(line):
    d = {}
    for m in re.finditer(r"(\w+)=([0-9.]+)", line):
        d[m.group(1)] = m.group(2)
    return d


def run_once(cfg, tag, k, args):
    peers = cfg["peers"]
    rdir = os.path.join(OUT, "net_" + tag, "r%d" % k)
    # A game process from an earlier (killed) run that still holds this folder would make the new
    # run's files unreadable or empty: refuse to run instead of producing a pass or a guess.
    stale = stale_processes(rdir) + stale_processes(PEERS)
    if stale:
        return dict(verdict="STALE-PROCESS", detail="pids %s still run from %s" % (stale, rdir))
    if os.path.isdir(rdir):
        try:
            shutil.rmtree(rdir)
        except OSError as ex:
            return dict(verdict="STALE-FOLDER", detail="cannot clear %s: %s" % (rdir, ex))
    os.makedirs(rdir)
    exe_src = os.path.join(WT, args.exe)
    ini_src = os.path.join(WT, "td5re.ini.default")
    base = free_udp_port(37150 + (os.getpid() % 40) * 10)
    host_port = base
    imp_on = any(cfg.get(x, 0) for x in ("loss", "delay", "jitter", "dup", "blackout"))
    relays, procs, titles, pdirs = [], [], [], []
    lp_of = {}
    ticks = cfg.get("ticks", args.ticks)
    t0 = time.time()
    rj_proc, rj_dir, rj_title = None, None, None
    try:
        # FIXED exe folders, the same paths every run (verify/out/net_peers/p0..p5): a new exe
        # path per run is what made Windows ask about the firewall again and again. The run's
        # artifacts are copied to the row folder (rdir/p<i>) afterwards.
        for i in range(peers):
            pdir = os.path.join(PEERS, "p%d" % i)
            prep = prepare_peer_dir(pdir, exe_src, ini_src)
            if prep:
                return dict(verdict="STALE-FOLDER", detail=prep)
            write_peer_ini(pdir, ini_src, i)
            if i == 0:
                for mname in cfg.get("host_mods", []):
                    shutil.copytree(os.path.join(WT, "docs", "examples", "mods", mname),
                                    os.path.join(pdir, "mods", mname))
            pdirs.append(pdir)
        for i in range(peers):
            role = "host" if i == 0 else "client"
            port = host_port
            if role == "client" and imp_on:
                lp = free_udp_port(host_port + 1 + i)
                bo = cfg.get("blackout")
                if cfg.get("blackout_client") and cfg["blackout_client"] != i:
                    bo = None            # round G GB: only that client's link goes dark
                imp = Impair(cfg.get("loss", 0), cfg.get("burst", 0), cfg.get("delay", 0),
                             cfg.get("jitter", 0), cfg.get("dup", 0), seed=args.shim_seed * 100 + i,
                             blackout=bo)
                r = Relay(lp, host_port, imp)
                r.start()
                relays.append(r)
                lp_of[i] = lp
                port = lp
            title = "ffa_%s_r%d_p%d" % (tag, k, i)
            cap = ticks
            if cfg.get("leave") and i == peers - 1:
                cap = ticks // 2
            argv = [os.path.join(pdirs[i], "td5re.exe"), "--Windowed=1", "--Width=480", "--Height=270",
                    "--SkipIntro=1", "--StartScreen=11", "--GamePort=%d" % port,
                    "--RaceTraceMaxSimTicks=%d" % cap] + GFX + MUTE
            if cfg.get("gfx_full"):   # frontend framedumps crop below RenderScale 100
                argv = [a for a in argv if not a.startswith("--RenderScale")] + ["--RenderScale=100"]
            extra = dict(x.split("=", 1) for x in args.extra if "=" in x)
            if role == "client":
                extra.update(cfg.get("client_env", {}))
            if role == "host":
                # round G GB item 3: an impaired link picks an input delay, which changes the
                # first rounds' inputs; rows compared to the clean run keep the delay at 0
                if not cfg.get("delay_auto"):
                    extra.setdefault("TD5RE_NET_INPUT_DELAY", "0")
                extra.update(cfg.get("host_env", {}))
            extra.update(cfg.get("all_env", {}))
            if cfg.get("framedump"):
                extra["TD5RE_FRAMEDUMP"] = os.path.join(pdirs[i], "fd_%05d.png")
                extra["TD5RE_FRAMEDUMP_EVERY"] = "20"
            env = peer_env(i, title, os.path.join(pdirs[i], "tickhash.csv"), args.seed, role, peers, extra)
            p = subprocess.Popen(argv, cwd=WT, env=env)
            procs.append(p)
            titles.append(title)
            threading.Thread(target=send_to_back, args=(title, time.time() + 30), daemon=True).start()
            time.sleep(1.5 if i == 0 else 0.4)
        # kill row: terminate one client mid-race (no DXPDISCONNECT -> host must notice the silence)
        killed = None
        if cfg.get("kill"):
            time.sleep(cfg.get("kill_after", args.kill_after))
            victim = procs[peers - 1]
            if victim.poll() is None:
                victim.terminate()
                killed = peers - 1
        # wait for the first exit (tick cap), then let the rest finish and close them cleanly
        deadline = t0 + (30 if cfg.get("refuse") else cfg.get("timeout", args.timeout))
        first_exit = None
        while time.time() < deadline:
            if cfg.get("rejoin") and rj_proc is None and time.time() - t0 >= cfg["rejoin"]:
                # the dropped player restarts the game and joins again under the same nickname
                v = peers - 1
                if procs[v].poll() is None:
                    close_window(titles[v])
                    end = time.time() + 15
                    while time.time() < end and procs[v].poll() is None:
                        time.sleep(0.3)
                    if procs[v].poll() is None:
                        procs[v].kill()
                rj_dir = os.path.join(PEERS, "p%d" % peers)
                prep = prepare_peer_dir(rj_dir, exe_src, ini_src)
                if not prep:
                    write_peer_ini(rj_dir, ini_src, v, name_index=v)
                    rj_title = "ffa_%s_r%d_rj" % (tag, k)
                    port = lp_of.get(v, host_port)
                    argv = [os.path.join(rj_dir, "td5re.exe"), "--Windowed=1", "--Width=480", "--Height=270",
                            "--SkipIntro=1", "--StartScreen=11", "--GamePort=%d" % port,
                            "--RaceTraceMaxSimTicks=%d" % ticks] + GFX + MUTE
                    extra = dict(x.split("=", 1) for x in args.extra if "=" in x)
                    extra.update(cfg.get("client_env", {}))
                    extra.update(cfg.get("all_env", {}))
                    env = peer_env(peers, rj_title, os.path.join(rj_dir, "tickhash.csv"), args.seed, "client", peers, extra)
                    rj_proc = subprocess.Popen(argv, cwd=WT, env=env)
                    threading.Thread(target=send_to_back, args=(rj_title, time.time() + 30), daemon=True).start()
            alive = [p.poll() is None for p in procs]
            live_needed = [a for j, a in enumerate(alive) if j != killed and j not in cfg.get("also_dropped", []) and
                           not ((cfg.get("leave") or cfg.get("victim")) and j == peers - 1)]
            if rj_proc is not None:
                alive.append(rj_proc.poll() is None)
                live_needed.append(alive[-1])
            if first_exit is None and not all(live_needed):
                first_exit = time.time()
            if not any(alive):
                break
            if cfg.get("max_wall") and time.time() - t0 > cfg["max_wall"] and first_exit is None:
                first_exit = time.time() - args.grace - 1   # close every window now
            if first_exit and time.time() - first_exit > args.grace:
                for j, p in enumerate(procs):
                    if p.poll() is None:
                        close_window(titles[j])
                if rj_proc is not None and rj_proc.poll() is None:
                    close_window(rj_title)
                end = time.time() + 20
                while time.time() < end and any(p.poll() is None for p in procs):
                    time.sleep(0.3)
                break
            time.sleep(0.5)
        if cfg.get("refuse"):   # nothing quits by itself: close every window cleanly
            for j, p in enumerate(procs):
                if p.poll() is None:
                    close_window(titles[j])
            end = time.time() + 20
            while time.time() < end and any(p.poll() is None for p in procs):
                time.sleep(0.3)
        end = time.time() + 20
        while rj_proc is not None and time.time() < end and rj_proc.poll() is None:
            time.sleep(0.3)
        for p in procs + ([rj_proc] if rj_proc is not None else []):   # only the PIDs this run started
            if p.poll() is None:
                p.kill()
    finally:
        for r in relays:
            r.close()
    wall = time.time() - t0

    mods_ls = {}
    for i, d in enumerate(pdirs):
        md = os.path.join(d, "mods")
        lst = []
        for root, dirs, files in os.walk(md):
            for x in dirs + files:
                lst.append(os.path.relpath(os.path.join(root, x), md).replace(os.sep, "/"))
        mods_ls[i] = sorted(lst)
    if rj_dir:
        pdirs.append(rj_dir)
    pdirs = [collect_peer_dir(d, os.path.join(rdir, "p%d" % i)) for i, d in enumerate(pdirs)]
    hashes = [read_hash_rows(os.path.join(d, "tickhash.csv")) for d in pdirs]
    stats = [netstat(d) for d in pdirs]
    shim = [dict(r.st) for r in relays]
    cc = [cclog(d) for d in pdirs]
    nm = [names_log(d) for d in pdirs]
    return dict(names=nm, rdir=rdir, hashes=hashes, stats=stats, shim=shim, wall=wall, killed=killed, cc=cc,
                mods_ls=mods_ls)


def mods_checks(res, cfg):
    """round G GB item 4: what each client's mods/ holds after the run, and the expected log lines."""
    ok, out = True, ""
    ls = res.get("mods_ls", {})
    for pi in cfg.get("mods_empty", []):
        got = ls.get(pi, [])
        out += "; p%d mods/=%s" % (pi, got if got else "empty")
        ok = ok and not got
    for pi, want in cfg.get("mods_after", {}).items():
        miss = [w for w in want if w not in ls.get(pi, [])]
        out += "; p%d mods/ has %s=%s" % (pi, want[0], not miss)
        ok = ok and not miss
    for pi, bad in cfg.get("mods_absent", {}).items():
        there = [b for b in bad if any(x == b or x.startswith(b + "/") for x in ls.get(pi, []))]
        out += "; p%d no %s=%s" % (pi, bad, not there)
        ok = ok and not there
    for (pi, fname, needle) in cfg.get("expect_log", []) if cfg.get("refuse") else []:
        found = False
        try:
            with open(os.path.join(res["rdir"], "p%d" % pi, "log", fname), "r", encoding="utf-8", errors="replace") as f:
                found = any(needle in ln for ln in f)
        except FileNotFoundError:
            pass
        out += "; p%d log '%s'=%s" % (pi, needle[:44], found)
        ok = ok and found
    return ok, out


def compare(res, cfg, args, ref_rows=None):
    """-> (ok, message, rows_of_host)"""
    peers = cfg["peers"]
    if res.get("verdict"):
        return False, "%s: %s" % (res["verdict"], res["detail"]), []
    if cfg.get("refuse"):
        code = cfg["refuse"]
        want = {5: "Join rejected: sim knob hash", 6: "Join rejected: mods hash"}[code]
        hostlog = " ".join(res["stats"][0])
        clog = " ".join(res["stats"][1])
        rows = sum(len(h[0]) for h in res["hashes"])
        nak = "JOIN_NAK: reason=%d" % code
        ok = (want in hostlog) and (nak in clog) and rows == 0
        msg = "host refused=%s client NAK%d=%s race rows=%d" % (want in hostlog, code, nak in clog, rows)
        ok2, msg2 = mods_checks(res, cfg)
        return ok and ok2, msg + msg2, []
    rows = [h[0] for h in res["hashes"]]
    lens = [len(r) for r in rows]
    if cfg.get("rejoin"):
        # round G GB item 1: the rejoiner (last entry) replayed from round 0: its rows must equal
        # the host's, ALL of them, and it must have reached the end of the race in lockstep
        hostr = rows[0]
        rj = rows[peers] if len(rows) > peers else []
        rjr = None   # only its lockstep rows: a rejoiner dropped again ticks on through its exit fade
        for st in (res["stats"][peers] if len(res["stats"]) > peers else []):
            m = re.search(r"\[NETSTAT\].*rounds=(\d+)", st)
            if m:
                rjr = int(m.group(1))
        if rjr is not None:
            rj = rj[:rjr]
        n = min(len(hostr), len(rj))
        same = n > 0 and all(hostr[x] == rj[x] for x in range(n))
        msgs_rj = "rejoiner rows=%d common=%d %s" % (len(rj), n, "== host" if same else "DESYNC")
        if not same:
            bad = next((x for x in range(n) if hostr[x] != rj[x]), -1)
            msgs_rj += " first diff row %d" % bad
        rj_ok = same and n >= (200 if cfg.get("rj_ends") else cfg.get("rj_min_rows", cfg.get("ticks", args.ticks) - 8))
        ccrj = res["cc"][peers] if len(res["cc"]) > peers else []
        key = "NET DRIVER: slot %d -> player" % (peers - 1)
        took = [x for x in ccrj if key in x]
        host_took = [x for x in res["cc"][0] if key in x]
        if cfg.get("rj_ends"):
            msgs_rj += " (race ended during the replay: no takeover expected)"
        elif not took or took != host_took:
            rj_ok = False
            msgs_rj += " TAKEOVER host=%s rejoiner=%s" % (host_took[:1], took[:1])
        else:
            msgs_rj += " takeover same tick (%s)" % took[0][took[0].find("at sim tick"):][:22]
        res["rj_msg"] = (rj_ok, msgs_rj)
        rows = rows[:peers]
        res["hashes"] = res["hashes"][:peers]
        res["stats"], res["cc"], res["names"] = res["stats"][:peers + 1], res["cc"][:peers], res["names"][:peers]
    msgs = ["rows=%s" % lens]
    ok = True
    survivors = [j for j in range(peers) if j != res["killed"] and j not in cfg.get("also_dropped", [])]
    if cfg.get("leave") or cfg.get("victim"):
        survivors = [j for j in survivors if j != peers - 1]
    # Only LOCKSTEP ticks are compared: one row per completed round ([NETSTAT] rounds=). A peer
    # whose lockstep ended (the host quit, it was dropped) keeps ticking locally through its exit
    # fade with no merged input; those rows are not shared state.
    rounds = []
    for st in res["stats"]:
        r = None
        for s in st:
            if "[NETSTAT]" in s:
                m = re.search(r"rounds=(\d+)", s)
                if m:
                    r = int(m.group(1))
        rounds.append(r)
    msgs.append("rounds=%s" % rounds)
    # A peer that played rounds but left an EMPTY hash file is a harness/IO failure, never a pass.
    for j in range(peers):
        if rounds[j] and not res["hashes"][j][0] and not res["hashes"][j][1] and j != res["killed"]:
            ok = False
            msgs.append("EMPTY-HASH: p%d played %d rounds but its tickhash.csv is empty" % (j, rounds[j]))
    for j in range(peers):
        if rounds[j] is not None:
            rows[j] = rows[j][:rounds[j]]
    # every survivor (a leaver / killed peer is not one) must finish the race IN lockstep
    need = cfg.get("ticks", args.ticks) - 4
    if cfg.get("ends"):
        need = 1   # the race ends early (all suspects caught / infected): every peer equally
    for j in survivors:
        race_rows = [r for r in rows[j] if r[2] == "R"]
        if len(race_rows) < need:
            ok = False
            msgs.append("p%d only %d lockstep race ticks (< %d)" % (j, len(race_rows), need))
    host = rows[0]
    for j in range(1, peers):
        other = rows[j]
        n = min(len(host), len(other))
        if n == 0:
            if j == res["killed"]:
                continue          # killed by the harness: its buffered hash file never reached disk
            ok = False
            msgs.append("p%d no tick-hash rows" % j)
            continue
        for x in range(n):
            if host[x] != other[x]:
                ok = False
                msgs.append("p%d DESYNC at row %d: host %s vs %s" % (j, x, host[x], other[x]))
                break
    # feature 3: every peer logs the same race names + colours, naming every player
    nm = res.get("names", [])
    if nm and nm[0]:
        want = set("Peer%d" % j for j in range(peers))
        got = set()
        for x in nm[0]:
            m = re.search(r"name='([^']*)'", x)
            if m:
                got.add(m.group(1))
        if not want <= got:
            ok = False
            msgs.append("NAMES: host race names %s, want %s" % (sorted(got), sorted(want)))
        for j in range(1, peers):
            if nm[j] and nm[j] != nm[0]:
                ok = False
                msgs.append("NAMES MISMATCH p%d" % j)
        msgs.append("names=%d" % len(nm[0]))
    if cfg.get("cc"):
        base = res["cc"][0]
        if cfg.get("expect_none"):
            for e in cfg["expect_none"]:
                if any(e in x for x in base):
                    ok = False
                    msgs.append("CC: unexpected '%s'" % e)
        if cfg.get("expect_none") and not cfg.get("expect"):
            pass
        elif not base or not any("COP" in x or "Cop" in x or "PAUSE" in x or "ACTION" in x or "DRIVER" in x
                                 for x in base):
            ok = False
            msgs.append("CC: host logged no cop-chase decision")
        for j in range(1, peers):
            if j == res["killed"] or ((cfg.get("leave") or cfg.get("victim")) and j == peers - 1) or j in cfg.get("also_dropped", []):
                continue   # a killed / leaving / dropped peer stopped logging early
            # Lines stamped "at sim tick N" are written when the round after tick N completes;
            # a peer that stopped one round earlier (its trace cap quit first) never writes the
            # last ones. Compare only what both peers reached in lockstep: drop the stamped
            # lines at or past the last tick the two share (a mid-race mismatch still fails).
            lim = min(int(rows[0][-1][1]) if rows[0] else 0, int(rows[j][-1][1]) if rows[j] else 0)
            def _upto(lines):
                out = []
                for x in lines:
                    m = re.search(r"at sim tick (\d+)", x)
                    if m and int(m.group(1)) >= lim:
                        continue
                    out.append(x)
                return out
            bj, oj = _upto(base), _upto(res["cc"][j])
            if oj != bj:
                ok = False
                diff = next((x for x in range(min(len(bj), len(oj))) if bj[x] != oj[x]), min(len(bj), len(oj)))
                msgs.append("CC MISMATCH p%d at line %d: %s | %s" % (
                    j, diff, (bj[diff] if diff < len(bj) else "-")[:90],
                    (oj[diff] if diff < len(oj) else "-")[:90]))
        for e in cfg.get("expect", []):
            if not any(e in x for x in base):
                ok = False
                msgs.append("CC: missing '%s'" % e)
        for e, cnt in cfg.get("expect_count", []):
            got = sum(1 for x in base if e in x)
            if got != cnt:
                ok = False
                msgs.append("CC: '%s' %d times, want %d" % (e, got, cnt))
        res_lines = [x for x in base if "COP CHASE RESULT" in x]
        msgs.append("cc lines=%d results=%d" % (len(base), len(res_lines)))
    if cfg.get("drop_ai") is not None:
        # round G GB item 1: the AI keeps the dropped car racing: its span high-water climbs
        slot = cfg["drop_ai"]
        spans = []
        for x in res["cc"][0]:
            m = re.search(r"NET DRIVER: AI slot %d at sim tick (\d+) span_high_water (-?\d+)" % slot, x)
            if m:
                spans.append((int(m.group(1)), int(m.group(2))))
        gain = spans[-1][1] - spans[0][1] if len(spans) >= 2 else 0
        msgs.append("ai slot %d samples=%d span gain=%d" % (slot, len(spans), gain))
        if len(spans) < 2 or gain < 20:
            ok = False
            msgs.append("AI DID NOT DRIVE the dropped car")
    if cfg.get("leave") or cfg.get("kill") or cfg.get("victim"):
        hostlog = " ".join(res["stats"][0])
        dropped = "lockstep: dropping slot %d" % (peers - 1) in hostlog
        msgs.append("host dropped p%d=%s" % (peers - 1, dropped))
        ok = ok and dropped
    if ref_rows is not None:
        n = min(len(host), len(ref_rows))
        same = all(host[x] == ref_rows[x] for x in range(n))
        if not same or n < need:
            ok = False
            msgs.append("differs from the clean reference (common %d rows)" % n)
        else:
            msgs.append("== clean ref on %d rows" % n)
    for (pi, fname, needle) in cfg.get("expect_log", []):
        found = False
        try:
            with open(os.path.join(res["rdir"], "p%d" % pi, "log", fname), "r", encoding="utf-8", errors="replace") as f:
                found = any(needle in ln for ln in f)
        except FileNotFoundError:
            pass
        msgs.append("p%d log '%s'=%s" % (pi, needle[:40], found))
        ok = ok and found
    if cfg.get("delay_auto"):
        # item 3: the host saw at least the injected round trip and applied the formula to it
        line = ""
        try:
            with open(os.path.join(res["rdir"], "p0", "log", "engine.log"), "r", encoding="utf-8", errors="replace") as f:
                line = next((ln for ln in f if "input delay:" in ln and "(auto" in ln), "")
        except FileNotFoundError:
            pass
        m = re.search(r"input delay: (\d+) round\(s\) \(auto; worst round trip (\d+) ms", line)
        if not m:
            ok = False
            msgs.append("no auto input delay line")
        else:
            d, rtt = int(m.group(1)), int(m.group(2))
            want = 0 if rtt <= 23 else min(6, max(0, -(-((rtt + 10) * 3) // 100) - 1))
            good = rtt >= cfg["delay_auto"] and d == want and d >= 2
            msgs.append("auto delay %d from round trip %d ms (formula %d)%s" % (d, rtt, want, "" if good else " WRONG"))
            ok = ok and good
    if cfg.get("drop_wait"):
        lo, hi = cfg["drop_wait"]
        hs = [s for s in res["stats"][0] if "[NETSTAT]" in s]
        wm = int(stat_fields(hs[-1]).get("wait_max", "0").split(".")[0]) if hs else 0
        msgs.append("host longest round wait %d ms (drop window %d..%d)" % (wm, lo, hi))
        ok = ok and lo <= wm <= hi
    if res.get("rj_msg"):
        ok = ok and res["rj_msg"][0]
        msgs.append(res["rj_msg"][1])
    if cfg.get("mods_after") or cfg.get("mods_absent") or cfg.get("mods_empty"):
        ok2, msg2 = mods_checks(res, cfg)
        ok = ok and ok2
        msgs.append(msg2.strip("; "))
    final = host[-1][3] if host else "-"
    msgs.append("final=%s" % final)
    return ok, "; ".join(msgs), host


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--row", default="")
    ap.add_argument("--rows", default="", help="comma list or 'all'")
    ap.add_argument("--tag", default="")
    ap.add_argument("--peers", type=int, default=2)
    ap.add_argument("--loss", type=float, default=0)
    ap.add_argument("--burst", type=float, default=0)
    ap.add_argument("--delay", type=float, default=0)
    ap.add_argument("--jitter", type=float, default=0)
    ap.add_argument("--dup", type=float, default=0)
    ap.add_argument("--ticks", type=int, default=900)
    ap.add_argument("--seed", type=int, default=24680)
    ap.add_argument("--shim-seed", type=int, default=7)
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--exe", default="td5re.exe")
    ap.add_argument("--extra", action="append", default=[], help="KNOB=value (TD5RE_ prefix optional)")
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--grace", type=int, default=12)
    ap.add_argument("--kill-after", type=float, default=15)
    ap.add_argument("--no-ref", action="store_true")
    ap.add_argument("--ref", default="", help="reference row for a custom row (default: the clean row of its peer count)")
    args = ap.parse_args()

    if args.rows == "all":
        names = list(ROWS)
    elif args.rows:
        names = [x.strip() for x in args.rows.split(",") if x.strip()]
    elif args.row:
        names = [args.row]
    else:
        names = [args.tag or "custom"]
        ROWS[names[0]] = dict(peers=args.peers, loss=args.loss, burst=args.burst, delay=args.delay,
                              jitter=args.jitter, dup=args.dup)
        if args.ref:
            ROWS[names[0]]["ref"] = args.ref
    total = len(names) * args.repeat
    n = 0
    all_ok = True
    ref_cache = {}
    summary = []
    for name in names:
        cfg = ROWS[name]
        finals = []
        for k in range(args.repeat):
            n += 1
            res = run_once(cfg, name, k, args)
            ref_rows = None
            refname = cfg.get("ref") or REF_OF.get(str(cfg["peers"]))
            imp = any(cfg.get(x, 0) for x in ("loss", "delay", "jitter", "dup", "blackout", "ref"))
            ref_missing = False
            if imp and refname and not args.no_ref and not cfg.get("no_ref"):
                # [round I IA item 10] the clean reference is run HERE, once per invocation, with this exe and
                # these args: a reference left on disk by an older exe (or none at all) used to skip the check
                # and the impaired row passed on its own. A reference that does not produce a hash is a FAIL.
                if refname not in ref_cache:
                    print("   (running the clean reference %s for %s)" % (refname, name), flush=True)
                    if refname in ROWS:
                        run_once(ROWS[refname], refname, 0, args)
                    rr = read_hash_rows(os.path.join(OUT, "net_" + refname, "r0", "p0", "tickhash.csv"))[0]
                    ref_cache[refname] = rr if rr else None
                ref_rows = ref_cache[refname]
                ref_missing = ref_rows is None
            ok, msg, host = compare(res, cfg, args, ref_rows)
            if ref_missing:
                ok = False
                msg = "NO CLEAN REFERENCE (%s produced no tick hash); %s" % (refname, msg)
            if host:
                finals.append(host)
            all_ok &= ok
            line = "[%d/%d] %s r%d %s %s (%.0f s)" % (n, total, name, k, "PASS" if ok else "FAIL", msg, res.get("wall", 0))
            print(line, flush=True)
            for j, st in enumerate(res["stats"]):
                for s in st:
                    if "[NETSTAT]" in s or "dropping" in s or "connection lost" in s or "rejected" in s or "READY" in s:
                        print("      p%d %s" % (j, s[s.find("]") + 1:].strip() if "[NETSTAT]" not in s
                                                    else s[s.find("[NETSTAT]"):]), flush=True)
            for j, sh in enumerate(res["shim"]):
                print("      shim c%d %s" % (j + 1, sh), flush=True)
            summary.append(line)
        if args.repeat > 1 and not (cfg.get("kill") or cfg.get("leave") or cfg.get("refuse")):
            # (a "victim" row drops deterministically, so it must repeat too)
            # Compare every run's lockstep rows up to their COMMON length: after a race ends the
            # lockstep ticks on through the results fade until each process quits (wall clock),
            # so the last row differs run to run while every shared row must be identical.
            L = min(len(h) for h in finals) if len(finals) == args.repeat else 0
            same = L > 0 and all(h[:L] == finals[0][:L] for h in finals)
            print("   %s: %d runs identical on their common %d rows (hash at row %d: %s) -> %s" %
                  (name, args.repeat, L, L - 1, finals[0][L - 1][3] if L else "-",
                   "REPEATS" if same else "DIFFERS"), flush=True)
            all_ok &= same
    print("ALL PASS" if all_ok else "SOME FAILED", flush=True)
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
