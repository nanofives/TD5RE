/**
 * ps_fx_smoke.hlsl - Procedural, texture-free smoke / dust / exhaust puff.
 *
 * Replaces the SMOKE atlas sprite. The quad is a unit square (uv 0..1). Rather
 * than a round disc that noise merely dims (which still reads as a circle), the
 * silhouette is built by DOMAIN-WARPING the sample position (so billows curl)
 * and then THRESHOLDING an fbm field — the boundary itself becomes ragged and
 * cloud-like, and dissolves as the puff ages. No texture page is sampled.
 *
 * Per-particle data rides in the vertex stream:
 *   diffuse  (COLOR0) = tint .rgb + master alpha .a
 *   specular (COLOR1) = age01 in .r  (0 = fresh, 1 = fully dissipated)
 *                       seed  in .g  (per-particle decorrelation)
 * Global animation time arrives in the b1 FxParams cbuffer.
 *
 * Blend: SRC_ALPHA / INV_SRC_ALPHA (TD5_PRESET_TRANSLUCENT_POINT_ZTEST), so the
 * returned colour is STRAIGHT (not premultiplied). Fog is applied so distant
 * smoke fades into the atmosphere like the world geometry behind it.
 */

#include "ps_common.hlsli"

cbuffer FxParams : register(b1)
{
    float g_time;   /* seconds, monotonic */
    float g_p0;     /* soft-particle flag: >0.5 = sample scene depth + fade */
    float g_p1;     /* [round Y YI] dev: 1 = draw the soft fade as a colour; [round Z ZF] 2 = linear fade,
                     * 3 / 4 = MEASURE (smoothstep / linear): every puff pixel opaque, R = soft alpha / 2,
                     * G = hard-edged alpha / 2, B = 1 (a marker no scene pixel with G <= 0.5 carries) */
    float g_p2;     /* [round Z ZF] soft-fade width in view-z units (0 = SOFT_FADE_UNITS) */
};

/* Scene depth (R32_FLOAT view of the depth buffer), bound at t1 by
 * td5_plat_fx_soft_begin. Same space as this puff's input.depth: the
 * pretransformed VS writes input.pos.z to both. [round Y YI 2026-12-01] That
 * space is the PERSPECTIVE depth since 2026-08-03 (td5_depth_persp, see
 * ps_common.hlsli), not linear, so both values go through
 * td5_persp_depth_to_linear before the difference: a raw perspective difference
 * would fade far puffs over thousands of units (invisible near any surface)
 * and near puffs over a few. */
Texture2D<float> sceneDepth : register(t1);

/* [round Z ZF] Soft-fade width in LINEAR VIEW-Z units (world units along the view axis), shaped by a
 * smoothstep. Round Y faded linearly over 0.0016 of the normalised linear depth (~312 units): a
 * road-level tyre puff is only a few hundred units tall and the chase camera looks along the road,
 * so the whole puff sat inside that band. Measured on yi2-soft-smoke (Moscow, chase camera) with the
 * TD5RE_SOFT_DEBUG=3/4 measure view, mean puff opacity vs the hard-edged draw at sim ticks 40/60/90:
 * round Y linear 312 = 0.30/0.22/0.20; smoothstep 20 = 0.95/0.92/0.90 (8-17% of the puff pixels
 * touched, the rows where the puff meets the road); 40 = 0.88 at tick 60; 80 = 0.69. So 20 keeps the
 * puff within ~10% of its density and only softens the line where it meets a surface.
 * g_p2 > 0 overrides it (dev knob TD5RE_SOFT_FADE_RANGE). */
#define SOFT_FADE_UNITS  20.0

/* Cheap hash -> value noise -> fbm. No texture, no gradient table. */
float hash21(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float vnoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + float2(1.0, 0.0));
    float c = hash21(i + float2(0.0, 1.0));
    float d = hash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float fbm2(float2 p)
{
    float s = 0.0, amp = 0.5, tot = 0.0;
    [unroll] for (int i = 0; i < 2; ++i) { s += amp * vnoise(p); tot += amp; p = p * 2.03 + 19.0; amp *= 0.5; }
    return s / tot;
}

float fbm4(float2 p)
{
    float s = 0.0, amp = 0.5, tot = 0.0;
    [unroll] for (int i = 0; i < 4; ++i) { s += amp * vnoise(p); tot += amp; p = p * 2.02 + 11.0; amp *= 0.5; }
    return s / tot;
}

