/* ============================================================================
 * p3_water.hlsl - Physical Water Pipeline (Water_3_0 & WaterNS_3_0)
 *
 * Strictly engineered under the D3D9 ps_3_0 512-slot cap (prod + dedicated
 * debug PS) with CPU-precomputed view invariants:
 *   1. True View-Angle-Independent Vertical Depth (D_vert) & Optical Path Length
 *      from hazard-free R32F linear opaque depth (s12).
 *   2. Leak-Free Underwater Refraction (s11 = T_opaque_water) with strict
 *      foreground depth rejection.
 *   3. Stage-Adaptive Physical Beer-Lambert Depth Absorption + Subsurface Wave
 *      Scattering + Sunlit Shallow-Water Caustics (honors per-stage wtCol0..2).
 *   4. Hybrid Reflections: In-Shader View-Space Quadratic + Secant-Refined Water
 *      SSR (half-res s13 coarse + full-res s12 secant refine + world-Y underwater
 *      rejection) with 1024x1024 planar sky fallback (sRefl).
 *   5. Corrected Physical Schlick Fresnel + Dual-Lobe GGX Sun Glint Specular +
 *      Dual-Cascade Near 4-tap Poisson PCF / Far Cascade shadow sampling.
 *   6. Multi-Octave Animated Wave Normals + Organic Shoreline & Obstacle Contact
 *      Foam + Soft Shore Feathering.
 *
 * PS Constant Register Map (ZERO overlap with game c0..c16, Cascade c19..c22,
 * Soft-Shadow c28..c30, PBR c32..c44):
 *   c48..c63 : Dedicated physical water constants (uploaded once per view)
 *   s11..s13 : sOpaque (LINEAR/CLAMP), sDepthFull (POINT/CLAMP), sDepthHalf (POINT/CLAMP)
 * ============================================================================ */

/* ============================================================================
 * 1. Helper Fullscreen Triangle VS & Depth Linearization PS (opaque split)
 * ============================================================================ */
float4 g_fs_rect0 : register(c0); /* (1/dst_w, 1/dst_h, uv_sx, uv_sy) */
float4 g_fs_rect1 : register(c1); /* (uv_bx, uv_by, 0, 0) */

struct FS_VS_IN {
    float2 pos : POSITION0;
    float2 uv  : TEXCOORD0;
};

struct FS_VS_OUT {
    float4 pos : POSITION0;
    float2 uv  : TEXCOORD0;
};

FS_VS_OUT vs_p3_water_fs(FS_VS_IN i)
{
    FS_VS_OUT o;
    o.pos = float4(i.pos.x - g_fs_rect0.x, i.pos.y + g_fs_rect0.y, 0.0, 1.0);
    o.uv  = i.uv * g_fs_rect0.zw + g_fs_rect1.xy;
    return o;
}

sampler2D g_fs_s0 : register(s0);
float4 g_fs_c0    : register(c0);

float4 ps_p3_water_depth_lin(float2 uv : TEXCOORD0) : COLOR0
{
    float raw_z = tex2D(g_fs_s0, uv).r;
    float lin_z = clamp(g_fs_c0.x / max(g_fs_c0.y - raw_z, 1e-6), g_fs_c0.z, g_fs_c0.w);
    return float4(lin_z, lin_z, lin_z, 1.0);
}

float4 ps_p3_water_depth_half(float2 uv : TEXCOORD0) : COLOR0
{
    float2 hs = 0.5 * g_fs_c0.xy;
    float d0 = tex2D(g_fs_s0, uv + float2(-hs.x, -hs.y)).r;
    float d1 = tex2D(g_fs_s0, uv + float2( hs.x, -hs.y)).r;
    float d2 = tex2D(g_fs_s0, uv + float2(-hs.x,  hs.y)).r;
    float d3 = tex2D(g_fs_s0, uv + float2( hs.x,  hs.y)).r;
    float d  = min(min(d0, d1), min(d2, d3));
    return float4(d, d, d, 1.0);
}

