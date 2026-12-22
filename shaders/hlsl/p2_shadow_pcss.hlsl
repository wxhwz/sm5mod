/* ============================================================================
 * p2_shadow_pcss.hlsl - Dual-Cascade Contact-Hardening Soft Shadows (ps_2_b)
 *
 * Vectorized rotated Vogel/Poisson PCF + lightweight contact-hardening PCSS +
 * terrain (LNDB) dynamic skylight shadow tint.
 *
 * Compiled offline with fxc.exe /O3 /T ps_2_b into
 * shaders/compiled/shadow_p2_shaders.h:
 *   - Pairs cleanly with SM5 stock vs_2_0, zero flow control, < 180 ops so
 *     the MSAA Z-Replay alpha-only PS backward slicer (256-op cap) strips all
 *     shadow taps automatically.
 *
 * Shared cascade + P2.3 PS constant registers (100% free across all 6 stock PS):
 *   c19..c22 : T_far->near columns (reprojects Far shadow UV -> Near shadow UV)
 *   c28      : g_sh_filt = (near_rad_uv, far_rad_tex, pcss_gain, near_min_ratio)
 *   c29      : g_sh_lndb = (sky_tint_r, sky_tint_g, sky_tint_b, lndb_alpha_scale)
 *   c30      : g_sh_near = (1/near_size, near_size, slope_bias_at_max, dbg_near_only)
 * ============================================================================ */

float4 g_t_col0  : register(c19);
float4 g_t_col1  : register(c20);
float4 g_t_col2  : register(c21);
float4 g_t_col3  : register(c22);

float4 g_sh_filt : register(c28); /* (near_rad_uv, far_rad_tex, pcss_gain, near_min_ratio) */
float4 g_sh_lndb : register(c29); /* (sky_r, sky_g, sky_b, alpha_scale) */
float4 g_sh_near : register(c30); /* (inv_near_w, near_w, slope_bias_at_max, dbg_near_only) */

static const float3 kUnpack24 = float3(0.99609375, 0.00389099121, 1.52587891e-005);

/* 8-tap Vogel Spiral Disk (golden angle 2.39996323, optimal area uniformity) */
static const float2 kVogel8[8] = {
    float2(-0.1843,  0.1689),
    float2( 0.3859, -0.1965),
    float2(-0.5189, -0.2093),
    float2( 0.3607,  0.5573),
    float2( 0.1319, -0.7397),
    float2(-0.6990,  0.4483),
    float2( 0.8981,  0.0769),
    float2(-0.5075, -0.8180)
};

/* 4-tap wide blocker search / Far rotated Poisson disk */
static const float2 kDisk4[4] = {
    float2(-0.3720,  0.7180),
    float2( 0.7610,  0.3410),
    float2( 0.2890, -0.7820),
    float2(-0.7420, -0.3120)
};

float unpack_sm24(sampler2D sm, float2 uv)
{
    return dot(tex2D(sm, uv).rgb, kUnpack24);
}

/* World-locked high-frequency IGN rotation from Near shadow texels (zero camera crawl) */
float2 compute_rot(float2 uv_near, float near_w)
{
    float2 cell = floor(uv_near * (near_w * 4.0));
    float h = frac(52.9829189 * frac(dot(cell, float2(0.06711056, 0.00583715))));
    float ang = h * 6.2831853;
    float s, c;
    sincos(ang, s, c);
    return float2(c, s);
}

/* Evaluate Dual-Cascade Shadow (returns 0 = lit, 1 = shadowed):
 *   Near: 4-tap vectorized blocker search + contact-hardening 8-tap rotated Vogel PCF
 *   Far : 4-tap vectorized rotated Poisson PCF */
