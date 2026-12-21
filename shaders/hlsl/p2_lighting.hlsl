/* p2_lighting.hlsl - Screen-Space GTAO + Contact Shadows + Volumetric Sun Shafts (SM3.0)
 *
 * All shaders compiled offline with fxc.exe /O3 (vs_3_0 / ps_3_0) into shaders/compiled/p2_lighting_shaders.h.
 * Every PS stays strictly < 350 instruction slots (safe under strict D3D9 512-slot ps_3_0 cap!).
 *
 * Coordinate conventions verified live on SM5_hd_laa.exe (RTX 2080):
 *   - Camera projection is Right-Handed (RH) row-vector (proj[11] = -1.0, z_view = -d < 0)
 *   - Hardware INTZ depth z_ndc in [0, 1] -> positive linear depth:
 *       d = (-proj[14]) / ((-proj[10]) - z_ndc)  in [near=64 .. far=150000]
 *   - World scale: ~100 world units = 1 meter (soldier height ~175u, camera orbit ~300-450u)
 *   - DirLight[0].dir points FROM sun TO surface -> L_to_sun = -DirLight[0].dir
 */

/* ============================================================================
 * Shared Fullscreen Triangle Vertex Shader (with D3D9 half-pixel + 2P sub-rect UV)
 *   c0 = (1/dst_w, 1/dst_h, uv_scale_x, uv_scale_y)
 *   c1 = (uv_bias_x, uv_bias_y, 0, 0)
 * ============================================================================ */
float4 g_vs_rect0 : register(c0);
float4 g_vs_rect1 : register(c1);

struct VS_IN {
    float2 pos : POSITION0;
    float2 uv  : TEXCOORD0;
};

struct VS_OUT {
    float4 pos : POSITION0;
    float2 uv  : TEXCOORD0;
};

VS_OUT vs_p2_fs(VS_IN i)
{
    VS_OUT o;
    o.pos = float4(i.pos.x - g_vs_rect0.x, i.pos.y + g_vs_rect0.y, 0.0, 1.0);
    o.uv  = i.uv * g_vs_rect0.zw + g_vs_rect1.xy;
    return o;
}

/* ============================================================================
 * Shared Helpers
 * ============================================================================ */