/* ============================================================================
 * 2. Dedicated Physical Water Constants (c48..c63) & Samplers (s11..s13)
 * ============================================================================ */
float4 g_w_vp        : register(c48); /* (vp_x, vp_y, 1/vp_w, 1/vp_h) */
float4 g_w_opq_uv    : register(c49); /* (opq_sx, opq_sy, opq_bx, opq_by) */
float4 g_w_proj_info : register(c50); /* (2/p00, -2/p11, (-1+p20)/p00, (1+p21)/p11) */
float4 g_w_inv_proj  : register(c51); /* (0.5*p00, -0.5*p11, 0.5-0.5*p20, 0.5+0.5*p21) */
float4 g_w_view_r    : register(c52); /* (V[0], V[4], V[8],  z_near) */
float4 g_w_view_u    : register(c53); /* (V[1], V[5], V[9],  sky_cut = z_far*0.90) */
float4 g_w_view_f    : register(c54); /* (V[2], V[6], V[10], temporal_phase) */
float4 g_w_env0      : register(c55); /* (amb_deep_r, amb_deep_g, amb_deep_b, anim_time) */
float4 g_w_opt0      : register(c56); /* (refract_str, clarity_absorb, inv_shore_feather, normal_scale) */
float4 g_w_opt1      : register(c57); /* (fresnel_f0, refl_boost, wave_detail_str, inv_ssr_fade_span) */
float4 g_w_opt2      : register(c58); /* (foam_str, inv_foam_w, caustics_str, sss_str) */
float4 g_w_opt3      : register(c59); /* (ssr_str, ssr_max_dist, ssr_thickness, ssr_normal_damp) */
float4 g_w_opt4      : register(c60); /* (ggx_spec_scale, ggx_a1_sq, inv_spec_clamp, ssr_fade_end) */
float4 g_w_flags     : register(c61); /* (cascade_ready, soft_shadow_live, debug_view, opq_valid) */
float4 g_w_absorb    : register(c62); /* (-1.442695 * absorb_rgb, ssr_steps) */
float4 g_w_foam_col  : register(c63); /* (foam_lit_r, foam_lit_g, foam_lit_b, ggx_a2_sq) */

/* Dual-Cascade + Soft-Shadow shared registers (Water_3_0 only) */
float4 g_t_col0      : register(c19);
float4 g_t_col1      : register(c20);
float4 g_t_col2      : register(c21);
float4 g_t_col3      : register(c22);
float4 g_sh_filt     : register(c28);
float4 g_sh_near     : register(c30);

sampler2D g_sNearShadow : register(s7);
sampler2D g_sOpaque     : register(s11);
sampler2D g_sDepthFull  : register(s12);
sampler2D g_sDepthHalf  : register(s13);

/* Stock Water_3_0 / WaterNS_3_0 shared low registers (c0..c7) */
float4 g_wtW2E[3]    : register(c0);
float4 g_litDir[2]   : register(c3);
float4 g_litCol[2]   : register(c5);
float4 g_cSpec       : register(c7);

/* Shadowed Water_3_0 (53A40F31) */
float4 g_sh_scSM     : register(c8);
float4 g_sh_sdplane  : register(c9);
float4 g_sh_wtCol0   : register(c10);
float4 g_sh_wtCol1   : register(c11);
float4 g_sh_wtCol2   : register(c12);
float4 g_sh_wtFad    : register(c13);
float4 g_sh_wtAmp    : register(c16);

sampler2D g_sh_sShadow : register(s0);
sampler2D g_sh_sRefl   : register(s1);
sampler2D g_sh_sBump0  : register(s3);
sampler2D g_sh_sBump1  : register(s4);

/* Non-Shadowed WaterNS_3_0 (EBAA02EE) */
float4 g_ns_wtCol0   : register(c8);
float4 g_ns_wtCol1   : register(c9);
float4 g_ns_wtCol2   : register(c10);
float4 g_ns_wtFad    : register(c11);
float4 g_ns_wtAmp    : register(c14);

