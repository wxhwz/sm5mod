/* ============================================================================
 * p3_pbr.hlsl - Per-Pixel GGX PBR + Hemisphere Sky/Ground Ambient +
 *               Analytical Specular IBL + Dual-Cascade PCSS Soft Shadows +
 *               Screen-Space Cotangent-Frame Companion BC5 (ATI2) Normal Maps
 *
 * Compiled offline by tools/compile_shaders.py via fxc.exe /O3 /T ps_3_0
 * (11 battle pixel shaders across Character/Cloth, StageObj, Foliage, Terrain).
 * Uses [loop] on shadow taps to preserve ample ps_3_0 instruction headroom.
 * ============================================================================ */

/* ---- Dual-Cascade + PCSS Shadow Registers ---- */
float4 g_t_col0  : register(c19);
float4 g_t_col1  : register(c20);
float4 g_t_col2  : register(c21);
float4 g_t_col3  : register(c22);
float4 g_sh_filt : register(c28); /* (near_rad_uv, far_rad_tex, pcss_gain, near_min_ratio) */
float4 g_sh_lndb : register(c29);
float4 g_sh_near : register(c30); /* (inv_near_w, near_w, slope_bias_at_max, dbg_near_only) */

/* ---- Global Scene Lighting, PBR & Normal Map Constants (uploaded per light-set) ---- */
float4 g_p3_l0_dir : register(c32); /* (L0_to_light.xyz, l0_enable) */
float4 g_p3_l0_col : register(c33); /* (DirLight[0].col.rgb [pre-zeroed], nrm_micro_ao) */
float4 g_p3_l1_dir : register(c34); /* (L1_to_light.xyz, l1_enable [0 if col1==0]) */
float4 g_p3_l1_col : register(c35); /* (DirLight[1].col.rgb [pre-zeroed], 0) */
float4 g_p3_sky    : register(c36); /* (CPU-precomputed zenith sky_col.rgb, 1/(1+char_diff_wrap)) */
float4 g_p3_gnd    : register(c37); /* (CPU-precomputed warm gnd_col.rgb, hemi_strength) */
float4 g_p3_pbr0   : register(c38); /* (rough_min, rough_max, spec_scale, ibl_spec_scale) */
float4 g_p3_pbr1   : register(c39); /* (char_metal_max, stage_metal_max, metal_diff_keep, char_rim_scale) */
float4 g_p3_pbr2   : register(c40); /* (foliage_wrap, terrain_spec_scale, terrain_rough_min, debug_view) */
float4 g_p3_flags  : register(c41); /* (cascade_active, soft_shadow_active, inv_spec_clamp, char_diff_wrap) */
float4 g_p3_nrm0   : register(c42); /* (nrm_enable, char_nrm_str, stage_nrm_str, terrain_nrm_str) */
float4 g_p3_nrm1   : register(c43); /* (nrm_rough_couple, nrm_fade_inv_dist, nrm_sign_y, foliage_nrm_str) */
float4 g_p3_nrm2   : register(c44); /* (CPU-precomputed 3D sky-dome key L_sky.xyz, nrm_amb_relief) */

/* ---- Samplers (s8..s10 lie outside the game's 8-stage texture cache) ---- */
sampler2D g_s0    : register(s0);
sampler2D g_s1    : register(s1);
sampler2D g_s2    : register(s2);
sampler2D g_s3    : register(s3);
sampler2D g_sNear : register(s7);
sampler2D g_sNrm0 : register(s8);
sampler2D g_sNrm1 : register(s9);
sampler2D g_sNrm2 : register(s10);

static const float3 kUnpack24 = float3(0.99609375, 0.00389099121, 1.52587891e-005);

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

static const float2 kDisk4[4] = {
    float2(-0.3720,  0.7180),
    float2( 0.7610,  0.3410),
    float2( 0.2890, -0.7820),
    float2(-0.7420, -0.3120)
};

float unpack_sm24(sampler2D sm, float2 uv)
{
    return dot(tex2Dlod(sm, float4(uv, 0.0, 0.0)).rgb, kUnpack24);
}

float2 compute_rot(float2 uv_grid)
{
    float  h = frac(52.9829189 * frac(dot(floor(uv_grid), float2(0.06711056, 0.00583715))));
    /* Fast unit-circle rotation: sweeps full 360 deg continuously without 8-slot ps_3_0 sincos */
    float2 v = abs(frac(float2(h, h + 0.25)) * 4.0 - 2.0) - 1.0;
    return normalize(v);
}