float eval_dual_shadow(float4 t_far, float4 sc_sm, sampler2D sFar, sampler2D sNear)
{
    float4 n4;
    n4.x = dot(t_far, g_t_col0);
    n4.y = dot(t_far, g_t_col1);
    n4.z = dot(t_far, g_t_col2);
    n4.w = dot(t_far, g_t_col3);
    float3 nuv = n4.xyz / n4.w;
    float  nz  = saturate(nuv.z);

    /* Smooth border blend mask inside Near ortho box [0.02 .. 0.98] */
    float3 d_edge = abs(nuv - 0.5);
    float  max_e  = max(max(d_edge.x, d_edge.y), d_edge.z);
    float  near_mask = saturate((0.48 - max_e) * 12.5);

    float2 cs = compute_rot(nuv.xy, g_sh_near.y);

    /* --- Near Stage 1: 4-tap Vectorized Blocker Search --- */
    float  r_max    = g_sh_filt.x;
    float2 bsx      = cs * (r_max * 1.15);
    float2 bsy      = float2(-bsx.y, bsx.x);

    float4 db;
    db.x = unpack_sm24(sNear, nuv.xy + kDisk4[0].x * bsx + kDisk4[0].y * bsy);
    db.y = unpack_sm24(sNear, nuv.xy + kDisk4[1].x * bsx + kDisk4[1].y * bsy);
    db.z = unpack_sm24(sNear, nuv.xy + kDisk4[2].x * bsx + kDisk4[2].y * bsy);
    db.w = unpack_sm24(sNear, nuv.xy + kDisk4[3].x * bsx + kDisk4[3].y * bsy);

    float  z_blk_cmp = nz - g_sh_near.z * 0.65;
    float4 hit4      = (db < z_blk_cmp) ? float4(1, 1, 1, 1) : float4(0, 0, 0, 0);
    float  cnt_blk   = dot(hit4, float4(1, 1, 1, 1));
    float  avg_blk   = dot(db, hit4) / max(cnt_blk, 1.0);
    float  dz        = max(nz - avg_blk, 0.0);

    float  use_pcss = (g_sh_filt.z > 0.0001) ? 1.0 : 0.0;
    float  penumbra = lerp(1.0, lerp(g_sh_filt.w, 1.0, saturate(dz * g_sh_filt.z)), use_pcss);
    float  z_cmp_n  = nz - g_sh_near.z * penumbra;

    /* --- Near Stage 2: 8-tap Vectorized Rotated Vogel Disk PCF --- */
    float2 px = cs * (r_max * penumbra);
    float2 py = float2(-px.y, px.x);

    float4 dn0, dn1;
    dn0.x = unpack_sm24(sNear, nuv.xy + kVogel8[0].x * px + kVogel8[0].y * py);
    dn0.y = unpack_sm24(sNear, nuv.xy + kVogel8[1].x * px + kVogel8[1].y * py);
    dn0.z = unpack_sm24(sNear, nuv.xy + kVogel8[2].x * px + kVogel8[2].y * py);
    dn0.w = unpack_sm24(sNear, nuv.xy + kVogel8[3].x * px + kVogel8[3].y * py);
    dn1.x = unpack_sm24(sNear, nuv.xy + kVogel8[4].x * px + kVogel8[4].y * py);
    dn1.y = unpack_sm24(sNear, nuv.xy + kVogel8[5].x * px + kVogel8[5].y * py);
    dn1.z = unpack_sm24(sNear, nuv.xy + kVogel8[6].x * px + kVogel8[6].y * py);
    dn1.w = unpack_sm24(sNear, nuv.xy + kVogel8[7].x * px + kVogel8[7].y * py);

    float4 sn0 = (dn0 < z_cmp_n) ? float4(0.125, 0.125, 0.125, 0.125) : float4(0, 0, 0, 0);
    float4 sn1 = (dn1 < z_cmp_n) ? float4(0.125, 0.125, 0.125, 0.125) : float4(0, 0, 0, 0);
    float  sh_near = dot(sn0 + sn1, float4(1, 1, 1, 1));

    /* --- Far Cascade: 4-tap Vectorized Rotated Poisson PCF --- */
    float3 fuv     = t_far.xyz / t_far.w;
    float  fz      = saturate(fuv.z);
    float2 r_far   = sc_sm.xy * g_sh_filt.y;
    float2 fx      = cs * r_far;
    float2 fy      = float2(-cs.y, cs.x) * r_far;
    float  z_cmp_f = fz - g_sh_near.z * 0.35;

    float4 df;
    df.x = unpack_sm24(sFar, fuv.xy + kDisk4[0].x * fx + kDisk4[0].y * fy);
    df.y = unpack_sm24(sFar, fuv.xy + kDisk4[1].x * fx + kDisk4[1].y * fy);
    df.z = unpack_sm24(sFar, fuv.xy + kDisk4[2].x * fx + kDisk4[2].y * fy);
    df.w = unpack_sm24(sFar, fuv.xy + kDisk4[3].x * fx + kDisk4[3].y * fy);

    float4 sf     = (df < z_cmp_f) ? float4(0.25, 0.25, 0.25, 0.25) : float4(0, 0, 0, 0);
    float  sh_far = dot(sf, float4(1, 1, 1, 1));

    float sh_blend = lerp(sh_far, sh_near, near_mask);
    float sh_dbg   = near_mask * sh_near;
    return lerp(sh_blend, sh_dbg, g_sh_near.w);
}