sampler2D g_ns_sRefl   : register(s0);
sampler2D g_ns_sBump0  : register(s2);
sampler2D g_ns_sBump1  : register(s3);

static const float3 kUnpack24 = float3(0.99609375, 0.00389099121, 1.52587891e-005);

static const float2 kDisk4[4] = {
    float2(-0.3720,  0.7180),
    float2( 0.7610,  0.3410),
    float2( 0.2890, -0.7820),
    float2(-0.7420, -0.3120)
};

/* ============================================================================
 * 3. Ultra-Compact Shadow & Secant-Refined Water SSR Helpers
 * ============================================================================ */
float3 water_uv_to_view(float2 uv, float d)
{
    return float3((uv * g_w_proj_info.xy + g_w_proj_info.zw) * d, -d);
}

float2 water_view_to_uv(float3 pv)
{
    return (pv.xy / max(-pv.z, 1.0)) * g_w_inv_proj.xy + g_w_inv_proj.zw;
}

/* Compact Dual-Cascade Water Shadow: 4-tap Poisson Near + Fast Far */
float eval_water_shadow(float4 t_far, float4 sc_sm, float4 sdplane, sampler2D sFar)
{
    float plane  = saturate(dot(sdplane, t_far));
    float sh_vis = 1.0;
    [branch]
    if (plane > 0.001) {
        float4 n4 = float4(dot(t_far, g_t_col0), dot(t_far, g_t_col1),
                           dot(t_far, g_t_col2), dot(t_far, g_t_col3));
        float3 nuv = n4.xyz / max(n4.w, 1e-5);
        float3 de  = abs(nuv - 0.5);

        float sh_occ = 0.0;
        [branch]
        if (g_w_flags.x > 0.5 && max(max(de.x, de.y), de.z) < 0.475) {
            float r_n = (g_w_flags.y > 0.5) ? (g_sh_filt.x * 0.65) : (g_sh_near.x * 1.5);
            float z_c = saturate(nuv.z) - g_sh_near.z * 0.5;
            [loop]
            for (int i = 0; i < 4; ++i) {
                float d = dot(tex2Dlod(g_sNearShadow, float4(nuv.xy + kDisk4[i] * r_n, 0, 0)).rgb, kUnpack24);
                sh_occ += (d < z_c) ? 0.25 : 0.0;
            }
        } else {
            float3 fuv = t_far.xyz / max(t_far.w, 1e-5);
            float  d0  = dot(tex2Dlod(sFar, float4(fuv.xy, 0, 0)).rgb, kUnpack24);
            sh_occ = (d0 < saturate(fuv.z) - 0.00012) ? 1.0 : 0.0;
        }
        sh_vis = 1.0 - sh_occ * plane;
    }
    return sh_vis;
}