/* Dynamic-branched Dual-Cascade PCSS/Vogel Shadow (returns 0 = lit, 1 = shadowed). */
float eval_dual_shadow_p3(float4 t_far, float4 sc_sm, sampler2D sFar, sampler2D sNear)
{
    float sh_near   = 0.0;
    float sh_far    = 0.0;
    float near_mask = 0.0;

    float soft_on   = g_p3_flags.y;
    float far_rad_m = lerp(1.0, g_sh_filt.y, soft_on);
    float slope_b   = lerp(0.00010, g_sh_near.z, soft_on);
    float3 fuv      = t_far.xyz / t_far.w;
    float2 cs       = compute_rot(fuv.xy * 16384.0);

    [branch]
    if (g_p3_flags.x > 0.5)
    {
        float4 n4 = float4(dot(t_far, g_t_col0), dot(t_far, g_t_col1),
                           dot(t_far, g_t_col2), dot(t_far, g_t_col3));
        float3 nuv = n4.xyz / n4.w;
        float  nz  = saturate(nuv.z);

        float3 d_edge = abs(nuv - 0.5);
        near_mask = saturate((0.48 - max(max(d_edge.x, d_edge.y), d_edge.z)) * 12.5);

        [branch]
        if (near_mask > 0.001)
        {
            float  r_max = lerp(g_sh_near.x * 1.25, g_sh_filt.x, soft_on);
            float  pen   = 1.0;

            [branch]
            if (soft_on > 0.5 && g_sh_filt.z > 0.0001)
            {
                float2 bsx = cs * (r_max * 1.15);
                float2 bsy = float2(-bsx.y, bsx.x);
                float  z_b = nz - slope_b * 0.65;
                float  sum_blk = 0.0;
                float  cnt_blk = 0.0;
                [loop]
                for (int bi = 0; bi < 4; ++bi)
                {
                    float d = unpack_sm24(sNear, nuv.xy + kDisk4[bi].x * bsx + kDisk4[bi].y * bsy);
                    float h = (d < z_b) ? 1.0 : 0.0;
                    sum_blk += d * h;
                    cnt_blk += h;
                }
                float avg_blk = sum_blk / max(cnt_blk, 1.0);
                pen = lerp(g_sh_filt.w, 1.0, saturate(max(nz - avg_blk, 0.0) * g_sh_filt.z));
            }

            float  z_cmp = nz - slope_b * pen;
            float2 px    = cs * (r_max * pen);
            float2 py    = float2(-px.y, px.x);

            float sh_acc = 0.0;
            [loop]
            for (int vi = 0; vi < 8; ++vi)
            {
                float d = unpack_sm24(sNear, nuv.xy + kVogel8[vi].x * px + kVogel8[vi].y * py);
                sh_acc += (d < z_cmp) ? 0.125 : 0.0;
            }
            sh_near = sh_acc;
        }
    }

    [branch]
    if (near_mask < 0.999)
    {
        float  fz    = saturate(fuv.z);
        float2 r_far = sc_sm.xy * far_rad_m;
        float2 fx    = cs * r_far;
        float2 fy    = float2(-cs.y, cs.x) * r_far;
        float  z_cmp = fz - slope_b * 0.35;

        float far_acc = 0.0;
        [loop]
        for (int fi = 0; fi < 4; ++fi)
        {
            float d = unpack_sm24(sFar, fuv.xy + kDisk4[fi].x * fx + kDisk4[fi].y * fy);
            far_acc += (d < z_cmp) ? 0.25 : 0.0;
        }
        sh_far = far_acc;
    }

    float sh_blend = lerp(sh_far, sh_near, near_mask);
    return lerp(sh_blend, near_mask * sh_near, g_sh_near.w);
}

/* ---- Core GGX Microfacet Specular Lobe (Branchless, Fast Smith Vis) ---- */
float3 eval_ggx_lobe(float3 N, float3 V, float3 L, float vis_v, float NdotL,
                     float alpha2, float k_smith, float3 F0)
{
    float3 H     = normalize(V + L);
    float  NdotH = saturate(dot(N, H));
    float  VdotH = saturate(dot(V, H));

    float  d_den = NdotH * NdotH * (alpha2 - 1.0) + 1.0;
    float  D     = alpha2 / (3.14159265 * d_den * d_den + 1e-4);

    float  vis_l = NdotL * (1.0 - k_smith) + k_smith;
    float  Vis   = 0.25 / (vis_v * vis_l + 1e-4);

    float  omv   = 1.0 - VdotH;
    float  omv2  = omv * omv;
    float3 F     = F0 + (1.0 - F0) * (omv2 * omv2 * omv);

    return (D * Vis * NdotL) * F;
}

/* ---- 3D Sky-Dome + Warm Ground Bounce Ambient + Normal-Map Micro-Relief ----
 * Uses precomputed pure tangent-plane perturbation projections (d_sky, d_cross)
 * shared with frontal sun relief (0 redundant math, strictly zero-mean on 360-deg walls):
 *   1) Macro 3D sky-dome gradient (vertical zenith + circumsolar sky scatter vs warm ground)
 *   2) Zero-mean micro-normal directional sky relief along L_sky + orthogonal warm bounce
 *   3) Micro-cavity horizon self-occlusion from ts_nz = sqrt(1 - xy^2)
 *   4) Identically 1.0x macro ambient when nrm_enable==0 or on flat areas (dN_tan==0, ts_nz==1) */
float3 eval_hemi_ambient(float3 N, float d_sky, float d_cross, float ts_nz, float sun_vis)
{
    float  hemi_t   = saturate(N.y * 0.42 + dot(N, g_p3_nrm2.xyz) * 0.12 + 0.5);
    float3 amb      = lerp(g_p3_gnd.rgb, g_p3_sky.rgb, hemi_t);

    float  sh_boost = lerp(1.0, 0.65, sun_vis);
    float  micro_l  = clamp(1.0 + d_sky * (g_p3_nrm2.w * sh_boost), 0.52, 1.48);
    float  warm_b   = saturate(d_cross) * (0.35 * g_p3_nrm2.w * sh_boost);
    float  micro_ao = 1.0 - (1.0 - ts_nz) * g_p3_l0_col.w;
    return (amb * micro_l + g_p3_gnd.rgb * warm_b) * micro_ao;
}