/* ============================================================================
 * Case 0: ps_C363FD27 - Terrain Shadow Overlay (LandscapeBlendShadow / LNDB)
 * ============================================================================ */
float4 g_lndb_sdplane : register(c2);
float4 g_lndb_basecol : register(c3);
float4 g_lndb_scsm    : register(c27);
sampler2D g_s0        : register(s0);
sampler2D g_s1        : register(s1);
sampler2D g_sNear     : register(s7);

float4 ps_p2_c363fd27_fog(
    float4 t1 : TEXCOORD1,
    float3 t2 : TEXCOORD2,
    float3 t3 : TEXCOORD3
) : COLOR0
{
    float sh    = eval_dual_shadow(t1, g_lndb_scsm, g_s0, g_sNear);
    float plane = saturate(dot(g_lndb_sdplane, t1));
    float alpha = saturate(sh * plane * g_lndb_basecol.w * g_sh_lndb.w);
    float3 scol = g_lndb_basecol.rgb + g_sh_lndb.rgb;
    float3 col  = t2 * scol + t3;
    return float4(col, alpha);
}

float4 ps_p2_c363fd27_nofog(
    float4 t1 : TEXCOORD1
) : COLOR0
{
    float sh    = eval_dual_shadow(t1, g_lndb_scsm, g_s0, g_sNear);
    float plane = saturate(dot(g_lndb_sdplane, t1));
    float alpha = saturate(sh * plane * g_lndb_basecol.w * g_sh_lndb.w);
    float3 scol = g_lndb_basecol.rgb + g_sh_lndb.rgb;
    return float4(scol, alpha);
}

/* ============================================================================
 * Case 1: ps_9FB4F212 - Lit Textured (Characters / Weapons / Props)
 * ============================================================================ */
float4 g_9fb_sdplane : register(c0);
float4 g_9fb_scsm    : register(c2);
float4 g_9fb_vsamap  : register(c26);

float4 ps_p2_9fb4f212(
    float2 t0 : TEXCOORD0,
    float4 t1 : TEXCOORD1,
    float4 t2 : TEXCOORD2,
    float3 t3 : TEXCOORD3,
    float3 t4 : TEXCOORD4,
    float3 t5 : TEXCOORD5,
    float3 t6 : TEXCOORD6,
    float3 t7 : TEXCOORD7
) : COLOR0
{
    float  sh   = eval_dual_shadow(t1, g_9fb_scsm, g_s1, g_sNear);
    float  lit  = 1.0 - sh * saturate(dot(g_9fb_sdplane, t1));
    float4 tex  = tex2D(g_s0, t0);
    float3 diff = t4 * lit + t2.rgb;
    float3 spec = t5 * lit + t3;
    float  amap = saturate(tex.w * g_9fb_vsamap.y + g_9fb_vsamap.z);
    float  smap = saturate(tex.w * g_9fb_vsamap.w + g_9fb_vsamap.x);
    float3 col  = diff * tex.rgb + spec * smap;
    col = lerp(t7, col, t6);
    return float4(col, t2.w * amap);
}

/* ============================================================================
 * Case 2: ps_D796AC6C - Lit Textured B
 * ============================================================================ */
