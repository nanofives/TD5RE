# x64 / DXR roadmap

Status (2026-12-01): **all stages landed**: x86_64 only since 2026-07-30, D3D12 backend since
`539463a3`, DXR ray-traced lighting in `d3d12_dxr.c` + `td5_rt.c`. The text below is the
2026-07-28 snapshot.

Status as of **2026-07-28**. Working branch `x64-stage1-sse2` (5 commits, not pushed).

## Why any of this exists

The goal is optional raytraced (DXR) shadows. It is blocked by exactly one thing, measured
rather than assumed:

| Process | RTX 5070 Ti | WARP (control) |
|---|---|---|
| 32-bit | **RaytracingTier 0 — NOT SUPPORTED** | 11 (TIER_1_1) |
| 64-bit | **RaytracingTier 12 (1.2)** | 11 (TIER_1_1) |

Same GPU, same driver, same source file — only process bitness differs. WARP returning 1.1 in
BOTH proves the query path and the 32-bit D3D12 runtime are fine: **NVIDIA withholds DXR from
32-bit processes.** `ID3D12Device5` still creates successfully in 32-bit, so a probe that only
checks device creation will mislead you.

TD5RE builds `i686-w64-mingw32`. So: **64-bit migration → then DXR.** The
D3D11On12-vs-full-D3D12-rewrite question is downstream of a prerequisite neither option
addresses.

Staging principle: **only ONE stage may break the golden traces.** Everything else is
sequenced so the goldens stay usable as the correctness net.

## Stages

| Stage | Work | Status |
|---|---|---|
| **0** | Layout `_Static_assert`s on disk/wire structs | ✅ `d3d191ce` (on master) — verified |
| **1a** | x87 trig LUT → `lrintf` | ✅ `4b732465` — bit-identical, goldens green |
| **1b** | SSE2 float math + portable `TD5_F32_SPILL` | ✅ `323ffb8c` — **merge-gated** |
| **2** | Pointer widening (still 32-bit) | 🔄 step 1 done `9aee8c3a` |
| **3** | Flip `-m32` → `-m64` | 🔄 **BUILDS AND LINKS — `td5re_x64.exe`; never run** |
| **4** | DXR renderer (D3D11On12 vs D3D12 — decide then) | ⬜ unreachable until 3 lands |

### Stage 1a — bit-identical, no behaviour change
Replaced the hand-written x87 LUT builder (`fnstcw`/`fldcw` PC=64 + `flds/fmuls/fistpl`) with
`(int)lrintf(v * 4096.0f)`. Verified identical for all 5120 entries under BOTH `-mfpmath=387`
and `-mfpmath=sse` (FNV `364a36a3dee9c686`). Exact, not lucky: 4096 is a power of two so the
multiply never rounds at any precision, and `lrintf` matches FISTP's default round-to-nearest-even.
Port inline-asm sites: 5 → 1.

### Stage 1b — the one stage that moves the goldens
Measured on an identical seeded race, with a same-binary control that came back IDENTICAL
(the harness `frame` column is wall-clock and must be excluded — which is why
`trace_goldens.txt` hashes rows "frame column stripped"; that file and its code were removed in round X, 2026-12-01).

- First divergence is a SINGLE field: `motion` tick 2, `vel_y` −64 → −192 — one 24.8 quantum.
- Everything after is **chaotic amplification, not regression**: AI `controls` diverge at tick
  ~424, `track` ~431, then it is simply a different race. Inherent to a chaotic AI racing sim.
- `sound` bit-identical; in the pinned golden scenario `track`/`controls`/`progress`/`sound` all
  still match ⇒ **the 24.8 fixed-point core is untouched**.
- Render impact negligible: `rgold` moscow worst-cell L1 21 → 25 against a limit of 4000.

⚠️ **An x87 build and an SSE2 build cannot share replays or play netplay together.** (32-bit ↔
64-bit protocol interop still holds — but only if both ends are SSE2.)

### Stage 2 — pointer widening
Full detail in `X64_STAGE2_POINTER_WIDENING.md`. Safety property: pointer width does not change
arithmetic, so **goldens must stay GREEN throughout** — they are the proof the rework is correct.