/* ---- Companion BC5/ATI2 Normal Decode & Cotangent-Frame TBN ----
 * D3D9 ATI2 channel order:
 *   Block 0 (BC5_UNORM Red = nx) -> tex2D().g
 *   Block 1 (BC5_UNORM Green = ny) -> tex2D().r
 * Flat placeholder texture (128,128,255,255) has .gr == (0.502, 0.502) -> dot(nxy,nxy) == 0.000031 */
float2 decode_nrm_ati2(sampler2D sNrm, float2 uv)
{
    float2 nxy = tex2D(sNrm, uv).gr * 2.0 - 1.0;
    nxy.y *= g_p3_nrm1.z;
    /* Tight deadzone (0.000045 > flat placeholder 0.000031) preserves far mip slopes */
    return (dot(nxy, nxy) < 0.000045) ? float2(0.0, 0.0) : nxy;
}

/* Christian Schuler Screen-Space Cotangent Frame TBN (zero model vertex changes).
 * IMPORTANT: Call ONLY inside uniform control flow (ddx/ddy require valid 2x2 quads).
 * Handedness verified against live engine Right-Handed View/Proj:
 *   dp1 = +dx * Right, dp2 = -dy * Up, duv1 = (+du, 0), duv2 = (0, +dv)
 *   cross(N_geom, dp2) = +dy * Right -> T aligns with +U (+Right)
 *   cross(dp1, N_geom) = -dx * Up    -> B aligns with +V (-Up, DirectX Y-down) */
float3 apply_cotangent_frame(float3 N_geom, float3 P_rel, float2 uv, float2 nxy,
                             float eff_str, out float3 out_ts_nrm, out float out_rough_delta)
{
    float3 dp1  = ddx(P_rel);
    float3 dp2  = ddy(P_rel);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);

    float uv_step2 = max(dot(duv1, duv1), dot(duv2, duv2));
    float mip_comp = 1.0 + saturate((uv_step2 - 0.000016) * 3500.0) * 0.95;

    float2 xy  = nxy * (eff_str * mip_comp);
    float  xy2 = dot(xy, xy);
    /* Clamp slope cleanly so nz >= 0.316 (prevents grazing black artifacts) */
    if (xy2 > 0.90) { xy *= rsqrt(xy2 * 1.1111111); xy2 = 0.90; }
    float nz = sqrt(1.0 - xy2);
    out_ts_nrm      = float3(xy.x, xy.y, nz);
    out_rough_delta = saturate(xy2 * 1.6) * g_p3_nrm1.x;

    float3 dp2perp = cross(N_geom, dp2);
    float3 dp1perp = cross(dp1, N_geom);
    float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

    float3 T_hat = T * rsqrt(max(dot(T, T), 1e-24));
    float3 B_hat = B * rsqrt(max(dot(B, B), 1e-24));
    return normalize(T_hat * xy.x + B_hat * xy.y + N_geom * nz);
}

float3 perturb_single_layer(float3 N_geom, float3 P_rel, float dist, float2 uv,
                            float base_str, float fade_scale, float mask,
                            out float3 out_ts_nrm, out float out_rough_delta)
{
    out_ts_nrm      = float3(0.0, 0.0, 1.0);
    out_rough_delta = 0.0;
    float3 N_out    = N_geom;
    [branch]
    if (g_p3_nrm0.x > 0.5 && base_str > 0.001)
    {
        float2 nxy  = decode_nrm_ati2(g_sNrm0, uv);
        /* Plateau at 1.0 up to ~39% of effective fade dist, then smooth linear fade to 0 */
        float  fade = saturate(1.65 - dist * (g_p3_nrm1.y * fade_scale * 1.65));
        N_out = apply_cotangent_frame(N_geom, P_rel, uv, nxy, base_str * fade * mask,
                                      out_ts_nrm, out_rough_delta);
    }
    return N_out;
}

/* ---- Compile-Time Specialized Per-Pixel GGX PBR + 3D Sky/Bounce Ambient Core ----
 * MAT_KIND: 0 = Character/Cloth, 1 = StageObj, 2 = Foliage/T0 (runtime t0.z), 3 = Terrain */