/* Ultra-Compact View-Space Quadratic + 1-Tap Secant Water SSR */
float4 trace_water_ssr(float2 uv_vp, float water_z, float3 N_world, float3 V_world, float2 pix)
{
    float  ssr_str  = g_w_opt3.x;
    float  fade_end = g_w_opt4.w;
    float4 out_ssr  = float4(0.0, 0.0, 0.0, 0.0);

    [branch]
    if (ssr_str > 0.001 && water_z < fade_end && g_w_flags.w > 0.5) {
        float3 N_ssr = normalize(float3(N_world.x * g_w_opt3.w, 1.0, N_world.z * g_w_opt3.w));
        float3 R_w   = reflect(-V_world, N_ssr);
        R_w.y        = max(R_w.y, 0.015);

        float3 R_v = float3(dot(R_w, g_w_view_r.xyz),
                            dot(R_w, g_w_view_u.xyz),
                            dot(R_w, g_w_view_f.xyz));
        float cam_fade = saturate((0.72 - R_v.z) * 2.5);

        float3 P_v       = water_uv_to_view(uv_vp, water_z);
        float  z_near    = g_w_view_r.w;
        float  sky_cut   = g_w_view_u.w;
        float  t_clip    = max(-z_near - P_v.z, 0.0) / max(R_v.z, 1e-4);
        float  max_d     = min(g_w_opt3.y, t_clip);
        float  steps_f   = g_w_absorb.w;
        float  inv_steps = 1.0 / steps_f;
        float  jitter    = frac(52.9829189 * frac(dot(pix + g_w_view_f.w * 5.588238, float2(0.06711056, 0.00583715))));
        float  start_b   = max(water_z * 0.006, 10.0);
        float  base_th   = g_w_opt3.z;

        float t_prev  = 0.0;
        float dz_prev = -10.0;
        float t_hit   = -1.0;
        float dz_hit  = 0.0;
        float hit_th  = base_th;

        static const int kMaxSteps = 20;
        [loop]
        for (int i = 0; i < kMaxSteps; ++i) {
            if ((float)i >= steps_f || cam_fade <= 0.001)
                break;
            float  u     = ((float)i + jitter) * inv_steps;
            float  t_cur = start_b + max_d * (u * u);
            float3 Q     = P_v + R_v * t_cur;
            float  qz    = -Q.z;
            float2 q_uv  = water_view_to_uv(Q);
            if (qz <= z_near || any(abs(q_uv - 0.5) >= 0.498))
                break;

            float sz      = tex2Dlod(g_sDepthHalf, float4(q_uv, 0, 0)).r;
            float step_th = max(base_th, (t_cur - t_prev) * 1.50 + qz * 0.015);
            float dz      = qz - sz;
            if (dz > 0.0 && dz < step_th && sz < sky_cut) {
                t_hit  = t_cur;
                dz_hit = dz;
                hit_th = step_th;
                break;
            }
            t_prev  = t_cur;
            dz_prev = min(dz, -1.0);
        }

        [branch]
        if (t_hit > 0.0) {
            float  sec_a  = clamp(-dz_prev / max(dz_hit - dz_prev, 1.0), 0.55, 1.0);
            float3 Qr     = P_v + R_v * lerp(t_prev, t_hit, sec_a);
            float  qrz    = max(-Qr.z, 1.0);
            float2 hit_uv = clamp(water_view_to_uv(Qr), float2(0.001, 0.001), float2(0.999, 0.999));
            float  fin_sz = tex2Dlod(g_sDepthFull, float4(hit_uv, 0, 0)).r;
            float  fin_dz = qrz - fin_sz;

            /* Exact world-Y underwater rejection via ray scaling Qr*(fin_sz/qrz) */
            float  hit_dy = dot(Qr * (fin_sz / qrz) - P_v, float3(g_w_view_r.y, g_w_view_u.y, g_w_view_f.y));

            float valid   = (fin_sz < sky_cut && fin_dz > -hit_th * 0.45 &&
                             fin_dz < hit_th * 1.30 && hit_dy > -6.0) ? 1.0 : 0.0;

            float2 edge_d = min(hit_uv, 1.0 - hit_uv);
            float  conf   = valid
                          * saturate(min(edge_d.x * 9.0, edge_d.y * 6.0))
                          * saturate((fade_end - water_z) * g_w_opt1.w)
                          * cam_fade
                          * saturate((hit_dy + 6.0) * 0.06)
                          * saturate(ssr_str);

            out_ssr = float4(tex2Dlod(g_sOpaque, float4(hit_uv * g_w_opq_uv.xy + g_w_opq_uv.zw, 0, 0)).rgb, conf);
        }
    }
    return out_ssr;
}

/* ============================================================================
 * 4. Unified Physical Water Core (Prod < 470 Slots, Separate _dbg PS)
 * ============================================================================ */