| Step | Status |
|---|---|
| Route/script handles (`RS_*_PTR`) | ✅ `9aee8c3a` |
| Camera `int actor` API (10 sigs + 30 call sites) | ⬜ |
| Delete redundant `g_actorBaseAddr` | ⬜ cheapest win |
| `g_spanTable` / `g_vertexTable` retype | ⬜ |
| Mesh headers — **option C** (split disk/runtime) | 🔄 increments 1-2 done `f48b2e11`, `a4cc8233` |
| `offsetof` sweep + `TD5_ACTOR_STRIDE = sizeof` | ✅ `63e9af66` — **cleared all 435** |
| `td5_save.c` on-disk stride | ✅ field-mapped — "truncate" rested on a false premise |

What is NOT a problem, contrary to first impressions: saves (text INI), netplay (all-fixed-width
wire structs — 32- and 64-bit clients interoperate), replay (pointer-free, memory-only),
`td5_msvc_rand.c` (pure `uint32_t` LCG, bit-identical), the Win32 API surface, calling
conventions, and the wrapper's M2DX code-patch (dead in standalone `td5re.exe`; `#ifdef` it out).

## MEASURED: 45 of 67 modules already compile clean on x86_64

A portable x86_64 MinGW-w64 (GCC 16.1.0 — the SAME version as the bundled i686 one, so
diagnostics are pure arch effects, not compiler-version noise) now lives at
`td5mod/deps/mingw64/`, gitignored. A compile-only pass over `srcs.txt` gives the definitive
remaining worklist:

- **45/67 modules compile clean today.**
- 22 failures / 445 errors reduce to **two causes**: the `TD5_Actor` layout (435 assertion
  failures) and `main.c`'s CONTEXT registers (10 — **fixed**).
- **Zero truncating-pointer errors.** `-Werror=int-conversion` and
  `-Werror=incompatible-pointer-types` were active and found nothing — Stage 2's committed
  pointer work (route/script handles, camera API, `g_actorBaseAddr`, span/vertex tables) already
  cleared that class.
- Root cause of all 435: `sizeof(TD5_Actor)` 0x388 -> 0x398 (four `void*` at +0x1B0..+0x1BC gain
  16 bytes), shifting every field after it. **Not one assert below +0x1B0 fired** — the
  predicted boundary, confirmed mechanically rather than argued.

Blind spot: the mesh-header `uint32_t` fields produce NO compile errors — storing a truncated
pointer there is valid C that fails silently at RUNTIME above 4 GB. That class needs the golden
net, not the compiler, which is why the drag golden was added.

Also note this makes Stage 3 smaller than scoped: the build-side work stands, but the SOURCE
side is one root fix plus fallout.

Rerun with `scratchpad/x64_trial.ps1` after each Stage 2 step to watch the list shrink. It runs
nothing, so it is immune to the `nvwgf2um.dll` fault that blocks golden verification.

## Stage 3 — what is actually left (2026-07-29)

**The source side is done: 67/67 modules compile clean on x86_64**, down from 445 errors. Zero
diagnostics of any class. The `offsetof` sweep (`63e9af66`) cleared all 435 actor-layout
assertions in one go, and it was the real prerequisite — flipping `-m64` before it would simply
have reproduced them.

Remaining, all build-side except the last:

| Item | State |
|---|---|
| Arch switch in `cflags` / `link_libs` / build scripts | ✅ `db16dd37` |
| `Makefile` + CI updated in step | ✅ `db16dd37` — see the trap below |
| **zlib** | ✅ NOT a blocker — see below |
| Win32 / D3D11 import libs (`-ld3d11 -ldxgi -ldsound …`) | ✅ ship with the x64 MinGW-w64 toolchain |
| `ddraw_wrapper` x64 build | ✅ `fe2c40ca` |
| **`td5re_x64.exe` LINKS** | ✅ 3,361,159 bytes, `pei-x86-64` |
| Run it | 🔄 **RUN 2026-07-29 — crashes in `d3d11.dll` before the first draw; root cause found** |
| Mesh runtime casts — MODELS.DAT blob | ✅ `12c9f822` runtime mesh table |
| Mesh runtime casts — ASSET meshes | ✅ `1eeaf787` — **no mesh is cast in place anywhere now** |

### First x64 run: the D3D3 texture HANDLE is 32-bit by API definition

`td5re_x64.exe --SelfTest=1` reaches D3D11 resource setup and faults inside `d3d11.dll` with
`present_count=0, total_draws=0` — i.e. before any draw, and NOT in the mesh path.

The dump is unambiguous: `current_srv=0x00000000D1F7BAE8` and the faulting address `0xD1F7BBC8`
are both low-4GB values, while every genuine x64 allocation in the same dump looks like
`0x0000015DCC2A…`. A truncated pointer, handed to D3D11.