float3 eval_p3_pbr(
    int    MAT_KIND,
    float3 albedo,
    float  smap,
    float3 mat_diff,
    float3 mat_amb,
    float3 cSpec_rgb,
    float  spec_pow,
    float  spec_en,
    float3 cEmis,
    float3 N,
    float3 N_geom,
    float3 V,
    float  lit_sh,
    float  mat_type_rt,
    float3 ts_nrm,
    float  nrm_rough_delta
)
{
    float3 L0   = g_p3_l0_dir.xyz;
    float3 L1   = g_p3_l1_dir.xyz;
    float3 col0 = g_p3_l0_col.rgb;
    float3 col1 = g_p3_l1_col.rgb;

    float NdotV   = max(dot(N, V), 0.001);
    float raw_nl0 = dot(N, L0);
    float raw_nl1 = dot(N, L1);

    /* C1-smooth sun visibility factor (0 in cast shadow OR back-facing, 1 in direct sun) */
    float sun_vis = lit_sh * saturate(raw_nl0 * 3.0);

    float is_foliage = (MAT_KIND == 2) ? ((mat_type_rt > 1.5) ? 1.0 : 0.0) : 0.0;

    /* Diffuse with optional subtle wrap (foliage / char) */
    float diff0, diff1;
    if (MAT_KIND == 0)
    {
        float wrap = g_p3_flags.w;
        diff0 = saturate((raw_nl0 + wrap) * g_p3_sky.w);
        diff1 = saturate((raw_nl1 + wrap) * g_p3_sky.w);
        /* Smooth per-pixel character backlit rim */
        float rim_f = 1.0 - NdotV;
        rim_f = rim_f * rim_f;
        rim_f = rim_f * rim_f * g_p3_pbr1.w;
        diff0 = saturate(diff0 + rim_f * saturate(dot(-L0, V)));
    }
    else if (MAT_KIND == 2)
    {
        float wrap  = is_foliage * g_p3_pbr2.x;
        float inv_w = 1.0 / (1.0 + wrap);
        diff0 = saturate((raw_nl0 + wrap) * inv_w);
        diff1 = saturate((raw_nl1 + wrap) * inv_w);
    }
    else
    {
        diff0 = saturate(raw_nl0);
        diff1 = saturate(raw_nl1);
    }

    /* Derive PBR roughness & metallic from stock smap + cSpec.rgb + cSpec.w */
    float spec_luma = max(cSpec_rgb.r, max(cSpec_rgb.g, cSpec_rgb.b));
    float spec_sig  = saturate(smap * saturate(spec_luma * 1.45) * spec_en);

    float shininess      = clamp(spec_pow, 2.0, 128.0);
    float rough_from_pow = sqrt(2.0 / (shininess + 2.0));
    float r_min_eff      = (MAT_KIND == 3) ? g_p3_pbr2.z
                         : (MAT_KIND == 2) ? max(g_p3_pbr0.x, is_foliage * 0.72)
                         : g_p3_pbr0.x;
    float rough_hi       = (MAT_KIND == 3) ? 0.92 : g_p3_pbr0.y;
    float rough_lo       = clamp(rough_from_pow * 0.78, r_min_eff, rough_hi);
    float rough_base     = lerp(rough_hi, rough_lo, spec_sig);
    float rough          = min(rough_base + nrm_rough_delta * (1.0 - rough_base), 0.96);

    float metal_cap = (MAT_KIND == 0) ? g_p3_pbr1.x
                    : (MAT_KIND == 1) ? g_p3_pbr1.y
                    : (MAT_KIND == 2) ? ((1.0 - is_foliage) * g_p3_pbr1.y)
                    : 0.0;
    float metallic  = (MAT_KIND == 3) ? 0.0 : (smoothstep(0.28, 0.85, spec_sig) * metal_cap);

    float3 total_spec = float3(0.0, 0.0, 0.0);

    [branch]
    if (spec_sig > 0.004)
    {
        float  alpha   = rough * rough;
        float  alpha2  = max(alpha * alpha, 0.0016);
        float  r_k     = rough + 1.0;
        float  k_smith = (r_k * r_k) * 0.125;
        float  vis_v   = NdotV * (1.0 - k_smith) + k_smith;

        float3 cspec_norm = cSpec_rgb / max(spec_luma, 0.001);
        float3 F0_diel    = float3(0.04, 0.04, 0.04) * lerp(float3(1.0, 1.0, 1.0), cspec_norm, 0.30);
        float3 F0         = lerp(F0_diel, saturate(albedo * 1.08), metallic);

        float  nl0_s     = saturate(raw_nl0);
        float  spec_mult = (MAT_KIND == 3) ? g_p3_pbr2.y
                         : (MAT_KIND == 2) ? (g_p3_pbr0.z * lerp(1.0, 0.25, is_foliage))
                         : g_p3_pbr0.z;

        float3 sd = eval_ggx_lobe(N, V, L0, vis_v, nl0_s, alpha2, k_smith, F0) * (col0 * lit_sh);
        [branch]
        if (g_p3_l1_dir.w > 0.5)
        {
            sd += eval_ggx_lobe(N, V, L1, vis_v, saturate(raw_nl1), alpha2, k_smith, F0) * col1;
        }
        sd *= (spec_sig * spec_mult) * lerp(float3(1.0, 1.0, 1.0), cspec_norm, 0.45 * (1.0 - metallic));

        /* Analytical 3D Sky-Dome Specular IBL */
        float3 R       = reflect(-V, N);
        float  env_t   = smoothstep(-0.35, 0.55, dot(R, g_p3_nrm2.xyz));
        float3 env_sky = g_p3_sky.rgb * 1.15 + col0 * 0.22;
        float3 env_gnd = g_p3_gnd.rgb * 0.78;
        float3 env_col = lerp(env_gnd, env_sky, env_t) * lerp(0.68, 1.0, sun_vis);

        float  omv   = 1.0 - NdotV;
        float  omv2  = omv * omv;
        float  inv_r = 1.0 - rough;
        float3 F_env = F0 + (max(float3(inv_r, inv_r, inv_r), F0) - F0) * (omv2 * omv2 * omv);

        float  ibl_w = g_p3_pbr0.w * spec_sig
                     * ((MAT_KIND == 3) ? 0.45 : ((MAT_KIND == 2) ? (1.0 - is_foliage) : 1.0));
        float3 sibl  = env_col * F_env * (1.0 - rough * 0.68) * ibl_w;

        /* Hue-preserving Reinhard specular roll-off (g_p3_flags.z = 1 / spec_clamp) */
        float3 sp_raw = sd + sibl;
        float  sp_max = max(sp_raw.r, max(sp_raw.g, sp_raw.b));
        total_spec    = sp_raw / (1.0 + sp_max * g_p3_flags.z);
    }

    /* Energy-conserving diffuse + 3D Sky/Bounce Ambient + Frontal Sun Relief & Micro-Cavity Shadowing */
    float3 dN_tan    = N - N_geom * ts_nrm.z;
    float  d_sky     = dot(dN_tan, g_p3_nrm2.xyz);
    float  d_cross   = dN_tan.z * g_p3_nrm2.x - dN_tan.x * g_p3_nrm2.z;
    float  nl0_geom  = saturate(dot(N_geom, L0));
    float  frontal   = nl0_geom * nl0_geom * ((MAT_KIND == 0) ? 0.55 : 1.0);
    float  front_mod = clamp(1.0 + d_sky * (1.25 * g_p3_nrm2.w * frontal), 0.55, 1.45);
    float  direct_ao = 1.0 - (1.0 - ts_nrm.z) * (g_p3_l0_col.w * 1.15);
    diff0 *= front_mod * direct_ao;

    float  kD       = (MAT_KIND == 3) ? 1.0 : lerp(1.0, g_p3_pbr1.z, metallic);
    float3 hemi_amb = eval_hemi_ambient(N, d_sky, d_cross, ts_nrm.z, sun_vis);
    float3 diff_lit = mat_amb * hemi_amb
                    + mat_diff * (col0 * (diff0 * lit_sh) + col1 * diff1);

    float3 final_rgb = albedo * (diff_lit * kD) + total_spec + cEmis;

    /* Live Debug Views (0=Final, 1=Normal, 2=Rough, 3=Metal, 4=Spec, 5=Hemi, 6=Shadow, 7=TSNormal) */
    [branch]
    if (g_p3_pbr2.w > 0.5)
    {
        float d = g_p3_pbr2.w;
        if (d < 1.5)      return N * 0.5 + 0.5;
        else if (d < 2.5) return float3(rough, rough, rough);
        else if (d < 3.5) return float3(metallic, metallic, metallic);
        else if (d < 4.5) return total_spec;
        else if (d < 5.5) return hemi_amb;
        else if (d < 6.5) return float3(lit_sh, lit_sh, lit_sh);
        else              return ts_nrm * 0.5 + 0.5;
    }
    return final_rgb;
}