float4 eval_p3_water_core(
    float4 v_col,
    float3 v_to_eye,
    float4 v_bump_uv,
    float3 v_refl_proj,
    float3 v_tangent,
    float3 v_fog_att,
    float3 v_fog_add,
    float4 v_clip_pos,
    float2 v_pix,
    float  sh_vis,
    float4 wtCol0,
    float4 wtCol1,
    float4 wtCol2,
    float4 wtFad,
    float  wtAmp,
    sampler2D sRefl,
    sampler2D sBump0,
    sampler2D sBump1,
    uniform bool bDebugShader
)
{
    /* ---- 1. Multi-Scale Perturbed Water Normal (stock TBN + 3rd capillary octave) ---- */
    float3 b0 = tex2D(sBump0, v_bump_uv.xy).xzy;
    float3 b1 = tex2D(sBump1, v_bump_uv.zw).xzy;

    float  eye_dist = max(length(v_to_eye), 1.0);
    float3 V_world  = v_to_eye / eye_dist;
    float  water_z  = max(v_clip_pos.w, g_w_view_r.w);

    float  det_str = g_w_opt1.z * saturate((6500.0 - eye_dist) * (1.0 / 4500.0));
    float3 b_sum   = (b0 + b1) - 1.0;
    [branch]
    if (det_str > 0.005) {
        float2 uv_det = v_bump_uv.xy * 2.65 - v_bump_uv.zw * 0.72;
        float  lod_d  = saturate(eye_dist * 0.00045) * 3.0;
        b_sum.xz     += (tex2Dlod(sBump0, float4(uv_det, 0, lod_d)).xy * 2.0 - 1.0) * det_str;
    }

    b_sum.xz *= g_w_opt0.w;
    float3 n_ts    = normalize(b_sum);
    float3 N_world = normalize(n_ts.x * float3(v_tangent.z, 0.0, -v_tangent.x)
                             + float3(0.0, n_ts.y, 0.0)
                             + n_ts.z * v_tangent);

    float  NdotV   = saturate(dot(V_world, N_world));
    float3 R_world = reflect(-V_world, N_world);

    /* ---- 2. Exact Viewport UV & True Physical Water Depth (D_vert) ---- */
    float2 uv_vp    = (v_pix - g_w_vp.xy + 0.5) * g_w_vp.zw;
    float2 uv_vp_cl = clamp(uv_vp, float2(0.0005, 0.0005), float2(0.9995, 0.9995));

    float opq_valid = g_w_flags.w;
    float sky_cut   = g_w_view_u.w;
    float bed_z     = (opq_valid > 0.5) ? tex2Dlod(g_sDepthFull, float4(uv_vp_cl, 0, 0)).r : (water_z + 600.0);
    float eye_h_eff = max(abs(v_to_eye.y), 0.14 * eye_dist);
    float D_vert    = eye_h_eff * (max(bed_z - water_z, 0.0) / water_z);

    /* ---- 3. Stage-Adaptive Water Body + Leak-Free Refraction + Beer-Lambert + Caustics ---- */
    float3 L0 = -g_litDir[0].xyz; /* already unit length in ViewColorState */
    float3 L1 = -g_litDir[1].xyz;

    float  inv_den       = 1.0 / max(NdotV * wtFad.w + 1.0, 0.25);
    float3 stage_shallow = max(inv_den * wtCol0.rgb + wtCol1.rgb, 0.0);
    float3 deep_col      = max(inv_den * wtCol0.rgb + wtCol2.rgb, 0.0) * 1.25 + stage_shallow * 0.55 + g_w_env0.rgb;

    float3 refr_bg        = deep_col;
    float3 underwater_col = deep_col;

    [branch]
    if (opq_valid > 0.5) {
        float3 n_pert   = float3(N_world.x, 0.0, N_world.z);
        float  att      = saturate(D_vert * (1.0 / 90.0)) / max(water_z * 0.0012, 0.45);
        float2 refr_off = clamp(float2(dot(n_pert, g_w_view_r.xyz), -dot(n_pert, g_w_view_u.xyz))
                                * (g_w_opt0.x * att), -0.045, 0.045);

        float2 uv_refr    = clamp(uv_vp + refr_off, float2(0.0005, 0.0005), float2(0.9995, 0.9995));
        float  refr_bed_z = tex2Dlod(g_sDepthFull, float4(uv_refr, 0, 0)).r;

        /* Strict foreground depth-reject: never refract objects above the water surface */
        float use_refr = (refr_bed_z > water_z + 1.5) ? 1.0 : 0.0;
        uv_refr    = lerp(uv_vp_cl, uv_refr, use_refr);
        refr_bed_z = lerp(bed_z, refr_bed_z, use_refr);

        refr_bg = tex2Dlod(g_sOpaque, float4(uv_refr * g_w_opq_uv.xy + g_w_opq_uv.zw, 0, 0)).rgb;
        float refr_r = max(refr_bed_z - water_z, 0.0) / water_z;
        float D_refr = eye_h_eff * refr_r;
        float L_refr = eye_dist  * refr_r;

        /* Zero-extra-tap sunlit shallow-water caustics derived from counter-scrolling b0/b1 */
        float ct     = saturate(1.0 - abs(b0.x - b1.z) * 4.2);
        float c_env  = saturate((D_refr - 4.0) * (1.0 / 24.0)) * saturate(1.0 - D_refr * (1.0 / 340.0))
                     * saturate((5500.0 - eye_dist) * (1.0 / 3500.0)) * ((refr_bed_z < sky_cut) ? 1.0 : 0.0);
        refr_bg     += refr_bg * ((ct * ct * ct) * c_env * g_w_opt2.z * sh_vis) * g_litCol[0].rgb;

        float3 transmit = (refr_bed_z < sky_cut) ? exp2(L_refr * g_w_absorb.xyz) : float3(0.0, 0.0, 0.0);
        underwater_col  = lerp(deep_col, refr_bg, transmit);
    }

    /* Subtle backlit turquoise wave subsurface scattering */
    float bs_t = saturate(dot(V_world, -L0 + N_world * 0.45));
    float bs4  = (bs_t * bs_t) * (bs_t * bs_t);
    underwater_col += (stage_shallow + float3(0.06, 0.21, 0.19)) * g_litCol[0].rgb
                    * (bs4 * saturate((1.0 - N_world.y) * 5.0 + 0.25) * g_w_opt2.w * (0.35 + 0.65 * sh_vis));

    /* ---- 4. Hybrid Reflections: 1024^2 Planar (sRefl) + In-Shader Water SSR ---- */
    float3 r_e = float3(dot(R_world, g_wtW2E[0].xyz),
                        dot(R_world, g_wtW2E[1].xyz),
                        dot(R_world, g_wtW2E[2].xyz));
    float3 refl_p      = v_refl_proj + (wtAmp * v_refl_proj.z) * r_e;
    float3 planar_refl = tex2D(sRefl, refl_p.xy / max(refl_p.z, 1e-4)).rgb;

    float4 ssr_res  = trace_water_ssr(uv_vp_cl, water_z, N_world, V_world, v_pix);
    float3 refl_col = lerp(planar_refl, ssr_res.rgb, ssr_res.a) * g_w_opt1.y;

    /* ---- 5. Physical Schlick Fresnel (fixes stock unsquared F0=0.1416 -> ~0.028) ---- */
    float  omv       = 1.0 - NdotV;
    float  omv2      = omv * omv;
    float  fres      = saturate(g_w_opt1.x + (1.0 - g_w_opt1.x) * (omv2 * omv2 * omv));
    float  fres_eff  = fres * lerp(0.35, 1.0, saturate(D_vert * (1.0 / 28.0)));
    float3 water_rgb = lerp(underwater_col, refl_col, fres_eff);

    /* ---- 6. Dual-Lobe GGX Sun Glint + Fill Sheen (1/PI folded into g_w_opt4.x on CPU) ---- */
    float  NdotL0 = saturate(dot(N_world, L0));
    float  Nh0    = saturate(dot(N_world, normalize(V_world + L0)));
    float  nh2    = Nh0 * Nh0;
    float  a12    = g_w_opt4.y;
    float  a22    = g_w_foam_col.w;
    float  d1     = nh2 * (a12 - 1.0) + 1.0;
    float  d2     = nh2 * (a22 - 1.0) + 1.0;
    float  vis0   = 0.25 / ((NdotV * 0.875 + 0.125) * (NdotL0 * 0.875 + 0.125) + 1e-4);
    float  sp0    = (a12 / (d1 * d1 + 1e-6) * 0.28 + a22 / (d2 * d2 + 1e-6) * 0.42) * vis0 * NdotL0 * sh_vis;

    float  r1     = saturate(dot(R_world, L1));
    float  r1_2   = r1 * r1;
    float  sp1    = (r1_2 * r1_2) * (r1_2 * r1_2) * 0.35; /* ^8 sheen along R_world */
    float3 spec   = (g_litCol[0].rgb * sp0 + g_litCol[1].rgb * sp1) * g_cSpec.rgb * g_w_opt4.x;
    water_rgb    += (spec / (1.0 + max(spec.r, max(spec.g, spec.b)) * g_w_opt4.z)) * saturate(v_col.x * 2.0);

    /* ---- 7. Organic Animated Shoreline & Obstacle Contact Foam (compact, 0 trig) ---- */
    float inv_fw   = g_w_opt2.y;
    float dn_pos   = saturate(1.0 - D_vert * inv_fw);
    float noise_f  = saturate((b0.x + b1.z) * 0.55 + (b0.z * b1.x) * 0.55);
    float contact  = saturate((dn_pos + (noise_f - 0.45) * 0.55 - 0.28) * 2.0) * saturate(dn_pos * 2.2);

    float ph       = D_vert * (inv_fw * 1.38) - g_w_env0.w * 0.34 + noise_f * 0.72;
    float tri      = 1.0 - abs(frac(ph) * 2.0 - 1.0);
    float lap_band = saturate((tri - 0.76) * 4.5) * saturate(1.0 - D_vert * (inv_fw * 0.54))
                   * saturate(D_vert * (inv_fw * 4.5));

    float foam_mask = saturate((contact + lap_band * 0.65) * g_w_opt2.x * opq_valid
                    * saturate(D_vert * 0.20)
                    * saturate((9000.0 - eye_dist) * (1.0 / 5000.0)) * saturate(v_col.x * 7.0));
    water_rgb = lerp(water_rgb, g_w_foam_col.rgb * (0.72 + 0.28 * sh_vis), foam_mask);

    /* ---- 8. Soft Shoreline Alpha Feathering (Hardware SRCALPHA / INVSRCALPHA) ---- */
    float s_lin       = (opq_valid > 0.5) ? saturate(D_vert * g_w_opt0.z) : saturate(v_col.x * 4.0);
    float shore_alpha = (s_lin * s_lin * (3.0 - 2.0 * s_lin)) * saturate(v_col.x * 7.5);
    shore_alpha       = max(shore_alpha, foam_mask * 0.85 * saturate(v_col.x * 12.0));

    /* ---- 9. Optional Debug Output (Compiled ONLY into dedicated _dbg shaders) ---- */
    if (bDebugShader) {
        float dbg = g_w_flags.z;
        float dn  = saturate(D_vert * (1.0 / 500.0));
        float3 dcol = float3(sh_vis, sh_vis, sh_vis);
        if (dbg < 1.5)      dcol = float3(saturate(1.0 - dn * 2.5), saturate(1.0 - abs(dn - 0.35) * 2.5), saturate(dn * 1.4));
        else if (dbg < 2.5) dcol = refr_bg;
        else if (dbg < 3.5) dcol = lerp(float3(0.15, 0.0, 0.2), ssr_res.rgb, ssr_res.a);
        else if (dbg < 4.5) dcol = planar_refl;
        else if (dbg < 5.5) dcol = float3(fres_eff, fres_eff, fres_eff);
        else if (dbg < 6.5) dcol = float3(foam_mask, foam_mask, foam_mask);
        else if (dbg < 7.5) dcol = N_world * 0.5 + 0.5;
        return float4(dcol, 1.0);
    }

    /* ---- 10. Exact Stock Rayleigh+Mie Atmospheric Fog ---- */
    return float4(lerp(v_fog_add, water_rgb, v_fog_att), saturate(shore_alpha));
}