## ✅ FIXED `7c4f9f03` — it WAS the SRV truncation; the consumer is in the PORT

The retraction below was itself wrong, and the sequence is worth keeping in full because the
mistake and the correction are both instructive.

`texture2.c:100` truncates an `ID3D11ShaderResourceView *` into the opaque 32-bit `DWORD` that
`IDirect3DTexture2::GetHandle` returns by API definition. The consumer is **not in the wrapper** —
which is why searching the wrapper found none and prompted the retraction — it is in the **port**:

| link | site |
|---|---|
| producer truncates | `texture2.c:100` |
| 32-bit storage | `td5_platform_internal.h` — `DWORD s_tex_handles[1024]` |
| filled from GetHandle | `td5_platform_win32.c:~4264` |
| **second** truncation | `:~4298` (device-recovery path) |
| cast back to pointer | `:~4011` |
| → `current_srv` | `:~4018` |
| → `PSSetShaderResources` | `:~4021` ⇒ **fault** |
| duplicate consumer | `td5_platform_win32_window.c:813` |

Matches the dump exactly: `current_srv = 0x00000000D1F7BAE8` against real allocations of
`0x0000015DCC2A…`.

**What actually found it was bisection, not inspection** — one-shot breadcrumbs showing
`ApplyStateCache` never entered, then `begin_scene` completing in full, then `draw_tris` never
entered, leaving precisely the window `bind_texture` occupies.

**The fix is smaller than the SRV table first proposed.** The handle was redundant: the port
already owns the surface in `s_tex_surfaces[]` and the bind path's own fallback already read
`->d3d11_srv` from it. The array is retyped to hold the SRV directly. `GetHandle` is still called
for its side effect only — it `AddRef`s and that reference is never released, keeping the SRV alive
if the owning surface dies (`Surface4_Release`); dropping the call would have silently changed that
lifetime.

**Result: x64 now boots the frontend, renders `present_count=342` frames and starts a race**,
then faults in our OWN code at `td5re_x64.exe+0x3BEBE` — a different, later problem.

---

⚠️ **RETRACTED (same day), and then UN-retracted above.** This section first named

```c
*handle = (DWORD)(DWORD_PTR)self->surface->d3d11_srv;   /* texture2.c:100 */
```

as the root cause — `IDirect3DTexture2::GetHandle` returns an opaque 32-bit `DWORD` by API
definition, and stuffing an SRV pointer in it does truncate on x86_64. That part is true, and it
IS a real latent bug worth fixing.

But it cannot be this crash: **the handle has no consumer.** `Dev3_SetRenderState` has no
`TEXTUREHANDLE` case (it falls to `default:` and logs "unhandled type"), texture binding goes
through the pointer-typed `Dev3_SetTexture(WrapperTexture *)`, and the only
`(ID3D11ShaderResourceView *)(DWORD_PTR)handle` in the tree is a COMMENT at `texture2.c:83`. The
value is produced and discarded.

The mistake is worth naming: a plausible site, a matching symptom (a low-4GB value in
`current_srv`), and no check that the value was ever read back. Exactly the failure mode this
branch has been careful about in delegated reports.

**What is actually established:**
- The x64 build gets a long way: audio buffers, texture uploads (pages 888-892, 900), DirectInput,
  FF, and `Viewport set: 1920x1009` all succeed. The fault is immediately after, at the start of
  rendering, with `present_count=0 / total_draws=0`.
- It faults INSIDE `d3d11.dll` (+0x15D700), not in our code.
- `current_srv` and the faulting address are low-4GB values while real allocations in the same
  dump are `0x0000015D…`, so a bad/garbage pointer does reach D3D11 — origin unknown.

**`TD5RE_D3D_DEBUG=1` run (2026-07-29) — inconclusive, and worth knowing why.**

The failure CHANGES under the debug layer: instead of the access violation in `d3d11.dll`, the
process raises exception `0x0000087D` from `KERNELBASE.dll` (RIP consistent with `RaiseException`;
`RDI` holds the same `0x87D`, and the exit code 2173 is that value in decimal). Deliberately NOT
interpreting that code further — a guess here is what went wrong above.

**`WRAPPER_LOG` capture was never broken — it is a KNOB.** `main.c:1400` gates it on
`log_enabled && log_wrapper`, and `td5re.ini` ships `[Logging] Wrapper = 0`. Pass `--LogWrapper=1`
(no INI edit, no code change) and `log/wrapper.log` appears. Worth writing down so nobody "fixes"
this in code next time.