/* ---- Unified SM3.0 VS->PS Input Struct (Characters / StageObj / Foliage) ---- */
struct P3_VS_OUT {
    float4 t0 : TEXCOORD0; /* (u, v, mat_type, spec_pow) */
    float4 t1 : TEXCOORD1; /* shadow_coord (mW2S * P_world) */
    float4 t2 : TEXCOORD2; /* mat_diff.rgba */
    float4 t3 : TEXCOORD3; /* (mat_amb.rgb, spec_enable) */
    float4 t4 : TEXCOORD4; /* (N_world.xyz, 0) */
    float4 t5 : TEXCOORD5; /* (P_rel.xyz = P_world - vEye, 0) */
    float4 t6 : TEXCOORD6; /* (fog_trans.xyz, cEmis.x) */
    float4 t7 : TEXCOORD7; /* (fog_inscat.xyz, cEmis.y) */
    float4 t8 : TEXCOORD8; /* (cSpec.rgb, cEmis.z) */
};

float compute_shadow_lit(int MAT_KIND, float4 t1, float4 sc_sm, float4 sdplane,
                         sampler2D sFar, float3 N, float3 V, float mat_type_rt)
{
    float raw_nl0 = dot(N, g_p3_l0_dir.xyz);
    bool  need_sh;
    if (MAT_KIND == 0)
    {
        need_sh = (raw_nl0 > -g_p3_flags.w - 0.01) || (dot(-g_p3_l0_dir.xyz, V) > 0.01 && g_p3_pbr1.w > 0.01);
    }
    else if (MAT_KIND == 2)
    {
        float wrap = (mat_type_rt > 1.5) ? g_p3_pbr2.x : 0.0;
        need_sh = (raw_nl0 > -wrap - 0.01);
    }
    else
    {
        need_sh = (raw_nl0 > -0.01);
    }
    float lit = 0.0;
    [branch]
    if (need_sh)
    {
        float sh = eval_dual_shadow_p3(t1, sc_sm, sFar, g_sNear);
        lit = 1.0 - sh * saturate(dot(sdplane, t1));
    }
    return lit;
}

/* ============================================================================
 * 1. ps_9FB4F212 - Characters / Weapons / Horses / Cloth (Shadowed)
 * ============================================================================ */
float4 g_9fb_sdplane : register(c0);
float4 g_9fb_scsm    : register(c2);
float4 g_9fb_vsamap  : register(c26);

