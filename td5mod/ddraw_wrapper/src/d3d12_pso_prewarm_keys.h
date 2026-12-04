/* [round F FC item 5] draw-PSO keys prewarmed on the loading screen (d3d12_backend.c Backend_PsoPrewarm).
 * Captured 2026-12-03 with TD5RE_PSO_KEYS_DUMP over race-r2-stress-max, rt-sydney, v4-tunnel-no-shadow-rt,
 * fc1-roam-rt, fc3-pool-1, fc3-pool-5, roam-sprint-mp2, fc5-warm-psos and rt_bench HIGH / LOW races
 * (LOW + RT, normal + roam, split screen; ids >= 8 are the frontend's custom UI shaders); regenerate the same way when the draw
 * states change. Key layout: d3d12_get_pso. */
static const UINT64 k_pso_prewarm_keys[] = {
    0x000000ull,
    0x000410ull,
    0x000470ull,
    0x004000ull,
    0x004410ull,
    0x004470ull,
    0x0044D0ull,
    0x0044F0ull,
    0x004500ull,
    0x004C00ull,
    0x004D00ull,
    0x008400ull,
    0x008410ull,
    0x008480ull,
    0x008490ull,
    0x0084A0ull,
    0x0084C0ull,
    0x014000ull,
    0x104000ull,
    0x400040ull,
    0x400050ull,
};