**With capture on, the answer is unambiguous: the debug layer NEVER ACTIVATED.**
`Backend_CreateDevice` succeeds at `feature_level=0xB000`, and the log contains not one
debug-layer / `InfoQueue` / SDKLayers line. That is the documented fallback: the OS debug layer
ships with the Windows **"Graphics Tools" optional feature**, and without it the create silently
falls back to a non-debug device.

So BOTH `TD5RE_D3D_DEBUG=1` runs were blind, and "no validation messages" meant *layer absent*,
not *no errors*. **Install "Graphics Tools" before trusting any future debug-layer run.**

Also confirmed from `wrapper.log`: the `texture2.c:100` truncation is real and visible —
`d3d11_srv 00000221CC4B2A00` is handed out as `handle 0xCC4B2A00`. Still consumer-less, so still
not the crash; see the retraction above.

Last wrapper operation before the fault is texture creation / `GetHandle`; the crash follows at
viewport / render start.

**Then**, and only then, look for the producer of the bad pointer. Do NOT bisect by guessing at
truncation sites — that is what went wrong above.

**Still worth doing independently:** replace the pointer-in-handle at `texture2.c:100` with a small
integer index into an SRV table (the pattern Stage 2 step 1 used for the AI route/script slots),
and screen the wrapper for other `DWORD`/`ULONG` fields carrying COM pointers across the emulated
D3D3/DDraw boundary. Latent, not urgent. Note `GetHandle` `AddRef`s today, so a table would own
that reference.

### ⚠️ Correction: "zlib is not a blocker" was half right

Recorded here earlier on the strength of `td5_inflate.c` alone. That define,
`TD5_INFLATE_USE_ZLIB`, only selects the DEFLATE **decoder**. There is a SECOND, independent
dependency: the frame-dump PNG encoder in `td5_platform_win32_window.c` **compresses**, via
`crc32` / `compressBound` / `compress2`. The x64 link failed on exactly those three symbols after
the wrapper was fixed. Dropping the inflate define does NOT free the build of zlib.

Resolved without a 64-bit zlib: that module now carries a self-contained fallback (table-driven
crc32, adler32, and a `compress2` emitting STORED deflate blocks — a valid encoding, so the PNG
stays spec-conformant at the cost of size). i686 keeps real zlib via `-DTD5_PNG_USE_ZLIB`.
Framedump was kept rather than compiled out because it is the only reliable screenshot path —
desktop capture of the D3D11 swapchain comes back black.

**Unverified:** the fallback encoder compiles only into the x64 build and has never run. Check its
output against a real PNG decoder before trusting framedump there.

Architecture is chosen with the `TD5RE_ARCH` env var, not an argument:
`build_standalone.bat`'s contract is "any unrecognised first argument means dev" (the `/fix` and
`/end` skills pass a PID), so an arch argument could not be told apart from that. Object dirs and
exe names are arch-suffixed (`build_x64/`, `td5re_x64.exe`) so the 64-bit build can never share a
stale `.o` cache with — or overwrite — the shipping 32-bit binary.

⚠️ **The trap in this split, worth remembering:** the Makefile and CI take their COMPILE flags from
`cflags.txt`. Removing `-m32` from it without updating them would have left them building for the
runner's host architecture while still passing `-m32` at link — a confusing failure at best, quietly
wrong output at worst. All three consumers must move together; that is why `cflags.txt` now says
ARCH-NEUTRAL ONLY at the top.

**Measured state of the x64 build:** `TD5RE_ARCH=x86_64` compiles all 67 modules, emits a
`pe-x86-64` resource and builds `libtd5re.a` — 68 objects, `objdump` reporting *file format
pe-x86-64, architecture i386:x86-64*. Real x86_64 code, not a compile-only check. It then fails at
exactly ONE point, `cannot find -lddraw_wrapper`, because the D3D11 wrapper is still a prebuilt
i686 static lib. Nothing else is missing from the link.

i686 is unaffected: dev byte-identical in size (3,532,080), release unchanged (2,457,088), suite
55/55 PASS.

**zlib turned out not to be a problem.** The x64 toolchain ships no `libz.a`, which looks like a
blocker until you read `td5_inflate.c`: it has three paths, and option 3 is a **self-contained
embedded tinfl decompressor** documented as the source port's default. Dropping
`-DTD5_INFLATE_USE_ZLIB` gives a zlib-free build with no external dependency. Decompression is
deterministic, so this should be inert — but it IS a real code-path change and the goldens should
confirm it, since a different inflate would show up as differing asset bytes.