float4 ps_p3_9fb4f212(P3_VS_OUT inp) : COLOR0
{
    float4 tex  = tex2D(g_s0, inp.t0.xy);
    float  amap = saturate(tex.w * g_9fb_vsamap.y + g_9fb_vsamap.z);
    float  smap = saturate(tex.w * g_9fb_vsamap.w + g_9fb_vsamap.x);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, g_p3_nrm0.y, 1.0, 1.0, ts_nrm, r_del);
    float  lit = compute_shadow_lit(0, inp.t1, g_9fb_scsm, g_9fb_sdplane, g_s1, N, V, 0.0);

    float3 col = eval_p3_pbr(0, tex.rgb, smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, lit, 0.0, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, inp.t2.w * amap);
}

/* ============================================================================
 * 2. ps_A15A2283 - Characters / Weapons / Horses / Cloth (Non-Shadowed)
 * ============================================================================ */
float4 ps_p3_a15a2283(P3_VS_OUT inp) : COLOR0
{
    float4 tex  = tex2D(g_s0, inp.t0.xy);
    float  amap = saturate(tex.w * g_9fb_vsamap.y + g_9fb_vsamap.z);
    float  smap = saturate(tex.w * g_9fb_vsamap.w + g_9fb_vsamap.x);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, g_p3_nrm0.y, 1.0, 1.0, ts_nrm, r_del);
    float3 col = eval_p3_pbr(0, tex.rgb, smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, 1.0, 0.0, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, inp.t2.w * amap);
}

/* ============================================================================
 * 3. ps_E6B834AB - Main Stage Objects / Buildings / Walls / Props (Shadowed)
 * ============================================================================ */
float4 g_e6b_nstagenum : register(c0);
float4 g_e6b_vsamap    : register(c1);
float4 g_e6b_scsm      : register(c2);
float4 g_e6b_sdplane   : register(c3);

float4 ps_p3_e6b834ab(P3_VS_OUT inp) : COLOR0
{
    float4 tex    = tex2D(g_s0, inp.t0.xy);
    float  smap   = saturate(tex.w * g_e6b_vsamap.w + g_e6b_vsamap.x);
    float  amap   = saturate(tex.w * g_e6b_vsamap.y + g_e6b_vsamap.z);
    float  no_tex = (0.5 - g_e6b_nstagenum.x >= 0.0) ? 1.0 : 0.0;

    float3 eff_alb  = lerp(tex.rgb, float3(1.0, 1.0, 1.0), no_tex);
    float  eff_amap = lerp(amap, 1.0, no_tex);
    float  eff_smap = lerp(smap, 1.0, no_tex);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, g_p3_nrm0.z, 0.70, 1.0 - no_tex, ts_nrm, r_del);
    float  lit = compute_shadow_lit(1, inp.t1, g_e6b_scsm, g_e6b_sdplane, g_s1, N, V, 1.0);

    float3 col = eval_p3_pbr(1, eff_alb, eff_smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, lit, 1.0, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, eff_amap * inp.t2.w);
}

/* ============================================================================
 * 4. ps_3CA86F66 - Main Stage Objects / Buildings (Non-Shadowed)
 * ============================================================================ */
float4 ps_p3_3ca86f66(P3_VS_OUT inp) : COLOR0
{
    float4 tex    = tex2D(g_s0, inp.t0.xy);
    float  smap   = saturate(tex.w * g_e6b_vsamap.w + g_e6b_vsamap.x);
    float  amap   = saturate(tex.w * g_e6b_vsamap.y + g_e6b_vsamap.z);
    float  no_tex = (0.5 - g_e6b_nstagenum.x >= 0.0) ? 1.0 : 0.0;

    float3 eff_alb  = lerp(tex.rgb, float3(1.0, 1.0, 1.0), no_tex);
    float  eff_amap = lerp(amap, 1.0, no_tex);
    float  eff_smap = lerp(smap, 1.0, no_tex);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, g_p3_nrm0.z, 0.70, 1.0 - no_tex, ts_nrm, r_del);
    float3 col = eval_p3_pbr(1, eff_alb, eff_smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, 1.0, 1.0, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, eff_amap * inp.t2.w);
}

/* ============================================================================
 * 5. ps_D796AC6C - Stage Billboards / Foliage / Scrolling-UV (Shadowed)
 * ============================================================================ */
float4 g_d79_vsamap  : register(c0);
float4 g_d79_scsm    : register(c1);
float4 g_d79_sdplane : register(c2);

float4 ps_p3_d796ac6c(P3_VS_OUT inp) : COLOR0
{
    float4 tex  = tex2D(g_s0, inp.t0.xy);
    float  amap = saturate(tex.w * g_d79_vsamap.y + g_d79_vsamap.z);
    float  smap = saturate(tex.w * g_d79_vsamap.w + g_d79_vsamap.x);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float  is_fol  = (inp.t0.z > 1.5) ? 1.0 : 0.0;
    float  nrm_str = lerp(g_p3_nrm0.z, g_p3_nrm1.w, is_fol);
    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, nrm_str, 0.85, 1.0, ts_nrm, r_del);
    float  lit = compute_shadow_lit(2, inp.t1, g_d79_scsm, g_d79_sdplane, g_s1, N, V, inp.t0.z);

    float3 col = eval_p3_pbr(2, tex.rgb, smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, lit, inp.t0.z, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, inp.t2.w * amap);
}