float4 main(PS_INPUT input) : SV_TARGET
{
    float2 c    = input.uv * 2.0 - 1.0;          /* centered [-1,1] */
    float  age  = saturate(input.specular.r);
    float  seed = input.specular.g * 255.0;

    /* Per-puff offset + upward scroll; the field also evolves over the puff's life. */
    float2 ofs = float2(seed * 1.7, seed * 0.9) + float2(0.0, -g_time * 0.22 - age * 1.1);

    /* Per-puff FIXED rotation of the noise field (from the seed) so neighbouring
     * puffs aren't identical stamped cards — breaks the "flat repeated sprite"
     * read. Fixed (no time term) so it does not add a visible spin. */
    float  ang = seed * 0.37;
    float  ca  = cos(ang), sa = sin(ang);
    float2 cr  = float2(c.x * ca - c.y * sa, c.x * sa + c.y * ca);

    /* --- Domain warp: displace the sample position by a low-freq fbm vector so
     * the billows curl and swirl instead of staying concentric. --- */
    float2 w = float2(fbm2(cr * 1.5 + ofs),
                      fbm2(cr * 1.5 + ofs + 7.3)) - 0.5;
    float2 p = cr + w * 1.25;

    /* --- Interior billow texture (higher-octave detail on the warped position). --- */
    float n = fbm4(p * 1.7 + ofs * 0.5);

    /* --- Ragged SILHOUETTE via a noise-perturbed radius. Pushing the boundary
     * in/out per-angle keeps the outline lumpy and cloud-like even when the puff
     * is fully DENSE — the old radial+threshold reverted to a clean circle once
     * the interior filled in (the "circle behind the car" at spawn). The radius
     * erodes/shrinks toward 0 with age so the cloud breaks up and fully clears
     * as it dissipates. --- */
    float r      = length(c);
    float edge   = fbm4(cr * 2.1 + ofs * 0.6 + 30.0);    /* boundary lumpiness */
    float radius = lerp(1.05, 0.28, age);
    float ragged = r - (edge - 0.5) * 0.85;              /* ±0.42 boundary push */
    float mask   = 1.0 - smoothstep(radius - 0.28, radius + 0.06, ragged);

    /* --- DENSE interior fill that thins to ZERO at age=1 so the puff fully
     * disappears (the old 0.40 floor kept aged smoke ~40% opaque, so it lingered
     * on the ground). --- */
    float fill    = lerp(0.95, 0.0, age) * (0.80 + 0.30 * n);
    float density = saturate(mask * fill);

    float a = density * input.diffuse.a;

    /* --- Soft particles: fade as the puff approaches scene geometry so it
     * dissolves into the ground/walls instead of slicing through them as a flat
     * card. sceneDepth and input.depth are both linear [0,1]; the difference is
     * positive when the puff is in front, shrinking to 0 at the intersection. --- */
    if (g_p0 > 0.5)
    {
        float sd   = td5_persp_depth_to_linear(sceneDepth.Load(int3((int)input.pos.x, (int)input.pos.y, 0)));
        float pd   = td5_persp_depth_to_linear(saturate(input.depth));
        float range = (g_p2 > 0.0) ? g_p2 : SOFT_FADE_UNITS;
        float x    = saturate((sd - pd) * TD5_DEPTH_RANGE / range);
        bool  lin  = (g_p1 > 1.5 && g_p1 < 2.5) || g_p1 > 3.5;      /* dev 2 / 4: round Y linear curve */
        float fade = lin ? x : smoothstep(0.0, 1.0, x);
        if (g_p1 > 2.5) { if (a < 0.03) discard; return float4(0.5 * a * fade, 0.5 * a, 1.0, 1.0); }
        a *= fade;
        /* [round Y YI] dev view (TD5RE_SOFT_DEBUG=1 -> g_p1): red = fade, green = behind the scene */
        if (g_p1 > 0.5 && g_p1 < 1.5 && mask > 0.05) return float4(fade, saturate((pd - sd) * 200.0), 0.0, 1.0);
    }

    if (a < 0.03) discard;

    /* Internal shading: denser pockets read darker, wispy edges lighter. */
    float3 col = input.diffuse.rgb * (0.74 + 0.28 * n);

    return ApplyFogAndAlphaTest(float4(col, a), input.depth);
}