/* ============================================================================
 * 5. Entry Points: Water_3_0 (53A40F31) & WaterNS_3_0 (EBAA02EE) [Prod + Debug]
 * ============================================================================ */
struct PS_WATER_SH_IN {
    float4 col       : COLOR0;
    float3 fog_add   : COLOR1;
    float4 sh_coord  : TEXCOORD1;
    float3 to_eye    : TEXCOORD2;
    float3 fog_att   : TEXCOORD3;
    float4 bump_uv   : TEXCOORD4;
    float3 refl_proj : TEXCOORD5;
    float4 clip_pos  : TEXCOORD6;
    float3 tangent   : TEXCOORD7;
    float2 vpos      : VPOS;
};

float4 ps_p3_water_53a40f31(PS_WATER_SH_IN i) : COLOR0
{
    float sh_vis = eval_water_shadow(i.sh_coord, g_sh_scSM, g_sh_sdplane, g_sh_sShadow);
    return eval_p3_water_core(
        i.col, i.to_eye, i.bump_uv, i.refl_proj, i.tangent,
        i.fog_att, i.fog_add, i.clip_pos, i.vpos, sh_vis,
        g_sh_wtCol0, g_sh_wtCol1, g_sh_wtCol2, g_sh_wtFad, g_sh_wtAmp.x,
        g_sh_sRefl, g_sh_sBump0, g_sh_sBump1, false
    );
}