/* ============================================================================
 * 6. ps_DB47685D - Stage Billboards / Foliage / Scrolling-UV (Non-Shadowed)
 * ============================================================================ */
float4 ps_p3_db47685d(P3_VS_OUT inp) : COLOR0
{
    float4 tex  = tex2D(g_s0, inp.t0.xy);
    float  amap = saturate(tex.w * g_d79_vsamap.y + g_d79_vsamap.z);
    float  smap = saturate(tex.w * g_d79_vsamap.w + g_d79_vsamap.x);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float  is_fol  = (inp.t0.z > 1.5) ? 1.0 : 0.0;
    float  nrm_str = lerp(g_p3_nrm0.z, g_p3_nrm1.w, is_fol);
    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, nrm_str, 0.85, 1.0, ts_nrm, r_del);
    float3 col = eval_p3_pbr(2, tex.rgb, smap, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N_geom, V, 1.0, inp.t0.z, ts_nrm, r_del);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, inp.t2.w * amap);
}

/* ============================================================================
 * 7. ps_D672DDB7 - Untextured Lit Stage Objects (Shadowed)
 * ============================================================================ */
float4 g_d67_scsm    : register(c0);
float4 g_d67_sdplane : register(c1);

float4 ps_p3_d672ddb7(P3_VS_OUT inp) : COLOR0
{
    float3 N   = normalize(inp.t4.xyz);
    float3 V   = normalize(-inp.t5.xyz);
    float  lit = compute_shadow_lit(1, inp.t1, g_d67_scsm, g_d67_sdplane, g_s0, N, V, 1.0);

    float3 col = eval_p3_pbr(1, float3(1.0, 1.0, 1.0), 1.0, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t0.w, inp.t3.w, float3(inp.t6.w, inp.t7.w, inp.t8.w),
                             N, N, V, lit, 1.0, float3(0.0, 0.0, 1.0), 0.0);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, inp.t2.w);
}

/* ============================================================================
 * Terrain VS->PS Input Struct
 * ============================================================================ */
struct P3_TERR_OUT {
    float4 t0 : TEXCOORD0;
    float4 t1 : TEXCOORD1;
    float4 t2 : TEXCOORD2;
    float4 t3 : TEXCOORD3;
    float4 t4 : TEXCOORD4;
    float4 t5 : TEXCOORD5;
    float4 t6 : TEXCOORD6;
    float4 t7 : TEXCOORD7;
    float4 t8 : TEXCOORD8;
};

/* ============================================================================
 * 8. ps_66E09012 - Main 3-Layer Detail Terrain (LND Detail Additive Pass)
 *    All 3 layers share planar scaled v2.xy UV orientation -> single TBN
 * ============================================================================ */
float4 ps_p3_66e09012(P3_TERR_OUT inp) : COLOR0
{
    float4 st0 = tex2D(g_s0, inp.t0.xy);
    float4 st1 = tex2D(g_s1, inp.t0.wz);
    float4 st2 = tex2D(g_s2, inp.t1.xy);
    float4 wm  = tex2D(g_s3, inp.t1.wz);

    float3 w   = wm.rgb * wm.w;
    float4 alb = st0 * w.x + st1 * w.y + st2 * w.z;

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 N      = N_geom;
    float3 ts_nrm = float3(0.0, 0.0, 1.0);
    float  r_del  = 0.0;
    [branch]
    if (g_p3_nrm0.x > 0.5 && g_p3_nrm0.w > 0.001)
    {
        float2 n0  = decode_nrm_ati2(g_sNrm0, inp.t0.xy);
        float2 n1  = decode_nrm_ati2(g_sNrm1, inp.t0.wz);
        float2 n2  = decode_nrm_ati2(g_sNrm2, inp.t1.xy);
        float2 nxy = n0 * w.x + n1 * w.y + n2 * w.z;
        float  fade = saturate(1.65 - dist * (g_p3_nrm1.y * 0.45 * 1.65));
        N = apply_cotangent_frame(N_geom, inp.t5.xyz, inp.t0.xy, nxy, g_p3_nrm0.w * fade, ts_nrm, r_del);
    }

    float3 col = eval_p3_pbr(3, alb.rgb, alb.w, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t3.w, inp.t8.w, float3(0.0, 0.0, 0.0),
                             N, N_geom, V, 1.0, 3.0, ts_nrm, r_del);

    float blend = saturate(inp.t2.w);
    if (g_p3_pbr2.w < 0.5)
        col = col * inp.t6.xyz * blend;
    else
        col = col * blend;
    return float4(col, 1.0);
}

/* ============================================================================
 * 9. ps_E2054D98 - Main Low-Detail Terrain Base Pass (LND Base)
 * ============================================================================ */