float4 g_d79_vsamap  : register(c0);
float4 g_d79_scsm    : register(c1);
float4 g_d79_sdplane : register(c2);

float4 ps_p2_d796ac6c(
    float2 t0 : TEXCOORD0,
    float4 t1 : TEXCOORD1,
    float4 t2 : TEXCOORD2,
    float3 t3 : TEXCOORD3,
    float3 t4 : TEXCOORD4,
    float3 t5 : TEXCOORD5,
    float3 t6 : TEXCOORD6,
    float3 t7 : TEXCOORD7
) : COLOR0
{
    float  sh   = eval_dual_shadow(t1, g_d79_scsm, g_s1, g_sNear);
    float  lit  = 1.0 - sh * saturate(dot(g_d79_sdplane, t1));
    float4 tex  = tex2D(g_s0, t0);
    float3 diff = t4 * lit + t2.rgb;
    float3 spec = t5 * lit + t3;
    float  amap = saturate(tex.w * g_d79_vsamap.y + g_d79_vsamap.z);
    float  smap = saturate(tex.w * g_d79_vsamap.w + g_d79_vsamap.x);
    float3 col  = diff * tex.rgb + spec * smap;
    col = lerp(t7, col, t6);
    return float4(col, t2.w * amap);
}

/* ============================================================================
 * Case 3: ps_E6B834AB - nStageNum Lit (Buildings / Stage Objects / Foliage)
 * ============================================================================ */
float4 g_e6b_nstagenum : register(c0);
float4 g_e6b_vsamap    : register(c1);
float4 g_e6b_scsm      : register(c2);
float4 g_e6b_sdplane   : register(c3);

float4 ps_p2_e6b834ab(
    float2 t0 : TEXCOORD0,
    float4 t1 : TEXCOORD1,
    float4 t2 : TEXCOORD2,
    float3 t3 : TEXCOORD3,
    float3 t4 : TEXCOORD4,
    float3 t5 : TEXCOORD5,
    float3 t6 : TEXCOORD6,
    float3 t7 : TEXCOORD7
) : COLOR0
{
    float  sh   = eval_dual_shadow(t1, g_e6b_scsm, g_s1, g_sNear);
    float  lit  = 1.0 - sh * saturate(dot(g_e6b_sdplane, t1));
    float4 tex  = tex2D(g_s0, t0);
    float3 diff = t4 * lit + t2.rgb;
    float3 spec = t5 * lit + t3;
    float  smap = saturate(tex.w * g_e6b_vsamap.w + g_e6b_vsamap.x);
    float  amap = saturate(tex.w * g_e6b_vsamap.y + g_e6b_vsamap.z);
    float  no_tex   = (0.5 - g_e6b_nstagenum.x >= 0.0) ? 1.0 : 0.0;
    float3 eff_spec = lerp(spec * smap, spec, no_tex);
    float4 eff_alb  = lerp(float4(tex.rgb, amap), float4(1.0, 1.0, 1.0, 1.0), no_tex);
    float3 col      = diff * eff_alb.rgb + eff_spec;
    col = lerp(t7, col, t6);
    return float4(col, eff_alb.w * t2.w);
}

/* ============================================================================
 * Case 4: ps_D672DDB7 - Untextured Lit
 * ============================================================================ */
float4 g_d67_scsm    : register(c0);
float4 g_d67_sdplane : register(c1);

float4 ps_p2_d672ddb7(
    float4 t0 : TEXCOORD0,
    float4 t1 : TEXCOORD1,
    float3 t2 : TEXCOORD2,
    float3 t3 : TEXCOORD3,
    float3 t4 : TEXCOORD4,
    float3 t5 : TEXCOORD5,
    float3 t6 : TEXCOORD6
) : COLOR0
{
    float  sh   = eval_dual_shadow(t0, g_d67_scsm, g_s0, g_sNear);
    float  lit  = 1.0 - sh * saturate(dot(g_d67_sdplane, t0));
    float3 diff = t3 * lit + t1.rgb;
    float3 spec = t4 * lit + t2;
    float3 col  = diff + spec;
    col = lerp(t6, col, t5);
    return float4(col, t1.w);
}