float4 ps_p3_water_53a40f31_dbg(PS_WATER_SH_IN i) : COLOR0
{
    float sh_vis = eval_water_shadow(i.sh_coord, g_sh_scSM, g_sh_sdplane, g_sh_sShadow);
    return eval_p3_water_core(
        i.col, i.to_eye, i.bump_uv, i.refl_proj, i.tangent,
        i.fog_att, i.fog_add, i.clip_pos, i.vpos, sh_vis,
        g_sh_wtCol0, g_sh_wtCol1, g_sh_wtCol2, g_sh_wtFad, g_sh_wtAmp.x,
        g_sh_sRefl, g_sh_sBump0, g_sh_sBump1, true
    );
}

struct PS_WATER_NS_IN {
    float4 col       : COLOR0;
    float3 fog_add   : COLOR1;
    float3 to_eye    : TEXCOORD1;
    float3 fog_att   : TEXCOORD2;
    float4 bump_uv   : TEXCOORD3;
    float3 refl_proj : TEXCOORD4;
    float4 clip_pos  : TEXCOORD5;
    float3 tangent   : TEXCOORD6;
    float2 vpos      : VPOS;
};

float4 ps_p3_water_ebaa02ee(PS_WATER_NS_IN i) : COLOR0
{
    return eval_p3_water_core(
        i.col, i.to_eye, i.bump_uv, i.refl_proj, i.tangent,
        i.fog_att, i.fog_add, i.clip_pos, i.vpos, 1.0,
        g_ns_wtCol0, g_ns_wtCol1, g_ns_wtCol2, g_ns_wtFad, g_ns_wtAmp.x,
        g_ns_sRefl, g_ns_sBump0, g_ns_sBump1, false
    );
}

float4 ps_p3_water_ebaa02ee_dbg(PS_WATER_NS_IN i) : COLOR0
{
    return eval_p3_water_core(
        i.col, i.to_eye, i.bump_uv, i.refl_proj, i.tangent,
        i.fog_att, i.fog_add, i.clip_pos, i.vpos, 1.0,
        g_ns_wtCol0, g_ns_wtCol1, g_ns_wtCol2, g_ns_wtFad, g_ns_wtAmp.x,
        g_ns_sRefl, g_ns_sBump0, g_ns_sBump1, true
    );
}