float4 ps_p3_e2054d98(P3_TERR_OUT inp) : COLOR0
{
    float4 alb = tex2D(g_s0, inp.t0.xy);

    float3 N_geom = normalize(inp.t4.xyz);
    float  d2     = dot(inp.t5.xyz, inp.t5.xyz);
    float  inv_d  = rsqrt(max(d2, 1e-8));
    float  dist   = d2 * inv_d;
    float3 V      = -inp.t5.xyz * inv_d;

    float3 ts_nrm;
    float  r_del;
    float3 N   = perturb_single_layer(N_geom, inp.t5.xyz, dist, inp.t0.xy, g_p3_nrm0.w * 0.65, 0.45, 1.0, ts_nrm, r_del);
    float3 col = eval_p3_pbr(3, alb.rgb, alb.w, inp.t2.rgb, inp.t3.rgb,
                             inp.t8.rgb, inp.t3.w, inp.t8.w, float3(0.0, 0.0, 0.0),
                             N, N_geom, V, 1.0, 3.0, ts_nrm, r_del);

    float w_base = saturate(1.0 - inp.t2.w);
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col * w_base, inp.t6.xyz);
    else
        col = col * w_base;
    return float4(col, inp.t6.w);
}

/* ============================================================================
 * 10. ps_1DC21CBC - Far 2-Layer Mountain Terrain (LNDF, 1 dir light + Hemi)
 * ============================================================================ */
float4 ps_p3_1dc21cbc(P3_TERR_OUT inp) : COLOR0
{
    float4 st0 = tex2D(g_s0, inp.t0.xy);
    float4 st1 = tex2D(g_s1, inp.t0.wz);
    float4 wm  = tex2D(g_s2, inp.t1.xy);

    float3 alb = lerp(st0.rgb * wm.x, st1.rgb, wm.y);

    float3 N_geom = normalize(inp.t4.xyz);
    float3 N      = N_geom;
    float3 ts_nrm = float3(0.0, 0.0, 1.0);
    float  r_del  = 0.0;
    [branch]
    if (g_p3_nrm0.x > 0.5 && g_p3_nrm0.w > 0.001)
    {
        float2 n0  = decode_nrm_ati2(g_sNrm0, inp.t0.xy);
        float2 n1  = decode_nrm_ati2(g_sNrm1, inp.t0.wz);
        float2 nxy = lerp(n0 * wm.x, n1, wm.y);
        N = apply_cotangent_frame(N_geom, inp.t5.xyz, inp.t0.xy, nxy, g_p3_nrm0.w * 0.70, ts_nrm, r_del);
    }

    float  raw_nl0  = dot(N, g_p3_l0_dir.xyz);
    float3 dN_tan   = N - N_geom * ts_nrm.z;
    float  d_sky    = dot(dN_tan, g_p3_nrm2.xyz);
    float  d_cross  = dN_tan.z * g_p3_nrm2.x - dN_tan.x * g_p3_nrm2.z;
    float  nl0_g    = saturate(dot(N_geom, g_p3_l0_dir.xyz));
    float  f_mod    = clamp(1.0 + d_sky * (1.25 * g_p3_nrm2.w * (nl0_g * nl0_g)), 0.55, 1.45);
    float  nl0      = saturate(raw_nl0) * f_mod * (1.0 - (1.0 - ts_nrm.z) * (g_p3_l0_col.w * 1.15));
    float  nl1      = saturate(dot(N, g_p3_l1_dir.xyz));
    float3 hemi_amb = eval_hemi_ambient(N, d_sky, d_cross, ts_nrm.z, saturate(raw_nl0 * 3.0));
    float3 diff_lit = inp.t3.rgb * hemi_amb
                    + inp.t2.rgb * (g_p3_l0_col.rgb * nl0 + g_p3_l1_col.rgb * nl1);
    float3 col      = alb * diff_lit;

    float  rem = (1.0 - wm.y) * (1.0 - wm.x);
    float3 ftr = lerp(inp.t6.xyz, float3(1.0, 1.0, 1.0), rem);

    [branch]
    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, ftr);
    else
    {
        float dbg = g_p3_pbr2.w;
        if (dbg < 1.5)      col = N * 0.5 + 0.5;
        else if (dbg < 2.5) col = float3(0.92, 0.92, 0.92);
        else if (dbg < 3.5) col = float3(0.0, 0.0, 0.0);
        else if (dbg < 4.5) col = float3(0.0, 0.0, 0.0);
        else if (dbg < 5.5) col = hemi_amb;
        else if (dbg < 6.5) col = float3(1.0, 1.0, 1.0);
        else                col = ts_nrm * 0.5 + 0.5;
    }
    return float4(col, saturate(rem));
}

/* ============================================================================
 * 11. ps_420DE9BD - Water Reflection / Simple Terrain (LND Simple)
 * ============================================================================ */
float4 ps_p3_420de9bd(P3_TERR_OUT inp) : COLOR0
{
    float4 alb = tex2D(g_s0, inp.t0.xy);

    float3 N        = normalize(inp.t4.xyz);
    float  nl0      = saturate(dot(N, g_p3_l0_dir.xyz));
    float  nl1      = saturate(dot(N, g_p3_l1_dir.xyz));
    float3 hemi_amb = eval_hemi_ambient(N, 0.0, 0.0, 1.0, 1.0);
    float3 diff_lit = inp.t3.rgb * hemi_amb
                    + inp.t2.rgb * (g_p3_l0_col.rgb * nl0 + g_p3_l1_col.rgb * nl1);
    float3 col      = alb.rgb * diff_lit;

    if (g_p3_pbr2.w < 0.5)
        col = lerp(inp.t7.xyz, col, inp.t6.xyz);
    return float4(col, alb.w * inp.t6.w);
}
