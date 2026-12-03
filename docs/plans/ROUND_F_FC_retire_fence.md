# Round F FC note: `d3d12_retire` could free a resource the current frame still reads

TD5RE-only, 2026-12-03. Found while chasing the warmup GPU hang (ROUND_F_FC_rt_roam / blas_pool notes); code read,
not reproduced.

## The flaw

`d3d12_retire(res)` (d3d12_backend.c) queued `res` behind `s_fence_val + 1`, "the value the current frame will
signal at its next present". That is not always true: `d3d12_flush_uploads` (texture uploads, called mid-frame at
:1916, :2063, :2226, :2367 and when an upload batch passes 128 entries / 96 MB at :2506, :2745) executes the copy
list and signals `++s_fence_val` in the MIDDLE of a frame, before the frame's own list is submitted.

Sequence that frees early: frame N records commands that read resource R; later in frame N, R is retired
(fence F = s_fence_val + 1); a texture upload flush later in frame N signals F after the copy list only; frame N is
presented (its list submitted, signal G > F); `d3d12_drain_retired` at that present sees completed >= F as soon as the
copy batch finishes and Releases R while frame N's list may still be executing.

Only resources READ EARLIER IN THE SAME FRAME and retired afterwards are exposed (a resource last used by an earlier
frame is ordered before F on the queue and is safe).

## Who can hit it today

| retire site | exposed? | why |
|---|---|---|
| mip re-create of a texture drawn this frame (d3d12_backend.c ~:2681) | yes | the mid-frame re-create path retires the old resource after this frame's draws used it |
| `Backend_TextureRelease` (~:4542) of a texture drawn this frame | yes, when a texture is released mid-frame after a draw (DDraw surface / PNG loader releases) | |
| frame-list staging after a CopyTextureRegion (~:2502) | yes | the copy is in this frame's list |
| DXR mesh staging after its Phase A copy (d3d12_dxr.c ~:1521, pool OFF path) | yes | copy in this frame's list; early free = BLAS built from garbage vertices (wrong shadows / reflections) |
| BLAS / TLAS scratch replaced when a larger build needs more (d3d12_dxr.c ~:1576, ~:1724) | yes | earlier builds in the same list used the old scratch: an early free corrupts those BLAS |
| G-buffer / RT masks / output on resize (~:4333, d3d12_dxr.c :907, :1798) | rarely | resize frames; the old target may have been written earlier in the frame |
| BLAS of a destroyed mesh (d3d12_dxr.c ~:1353) | no | last read by an earlier frame's TLAS |
| font atlas page eviction (td5_font.c, round Y) | [UNCERTAIN] | eviction appears to rewrite a page's texels in place (upload), not to release the texture; not verified |
| device-lost recovery | no | `d3d12_flush_retired` runs after a wait-idle (or on a dead device) and releases everything |

Symptom: a GPU use-after-free. Usually wrong pixels for a frame, or (when the memory is decommitted) a page fault and
DEVICE_REMOVED with a DRED page-fault address. Not a hang. A corrupted BLAS (scratch / staging cases) gives wrong
ray-traced lighting, or worse.

## Fix (commit on round-FC, build only, runs after the merge)

`d3d12_retire` records the serial of the frame being recorded; the drain releases the resource once THAT frame's
present fence has passed (`s_serial_fence`, the same frame-serial rule the BLAS / staging arenas use since
9e564ce9). Explicit-fence retires (`d3d12_retire_at`, the copy-list staging behind `s_copy_fence`) are unchanged.
No new GPU state. `TD5RE_RETIRE_FRAME_FENCE=0` = the old rule. Cost: a resource retired in frame N lives until frame
N's fence instead of possibly one upload-flush earlier (a frame at most).

Check after the merge: the fc1 / fc5 / fc3-pool rows and the RT rows with `TD5RE_D3D_DEBUG=1`, no DRED page fault;
a selftest smoke at 8x (many texture uploads) for leaks (private bytes flat).