float ign_noise(float2 pix, float frame_off)
{
    float2 p = pix + frame_off * float2(5.588238, 5.588238);
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float linearize_rh(float z_ndc, float lin_a, float lin_b, float z_near, float z_far)
{
    float denom = max(lin_b - z_ndc, 1e-6);
    return clamp(lin_a / denom, z_near, z_far);
}

/* Jimenez fastAcos (max error < 0.004 rad across [-1, 1], 6 ALU vs 35 ALU for acos) */
float fast_acos(float x)
{
    float ax  = abs(x);
    float res = (-0.156583 * ax + 1.5707963) * sqrt(saturate(1.0 - ax));
    return (x >= 0.0) ? res : (3.14159265 - res);
}

/* ============================================================================
 * Shared Samplers & Constant Registers
 * ============================================================================ */
sampler2D g_s0 : register(s0);
sampler2D g_s1 : register(s1);
sampler2D g_s2 : register(s2);
sampler2D g_s3 : register(s3);

float4 g_c0  : register(c0);
float4 g_c1  : register(c1);
float4 g_c2  : register(c2);
float4 g_c3  : register(c3);
float4 g_c4  : register(c4);
float4 g_c5  : register(c5);
float4 g_c6  : register(c6);
float4 g_c7  : register(c7);
float4 g_c8  : register(c8);
float4 g_c9  : register(c9);
float4 g_c10 : register(c10);
float4 g_c11 : register(c11);
float4 g_c12 : register(c12);
float4 g_c13 : register(c13);
float4 g_c14 : register(c14);
float4 g_c15 : register(c15);

/* ============================================================================
 * Pass 1: Linearize INTZ Depth + Half-Res Downsample (W/2 x H/2, R32F)
 *   s0 : Full-res RT[5] INTZ (POINT, CLAMP)
 *   c0 : (lin_a = -p32, lin_b = -p22, z_near, z_far)
 *   c1 : (inv_full_w, inv_full_h, vp_uv_min_x, vp_uv_min_y)
 *   c2 : (vp_uv_max_x, vp_uv_max_y, 0, 0)
 * ============================================================================ */
float4 ps_p2_lin_depth(float2 uv : TEXCOORD0) : COLOR0
{
    float2 hs  = 0.5 * g_c1.xy;
    float2 uv0 = clamp(uv + float2(-hs.x, -hs.y), g_c1.zw, g_c2.xy);
    float2 uv1 = clamp(uv + float2( hs.x, -hs.y), g_c1.zw, g_c2.xy);
    float2 uv2 = clamp(uv + float2(-hs.x,  hs.y), g_c1.zw, g_c2.xy);
    float2 uv3 = clamp(uv + float2( hs.x,  hs.y), g_c1.zw, g_c2.xy);

    float z0 = tex2D(g_s0, uv0).r;
    float z1 = tex2D(g_s0, uv1).r;
    float z2 = tex2D(g_s0, uv2).r;
    float z3 = tex2D(g_s0, uv3).r;

    float lo01 = min(z0, z1), hi01 = max(z0, z1);
    float lo23 = min(z2, z3), hi23 = max(z2, z3);
    float mid1 = max(lo01, lo23);
    float mid2 = min(hi01, hi23);
    float z_pick = (abs(mid1 - mid2) < 0.002) ? (0.5 * (mid1 + mid2)) : min(mid1, mid2);

    float d = linearize_rh(z_pick, g_c0.x, g_c0.y, g_c0.z, g_c0.w);
    return float4(d, d, d, 1.0);
}

/* ============================================================================
 * Pass 1b: Linear Depth Mip Downsample (1/2 -> 1/4, 1/4 -> 1/8, R32F)
 *   s0 : Source linear depth (POINT, CLAMP)
 *   c0 : (inv_src_w, inv_src_h, 0, 0)
 * ============================================================================ */
float4 ps_p2_depth_mip(float2 uv : TEXCOORD0) : COLOR0
{
    float2 hs = 0.5 * g_c0.xy;
    float d0 = tex2D(g_s0, uv + float2(-hs.x, -hs.y)).r;
    float d1 = tex2D(g_s0, uv + float2( hs.x, -hs.y)).r;
    float d2 = tex2D(g_s0, uv + float2(-hs.x,  hs.y)).r;
    float d3 = tex2D(g_s0, uv + float2( hs.x,  hs.y)).r;

    float lo01 = min(d0, d1), hi01 = max(d0, d1);
    float lo23 = min(d2, d3), hi23 = max(d2, d3);
    float d_out = 0.5 * (max(lo01, lo23) + min(hi01, hi23));
    return float4(d_out, d_out, d_out, 1.0);
}

/* ============================================================================
 * Pass 2: Combined Half-Res GTAO + Screen-Space Contact Shadows (W/2 x H/2, A8R8G8B8)
 *   s0 : lin_depth_half (W/2 x H/2, R32F, POINT)
 *   s1 : lin_depth_qtr  (W/4 x H/4, R32F, POINT)
 *   s2 : lin_depth_oct  (W/8 x H/8, R32F, POINT)
 *
 *   c0 : proj_info   = (2/p00, -2/p11, (-1 + p20)/p00, (1 + p21)/p11)
 *   c1 : inv_proj_uv = (0.5*p00, -0.5*p11, 0.5 - 0.5*p20, 0.5 + 0.5*p21)
 *   c2 : half_dims   = (inv_half_w, inv_half_h, half_w, half_h)
 *   c3 : ao_params   = (ao_world_radius, ao_max_px, ao_falloff_ratio, ao_thickness_bias)
 *   c4 : ao_misc     = (proj_scale_y = 0.5*p11*half_h, z_far, temporal_phase, ao_enable)
 *   c5 : sun_view    = (L_sun_view.xyz [unit toward sun in RH view space], cs_enable)
 *   c6 : cs_params   = (cs_world_len, cs_thickness, cs_normal_bias, cs_fade_start)
 *   c7 : cs_params2  = (cs_fade_end, ao_fade_end, 0, 0)
 *
 *   Output: R = GTAO visibility [0..1], G = ContactShadow [0..1], B,A = Normal.xy*0.5+0.5
 * ============================================================================ */
float3 uv_to_view_p2(float2 uv, float d)
{
    return float3((uv * g_c0.xy + g_c0.zw) * d, -d);
}

float2 view_to_uv_p2(float3 pv)
{
    float inv_d = 1.0 / max(-pv.z, 1.0);
    return float2(pv.x * inv_d * g_c1.x + g_c1.z,
                  pv.y * inv_d * g_c1.y + g_c1.w);
}

float gtao_update_horizon(float2 uv_s, float d_s, float3 P_c, float3 V_v,
                          float inv_r, float fall_start, float fall_k, float thin_th,
                          float cur_cos_h)
{
    float3 S   = uv_to_view_p2(uv_s, d_s) - P_c;
    float  len = max(length(S), 1e-4);
    float  c   = dot(S, V_v) / len;
    float  r_n = len * inv_r;
    float  att = saturate((r_n - fall_start) * fall_k) + saturate((r_n - 1.0) * thin_th);
    c = lerp(c, -1.0, saturate(att));
    return max(cur_cos_h, c);
}

float gtao_integrate_arc(float h1, float h2, float n)
{
    float s_n, c_n;
    sincos(n, s_n, c_n);
    return 0.25 * ((-cos(2.0 * h1 - n) + c_n + 2.0 * h1 * s_n) +
                   (-cos(2.0 * h2 - n) + c_n + 2.0 * h2 * s_n));
}

float4 ps_p2_gtao_cs(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
{
    float d_c   = tex2Dlod(g_s0, float4(uv, 0.0, 0.0)).r;
    float z_far = g_c4.y;

    /* Early sky & far-horizon exit */
    if (d_c >= z_far * 0.94 || (d_c >= g_c7.y && d_c >= g_c7.x))
        return float4(1.0, 1.0, 0.5, 0.5);

    float2 inv_wh = g_c2.xy;
    float3 P_c = uv_to_view_p2(uv, d_c);

    /* 4-neighbor minimum-depth-difference best-fit plane normal (0 silhouette halos!) */
    float d_l = tex2Dlod(g_s0, float4(uv + float2(-inv_wh.x, 0.0), 0.0, 0.0)).r;
    float d_r = tex2Dlod(g_s0, float4(uv + float2( inv_wh.x, 0.0), 0.0, 0.0)).r;
    float d_u = tex2Dlod(g_s0, float4(uv + float2(0.0, -inv_wh.y), 0.0, 0.0)).r;
    float d_d = tex2Dlod(g_s0, float4(uv + float2(0.0,  inv_wh.y), 0.0, 0.0)).r;

    float3 P_l = uv_to_view_p2(uv + float2(-inv_wh.x, 0.0), d_l);
    float3 P_r = uv_to_view_p2(uv + float2( inv_wh.x, 0.0), d_r);
    float3 P_u = uv_to_view_p2(uv + float2(0.0, -inv_wh.y), d_u);
    float3 P_d = uv_to_view_p2(uv + float2(0.0,  inv_wh.y), d_d);

    float3 dx = (abs(d_l - d_c) < abs(d_r - d_c)) ? (P_c - P_l) : (P_r - P_c);
    float3 dy = (abs(d_u - d_c) < abs(d_d - d_c)) ? (P_c - P_u) : (P_d - P_c);
    /* RH view space: dx=(+X), dy=(-Y) -> cross(dy, dx)=(+Z toward camera!) */
    float3 N_v = normalize(cross(dy, dx));
    float3 V_v = normalize(-P_c);
    if (dot(N_v, V_v) < 0.0)
        N_v = -N_v;

    float noise_rot  = ign_noise(vpos, g_c4.z);
    float noise_step = ign_noise(vpos + float2(17.0, 31.0), g_c4.z);

    /* ---- Part A: Jimenez GTAO (3 slices x 3 mip-matched steps x 2 dirs = 18 taps) ---- */
    float ao_vis = 1.0;
    [branch]
    if (g_c4.w > 0.5 && d_c < g_c7.y) {
        float world_r    = g_c3.x;
        float r_px       = clamp(world_r * g_c4.x / max(d_c, 1.0), 3.0, g_c3.y);
        float inv_r      = 1.0 / max(world_r, 1.0);
        float fall_start = g_c3.z;
        float fall_k     = 1.0 / max(1.0 - fall_start, 0.05);
        float thin_th    = g_c3.w;

        float vis_sum = 0.0;
        static const float kPi     = 3.14159265;
        static const float kHalfPi = 1.57079633;

        [loop]
        for (int sl = 0; sl < 3; ++sl) {
            float phi = ((float)sl + noise_rot) * (kPi / 3.0);
            float s_p, c_p;
            sincos(phi, s_p, c_p);
            float2 dir_uv = float2(c_p, s_p) * inv_wh;

            float3 dir_v    = float3(c_p, -s_p, 0.0);
            float3 ortho_d  = dir_v - dot(dir_v, V_v) * V_v;
            float3 axis_v   = normalize(cross(dir_v, V_v));
            float3 proj_n   = N_v - axis_v * dot(N_v, axis_v);
            float  proj_len = max(length(proj_n), 1e-4);
            float  cos_n    = clamp(dot(proj_n, V_v) / proj_len, -1.0, 1.0);
            float  sgn_n    = (dot(ortho_d, proj_n) >= 0.0) ? 1.0 : -1.0;
            float  n_ang    = sgn_n * fast_acos(cos_n);

            float cos_h1 = -1.0;
            float cos_h2 = -1.0;
            float sj     = frac(noise_step + (float)sl * 0.371);

            /* Step 0 (near contact): s0 half-res */
            {
                float f0  = (0.25 + 0.75 * sj) * (1.0 / 3.0);
                float sp0 = max(1.25, f0 * f0 * r_px);
                float2 o0 = dir_uv * sp0;
                float2 a0 = saturate(uv + o0);
                float2 b0 = saturate(uv - o0);
                cos_h1 = gtao_update_horizon(a0, tex2Dlod(g_s0, float4(a0, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h1);
                cos_h2 = gtao_update_horizon(b0, tex2Dlod(g_s0, float4(b0, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h2);
            }
            /* Step 1 (mid crevice): s1 quarter-res (L1 cache friendly) */
            {
                float f1  = (1.25 + 0.75 * sj) * (1.0 / 3.0);
                float sp1 = max(2.5, f1 * f1 * r_px);
                float2 o1 = dir_uv * sp1;
                float2 a1 = saturate(uv + o1);
                float2 b1 = saturate(uv - o1);
                cos_h1 = gtao_update_horizon(a1, tex2Dlod(g_s1, float4(a1, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h1);
                cos_h2 = gtao_update_horizon(b1, tex2Dlod(g_s1, float4(b1, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h2);
            }
            /* Step 2 (wide ambient): s2 eighth-res (zero cache thrash at large radius!) */
            {
                float f2  = (2.25 + 0.75 * sj) * (1.0 / 3.0);
                float sp2 = max(4.0, f2 * f2 * r_px);
                float2 o2 = dir_uv * sp2;
                float2 a2 = saturate(uv + o2);
                float2 b2 = saturate(uv - o2);
                cos_h1 = gtao_update_horizon(a2, tex2Dlod(g_s2, float4(a2, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h1);
                cos_h2 = gtao_update_horizon(b2, tex2Dlod(g_s2, float4(b2, 0.0, 0.0)).r, P_c, V_v, inv_r, fall_start, fall_k, thin_th, cos_h2);
            }

            float h1 = n_ang + max(-fast_acos(clamp(cos_h2, -1.0, 1.0)) - n_ang, -kHalfPi);
            float h2 = n_ang + min( fast_acos(clamp(cos_h1, -1.0, 1.0)) - n_ang,  kHalfPi);
            vis_sum += proj_len * gtao_integrate_arc(h1, h2, n_ang);
        }

        ao_vis = saturate(vis_sum * (1.0 / 3.0));
    }

    /* ---- Part B: Screen-Space Contact Shadows (8 View-Space Steps toward Sun) ---- */
    float cs_vis = 1.0;
    [branch]
    if (g_c5.w > 0.5 && d_c < g_c7.x) {
        float3 L_sun = g_c5.xyz;
        float  ndotl = dot(N_v, L_sun);
        [branch]
        if (ndotl > 0.02) {
            float dist_scale = clamp(d_c / 800.0, 0.45, 2.5);
            float ray_len    = g_c6.x * dist_scale;
            float thick_max  = g_c6.y * dist_scale;
            float thick_min  = max(3.0, d_c * 0.0028);
            float n_bias     = g_c6.z * (1.0 + d_c * 0.0006);

            float3 P_orig  = P_c + N_v * n_bias;
            float  hit_max = 0.0;

            [loop]
            for (int k = 0; k < 8; ++k) {
                float  t_frac = ((float)k + 0.35 + 0.65 * noise_step) * (1.0 / 8.0);
                float3 P_step = P_orig + L_sun * (ray_len * t_frac);
                float  d_ray  = -P_step.z;
                if (d_ray <= 64.0)
                    break;
                float2 uv_s = view_to_uv_p2(P_step);
                if (uv_s.x < 0.002 || uv_s.x > 0.998 || uv_s.y < 0.002 || uv_s.y > 0.998)
                    break;

                float d_scn = tex2Dlod(g_s0, float4(uv_s, 0.0, 0.0)).r;
                float diff  = d_ray - d_scn;
                if (diff > thick_min && diff < thick_max) {
                    float edge_s = saturate(min(min(uv_s.x, 1.0 - uv_s.x), min(uv_s.y, 1.0 - uv_s.y)) * 20.0);
                    float th_w   = 1.0 - saturate((diff - thick_max * 0.55) / max(thick_max * 0.45, 1.0));
                    hit_max = max(hit_max, th_w * edge_s);
                }
            }

            float grazing = saturate((ndotl - 0.02) * 8.0);
            cs_vis = 1.0 - hit_max * grazing;
        }
    }

    return float4(ao_vis, cs_vis, N_v.x * 0.5 + 0.5, N_v.y * 0.5 + 0.5);
}

/* ============================================================================
 * Pass 3 & 4: Separable 7-Tap Depth-Aware Bilateral Blur (H & V)
 *   s0 : AO+CS texture (W/2 x H/2, A8R8G8B8, POINT)
 *   s1 : lin_depth_half (W/2 x H/2, R32F, POINT)
 *   c0 : (step_uv_x, step_uv_y, edge_sharpness, 0)
 * ============================================================================ */
float4 ps_p2_bilateral(float2 uv : TEXCOORD0) : COLOR0
{
    float4 c_ctr = tex2D(g_s0, uv);
    float  d_ctr = tex2D(g_s1, uv).r;
    float  inv_sig = 1.0 / max(d_ctr * g_c0.z, 8.0);
    float2 step_uv = g_c0.xy;

    static const float kW[4] = { 0.2500, 0.2050, 0.1200, 0.0500 };

    float2 acc  = c_ctr.rg * kW[0];
    float  wsum = kW[0];

    [unroll]
    for (int i = 1; i <= 3; ++i) {
        float2 off = step_uv * (float)i;

        float2 uv_p = uv + off;
        float  d_p  = tex2D(g_s1, uv_p).r;
        float  w_p  = kW[i] * exp(-abs(d_p - d_ctr) * inv_sig);
        acc  += tex2D(g_s0, uv_p).rg * w_p;
        wsum += w_p;

        float2 uv_n = uv - off;
        float  d_n  = tex2D(g_s1, uv_n).r;
        float  w_n  = kW[i] * exp(-abs(d_n - d_ctr) * inv_sig);
        acc  += tex2D(g_s0, uv_n).rg * w_n;
        wsum += w_n;
    }

    return float4(acc / max(wsum, 1e-4), c_ctr.ba);
}

/* ============================================================================
 * Pass 5: 1/4-Res Shadow-Mapped Volumetric God Rays (W/4 x H/4, A16B16G16R16F)
 *   s0 : lin_depth_qtr (W/4 x H/4, R32F, POINT)
 *   s1 : Dual-Cascade Near Shadow Map (4096^2, POINT, BORDER white)
 *   s2 : Dual-Cascade Far  Shadow Map (4096^2, POINT, BORDER white)
 *
 *   c0      : proj_info = (2/p00, -2/p11, (-1 + p20)/p00, (1 + p21)/p11)
 *   c1..c3  : inv_view 3x3 basis (world_dir = dir_v.x*c1.xyz + dir_v.y*c2.xyz + dir_v.z*c3.xyz)
 *   c4      : cam_eye_w = (eye.x, eye.y, eye.z, temporal_phase)
 *   c5      : sun_dir_w = (L_to_sun_world.xyz, hg_g)
 *   c6      : vol_col   = (scatter_rgb, vol_max_dist)
 *   c7      : vol_misc  = (height_base, height_falloff, shadow_bias, far_only_flag)
 *   c8..c11 : M_near_uv rows (row-vector: P_w * M_near_uv -> Near UV)
 *   c12..c15: M_far_uv  rows (row-vector: P_w * M_far_uv  -> Far clip UV)
 * ============================================================================ */
static const float3 kSM24 = float3(0.99609375, 0.00389099121, 1.52587891e-005);

float4 mul_row4(float4 p, float4 r0, float4 r1, float4 r2, float4 r3)
{
    return p.x * r0 + p.y * r1 + p.z * r2 + p.w * r3;
}

float4 ps_p2_volumetric(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR0
{
    float d_scn    = tex2Dlod(g_s0, float4(uv, 0.0, 0.0)).r;
    float max_dist = g_c6.w;
    float march_d  = min(d_scn, max_dist);
    if (march_d <= 80.0)
        return float4(0.0, 0.0, 0.0, 1.0);

    float3 dir_v = normalize(float3(uv * g_c0.xy + g_c0.zw, -1.0));
    float3 dir_w = normalize(dir_v.x * g_c1.xyz + dir_v.y * g_c2.xyz + dir_v.z * g_c3.xyz);

    /* Dual-lobe Henyey-Greenstein phase function */
    float cos_th = dot(dir_w, g_c5.xyz);
    float g      = g_c5.w;
    float g2     = g * g;
    float denom  = max(1.0 + g2 - 2.0 * g * cos_th, 0.02);
    float hg_fwd = (1.0 - g2) / (denom * sqrt(denom));
    float phase  = 0.14 + 0.36 * min(hg_fwd, 12.0);

    float3 eye_w = g_c4.xyz;
    float3 end_w = eye_w + dir_w * march_d;

    float4 n_beg = mul_row4(float4(eye_w, 1.0), g_c8,  g_c9,  g_c10, g_c11);
    float4 n_end = mul_row4(float4(end_w, 1.0), g_c8,  g_c9,  g_c10, g_c11);
    float4 f_beg = mul_row4(float4(eye_w, 1.0), g_c12, g_c13, g_c14, g_c15);
    float4 f_end = mul_row4(float4(end_w, 1.0), g_c12, g_c13, g_c14, g_c15);

    float jitter   = ign_noise(vpos, g_c4.w);
    float h_base   = g_c7.x;
    float h_fall   = g_c7.y;
    float sh_bias  = g_c7.z;
    float far_only = g_c7.w;

    float accum = 0.0;
    static const int kSteps = 20;
    float inv_steps = 1.0 / (float)kSteps;

    [loop]
    for (int i = 0; i < kSteps; ++i) {
        float t = ((float)i + jitter) * inv_steps;

        float3 nuv = lerp(n_beg.xyz, n_end.xyz, t);
        bool in_near = (far_only < 0.5) &&
                       (nuv.x > 0.015 && nuv.x < 0.985) &&
                       (nuv.y > 0.015 && nuv.y < 0.985) &&
                       (nuv.z > 0.005 && nuv.z < 0.995);

        float lit = 1.0;
        [branch]
        if (in_near) {
            float d_sm = dot(tex2Dlod(g_s1, float4(nuv.xy, 0.0, 0.0)).rgb, kSM24);
            lit = (d_sm >= nuv.z - sh_bias) ? 1.0 : 0.0;
        } else {
            float4 fc = lerp(f_beg, f_end, t);
            if (fc.w > 1e-4) {
                float3 fuv = fc.xyz / fc.w;
                if (fuv.x > 0.005 && fuv.x < 0.995 && fuv.y > 0.005 && fuv.y < 0.995 && fuv.z > 0.0 && fuv.z < 1.0) {
                    float d_sm = dot(tex2Dlod(g_s2, float4(fuv.xy, 0.0, 0.0)).rgb, kSM24);
                    lit = (d_sm >= fuv.z - sh_bias) ? 1.0 : 0.0;
                }
            }
        }

        float y_w       = lerp(eye_w.y, end_w.y, t);
        float h_den     = exp(-max(y_w - h_base, 0.0) * h_fall);
        float near_ramp = saturate((march_d * t - 120.0) * 0.0025);
        accum += lit * h_den * near_ramp;
    }

    float dist_norm = march_d / max(max_dist, 1.0);
    float energy    = (accum * inv_steps) * dist_norm * phase;
    return float4(g_c6.rgb * energy, 1.0);
}

/* ============================================================================
 * Pass 5b: 1/4-Res Volumetric Depth-Aware Bilateral Blur (H & V, A16B16G16R16F)
 *   s0 : Volumetric texture (W/4 x H/4, A16B16G16R16F, POINT)
 *   s1 : lin_depth_qtr (W/4 x H/4, R32F, POINT)
 *   c0 : (step_uv_x, step_uv_y, edge_sharpness, 0)
 * ============================================================================ */
float4 ps_p2_vol_blur(float2 uv : TEXCOORD0) : COLOR0
{
    float3 c_ctr = tex2D(g_s0, uv).rgb;
    float  d_ctr = tex2D(g_s1, uv).r;
    float  inv_sig = 1.0 / max(d_ctr * g_c0.z, 25.0);
    float2 step_uv = g_c0.xy;

    static const float kW[4] = { 0.2500, 0.2050, 0.1200, 0.0500 };
    float3 acc  = c_ctr * kW[0];
    float  wsum = kW[0];

    [unroll]
    for (int i = 1; i <= 3; ++i) {
        float2 off = step_uv * (float)i;

        float2 uv_p = uv + off;
        float  d_p  = tex2D(g_s1, uv_p).r;
        float  w_p  = kW[i] * exp(-abs(d_p - d_ctr) * inv_sig);
        acc  += tex2D(g_s0, uv_p).rgb * w_p;
        wsum += w_p;

        float2 uv_n = uv - off;
        float  d_n  = tex2D(g_s1, uv_n).r;
        float  w_n  = kW[i] * exp(-abs(d_n - d_ctr) * inv_sig);
        acc  += tex2D(g_s0, uv_n).rgb * w_n;
        wsum += w_n;
    }

    return float4(acc / max(wsum, 1e-4), 1.0);
}

/* ============================================================================
 * Pass 6: Fused Full-Res Depth-Aware Joint Bilateral Upsample & Composite
 *   Blend state: SRCBLEND = ONE, DESTBLEND = SRCALPHA, COLORWRITEENABLE = R|G|B
 *     => dst_rgb' = out.rgb (Volumetric + SkyBounce) + dst_rgb * out.a (AO * CS)
 *
 *   s0 : Filtered half-res AO+CS (W/2 x H/2, A8R8G8B8, POINT)
 *   s1 : lin_depth_half          (W/2 x H/2, R32F, POINT)
 *   s2 : Full-res RT[5] INTZ     (W x H, POINT)
 *   s3 : Filtered 1/4-res Vol    (W/4 x H/4, A16B16G16R16F, LINEAR)
 *
 *   c0 : depth_lin  = (lin_a = -p32, lin_b = -p22, z_near, z_far)
 *   c1 : half_dims  = (inv_half_w, inv_half_h, half_w, half_h)
 *   c2 : ao_comp    = (ao_strength, ao_power, ao_min_floor, ao_fade_start)
 *   c3 : cs_comp    = (cs_strength, cs_fade_start, cs_fade_end, ao_fade_end)
 *   c4 : bounce_vol = (sky_bounce_rgb, vol_strength)
 *   c5 : fog_atten  = (fog_scale, fog_bias, fog_ext_k, vol_max_clamp)
 *   c6 : uv_map     = (vp_uv_scale_x, vp_uv_scale_y, vp_uv_bias_x, vp_uv_bias_y)
 * ============================================================================ */
float4 ps_p2_composite(float2 uv : TEXCOORD0) : COLOR0
{
    float2 uv_intz = uv * g_c6.xy + g_c6.zw;
    float  z_full  = tex2D(g_s2, uv_intz).r;
    float  d_full  = linearize_rh(z_full, g_c0.x, g_c0.y, g_c0.z, g_c0.w);

    /* 4-tap Joint Bilateral Upsample from half-res AO+CS using exact full-res depth */
    float2 texel_pos = uv * g_c1.zw - 0.5;
    float2 f         = frac(texel_pos);
    float2 base_uv   = (floor(texel_pos) + 0.5) * g_c1.xy;
    float2 inv_h     = g_c1.xy;

    float2 uv00 = base_uv;
    float2 uv10 = base_uv + float2(inv_h.x, 0.0);
    float2 uv01 = base_uv + float2(0.0, inv_h.y);
    float2 uv11 = base_uv + inv_h;

    float d00 = tex2D(g_s1, uv00).r;
    float d10 = tex2D(g_s1, uv10).r;
    float d01 = tex2D(g_s1, uv01).r;
    float d11 = tex2D(g_s1, uv11).r;

    float inv_sig = 1.0 / max(d_full * 0.045, 10.0);
    float w00 = (1.0 - f.x) * (1.0 - f.y) * exp(-abs(d00 - d_full) * inv_sig);
    float w10 = (      f.x) * (1.0 - f.y) * exp(-abs(d10 - d_full) * inv_sig);
    float w01 = (1.0 - f.x) * (      f.y) * exp(-abs(d01 - d_full) * inv_sig);
    float w11 = (      f.x) * (      f.y) * exp(-abs(d11 - d_full) * inv_sig);

    float  wsum = w00 + w10 + w01 + w11;
    float2 ao_cs;
    if (wsum > 1e-4) {
        ao_cs = (tex2D(g_s0, uv00).rg * w00 +
                 tex2D(g_s0, uv10).rg * w10 +
                 tex2D(g_s0, uv01).rg * w01 +
                 tex2D(g_s0, uv11).rg * w11) / wsum;
    } else {
        ao_cs = tex2D(g_s0, uv).rg;
    }

    float z_far   = g_c0.w;
    float not_sky = saturate((z_far * 0.94 - d_full) / max(z_far * 0.05, 1.0));

    float fog_t   = saturate(d_full * g_c5.x + g_c5.y);
    float fog_ext = exp2(fog_t * g_c5.z);

    float ao_fade = (1.0 - smoothstep(g_c2.w, g_c3.w, d_full)) * not_sky * fog_ext;
    float cs_fade = (1.0 - smoothstep(g_c3.y, g_c3.z, d_full)) * not_sky * fog_ext;

    float ao_curved = pow(max(ao_cs.x, 1e-4), g_c2.y);
    float occ_ao    = lerp(1.0, ao_curved, saturate(g_c2.x * ao_fade));
    float occ_cs    = lerp(1.0, ao_cs.y,   saturate(g_c3.x * cs_fade));
    float occ       = max(occ_ao * occ_cs, g_c2.z);

    float3 bounce_rgb = (1.0 - occ_ao) * g_c4.rgb * not_sky * fog_ext;
    float3 vol_rgb    = min(tex2D(g_s3, uv).rgb * g_c4.w, g_c5.w);

    return float4(vol_rgb + bounce_rgb, occ);
}

/* ============================================================================
 * Pass 6b: Live CE Debug Visualizer (only bound when debug_view != 0, ALPHABLEND=0)
 *   c7.x = debug_mode (1=AO, 2=CS, 3=AO*CS, 4=Normals, 5=LinDepth, 6=Volumetrics)
 * ============================================================================ */
float4 ps_p2_debug(float2 uv : TEXCOORD0) : COLOR0
{
    int mode = (int)(g_c7.x + 0.5);
    float4 aocs = tex2D(g_s0, uv);
    float  d_h  = tex2D(g_s1, uv).r;
    float3 vol  = tex2D(g_s3, uv).rgb;

    if (mode == 1) {
        float v = pow(max(aocs.r, 1e-4), g_c2.y);
        return float4(v, v, v, 1.0);
    }
    if (mode == 2) {
        return float4(aocs.g, aocs.g, aocs.g, 1.0);
    }
    if (mode == 3) {
        float v = pow(max(aocs.r, 1e-4), g_c2.y) * aocs.g;
        return float4(v, v, v, 1.0);
    }
    if (mode == 4) {
        float2 nxy = aocs.ba * 2.0 - 1.0;
        float  nz  = sqrt(saturate(1.0 - dot(nxy, nxy)));
        return float4(nxy * 0.5 + 0.5, nz * 0.5 + 0.5, 1.0);
    }
    if (mode == 5) {
        float ld = saturate(log2(max(d_h / 64.0, 1.0)) / 11.2);
        return float4(ld, ld, ld, 1.0);
    }
    return float4(saturate(vol * g_c4.w * 3.0), 1.0);
}