⚠️ Compile-clean is not run-clean. The mesh in-place casts over file data still assume the runtime
struct mirrors the 0x38 disk record, which stops being true on x86_64 — and that fails silently at
runtime with no diagnostic. An x64 build will link and start long before it renders correctly.

## The blocker

**`nvwgf2um.dll` faults during `Present` at `race-moscow-base`**, before the suite reaches the
golden scenarios. **Pre-existing** — identical instruction offset, stack, scenario and null read
appear in `log/crash.baseline_prev.log` from 2026-07-27, predating all of this work.

It gates runtime verification for everything: Stage 1b's merge, the batching work, and the rest
of Stage 2.

**It looks CODE-RELATED, not ambient GPU state** (corrected later the same day — the first read
blamed session-long hardware degradation, which was wrong). The support is locality: a null
dereference at a FIXED instruction, reproducing across branches and resolutions. Thermal/driver
decay does not land on one instruction every time.

⚠️ **Corrected 2026-07-28 by n=4.** Two thirds of that locality argument does not survive
measurement. The scenario is NOT fixed and the frame window is NOT narrow:

| run | outcome | scenario | present | `device_generation` |
|---|---|---|---|---|
| 1 | clean 55/55 | — | — | — |
| 2 | crash | `race-newcastle-circ` | 5208 | 7 |
| 3 | crash | `race-moscow-base` | 3285 | 2 |
| 4 | crash | `race-moscow-rep2` | 4062 | 3 |

Three DIFFERENT scenarios and a 3285–5208 present spread. Only the instruction offset (`0x25CBE1`)
is actually invariant. So "`race-moscow-base` is what selects the fault" is **refuted** — it was an
artefact of it being the first heavy scenario the suite reaches, i.e. sampling bias, and a bisect
by scenario knob would have chased nothing.

`device_generation` 7 / 2 / 3 is the more useful signal: each fatal crash is the END of a
TDR-recovery sequence (6, 1 and 2 prior recoveries), so how far a run gets is a function of how
many recoveries it survives. That reframes the target from "which scenario triggers it" to "why
recovery is not durable" — and connects it to the device-lost recovery leak parked below.

Lowering resolution raises the completion rate: 4 of 5 full-suite runs completed at 960x507 or
1280x676, versus repeated failures earlier. Still a mitigation, not a fix.

Established:
- **Not invalid API usage.** A full run under `TD5RE_D3D_DEBUG=1` produced ZERO
  CORRUPTION/ERROR/WARNING validation messages — only after-the-fact `DEVICE_HUNG`. Valid calls
  doing too much work, not malformed ones.
- **Not draw volume.** `max_icount`/`max_vcount` are running maxima, not caps.
- **Not the sun shadows.** A 3-runs-per-config trial: `SunShadows=1` → 5 events, 3/3 runs
  affected; `SunShadows=0` → 4 events, 2/3 runs affected. Indistinguishable. (An earlier n=1
  comparison showed 0 for shadows-off and looked decisive — it was luck.)
- **No CSM in this tree** (parked on `csm-shadow-wip`). The shadow path here is a per-pixel
  march, `TD5RE_SHADOW_STEPS` default 24 — investigated and cleared by the trial above.

Open: **no code path is identified yet**, and TDR occurrence is PROBABILISTIC — run-to-run
variance swamps single-run comparisons. Any further bisection needs 3+ runs per configuration;
smoke (~25 s) plus the TDR-log line delta is the cheap harness. Candidate next steps: bisect by
scenario knob (traffic / cops / opponents / fast-forward) rather than by render feature, since
`race-moscow-base` is what selects the fault and standalone track-0 runs reached ~41k presents
without it.

Reduced resolution lowers the probability but does not eliminate it — a mitigation, not a fix.

Two commits carry an explicit "do not merge, verify first" marker: `323ffb8c` and `9aee8c3a`.

## Parked, not blocking

- **Device-lost recovery leak** — ~64 MB and ~100 handles retained per device recreation,
  quantified 2026-07-28. Real, app-side, unticketed. Also the reason a `degrade-private-bytes`
  FAIL should be triaged by checking `log/gpu_device_lost.log` FIRST.
- **Draw-call batching** — `DRAW_BATCHING_PLAN.md`. Explicitly not a crash fix.
- **`rgold-race-golden-pelton`** — was already failing on master pre-change; rebaselined into
  Stage 1b, root cause never diagnosed.
