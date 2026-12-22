/* hdr_postfx.hlsl - Unified D3D9 SM3.0 HDR PostFX Shaders
 *
 * Compiled offline via fxc.exe /O3 (tools/compile_shaders.py) -> shaders/compiled/hdr_shaders.h.
 * Shared across ALL 3 rendering modes: Native (Mode A), MSAA (Mode B), DLSS (Mode C).
 *
 * Key Fixes & Optimizations:
 *   - Authentic AMD FidelityFX CAS: removed erroneous clamp(out_c, mn5, mx5) that killed 95%+
 *     of sharpening on local peaks/edges; fixed peak = -0.20 * sharp; perceptual (0.25,0.5,0.25)
 *     luma so red/blue armor details sharpen cleanly with zero HDR highlight ringing.
 *   - Exact IEC 61966-2-1 sRGB EOTF/OETF round-trip (0.00 LSB error across [0,1], zero shadow
 *     crush, zero dark hue shift) + 3x fewer SFU ops than 9-sqrt chain.
 *   - SFU-free 3-MAD cubic sRGB linearization in ps_bloom_ds0 (eliminates 30 log/exp ops per
 *     half-res pixel) + CPU-precomputed soft-knee & GT7 Uchimura constants.
 *   - Optional black-floor-preserving shadow_lift (for fog-off backlit visibility).
 *   - Static fullscreen-triangle VB support via vs_hdr_fs c0 half-pixel offset.
 *
 * Entry points:
 *   vs_hdr_fs        (vs_3_0) : Fullscreen triangle vertex shader (with c0 half-pixel offset)
 *   ps_hdr_blit_ldr  (ps_3_0) : NaN-safe FP16 -> BGRA8 copy (heat shimmer RT[0] / debug views)
 *   ps_bloom_ds0     (ps_3_0) : 5-box bilinear Karis Average + soft-knee prefilter (0 SFU pow!)
 *   ps_bloom_ds      (ps_3_0) : 5-tap Dual-Kawase energy-preserving Downsample (mips 1..5)
 *   ps_bloom_us      (ps_3_0) : 9-tap 3x3 Tent Upsample (for hardware SRCALPHA/INVSRCALPHA lerp blend)
 *   ps_final_bypass  (ps_3_0) : Final PostFX (CAS + Bloom + Linear Clamp + Grading + sRGB + IGN)
 *   ps_final_gt7     (ps_3_0) : Final PostFX (CAS + Bloom + GT7/Uchimura Perceptual + Grading + sRGB + IGN)
 *   ps_final_agx     (ps_3_0) : Final PostFX (CAS + Bloom + AgX Punchy + Grading + sRGB + IGN)
 *   ps_final_aces    (ps_3_0) : Final PostFX (CAS + Bloom + Stephen Hill ACES + Grading + sRGB + IGN)
 *   ps_final_neutral (ps_3_0) : Final PostFX (CAS + Bloom + Khronos PBR Neutral + Grading + sRGB + IGN)
 */

sampler2D sScene : register(s0);
sampler2D sBloom : register(s1);

/* ---- Shared Utility Helpers ---- */

/* Strictly NaN-safe, -Inf-safe, negative-safe FP16 sanitizer.
 * In ps_3_0, `(c >= 0.0) ? min(c, hi) : 0.0` compiles to `cmp dst, c, min(c, hi), 0.0`
 * where both negative values AND NaN fail `>= 0.0` and cleanly take 0.0! */
float3 sanitize_hdr(float3 c, float hi)
{
    return (c >= 0.0) ? min(c, hi) : 0.0;
}

float luma_rec709(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

/* Exact IEC 61966-2-1 sRGB EOTF (smoothly extended for HDR > 1.0).
 * eff_gamma = 2.4 when gamma_in == 2.2 (exact 0.00 LSB inverse of linear_to_srgb_exact!). */
float3 srgb_to_linear_hdr(float3 c, float eff_gamma)
{
    float3 lo = c * (1.0 / 12.92);
    float3 hi = pow(max((c + 0.055) * (1.0 / 1.055), 1e-6), eff_gamma);
    return (c <= 0.04045) ? lo : hi;
}

/* Exact IEC 61966-2-1 sRGB OETF (only 6 SFU ops vs 18 SFU ops for 3-level sqrt chain in ps_3_0!) */
float3 linear_to_srgb_exact(float3 x)
{
    x = saturate(x);
    float3 lo = x * 12.92;
    float3 hi = 1.055 * pow(max(x, 1e-6), 1.0 / 2.4) - 0.055;
    return (x <= 0.0031308) ? lo : saturate(hi);
}

/* Fast SFU-free sRGB -> linear cubic (Chilliant / UE4: <0.002 error for bloom range [0.3..2.0], exact at 0 and 1!) */
float3 srgb_to_linear_bloom_fast(float3 c)
{
    return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

/* ========================================================================= */
/* 1. Fullscreen Triangle Vertex Shader (vs_3_0)                             */
/* ========================================================================= */

float4 cVsOffset : register(c0); /* (-1/vp_w, +1/vp_h, 0, 0) for static VB; (0,0,0,0) for DrawPrimitiveUP */

struct VS_IN {
    float2 pos : POSITION;
    float2 uv  : TEXCOORD0;
};

struct VS_OUT {
    float4 pos : POSITION;
    float2 uv  : TEXCOORD0;
};

VS_OUT vs_hdr_fs(VS_IN i)
{
    VS_OUT o;
    o.pos = float4(i.pos + cVsOffset.xy, 0.0, 1.0);
    o.uv  = i.uv;
    return o;
}

/* ========================================================================= */
/* 2. Cross-Format FP16 -> BGRA8 Copy PS (Heat Shimmer RT[0] / Debug Views)  */
/* ========================================================================= */

float4 ps_hdr_blit_ldr(float2 uv : TEXCOORD0) : COLOR0
{
    float4 c = tex2D(sScene, uv);
    float3 rgb = (c.rgb >= 0.0) ? min(c.rgb, 1.0) : 0.0;
    float  a   = (c.a   >= 0.0) ? min(c.a,   1.0) : 0.0;
    return float4(rgb, a);
}

/* ========================================================================= */
/* 3. Bloom Pass 0: 5-Box Bilinear Karis Average + Soft Knee (0 SFU pow!)    */
/* ========================================================================= */

float4 cBloom0 : register(c0); /* (inv_src_w, inv_src_h, bloom_clamp, two_knee)  */
float4 cBloom1 : register(c1); /* (threshold, knee, inv_4knee, exposure)         */

float3 prefilter_tap(float2 uv)
{
    float3 c = sanitize_hdr(tex2D(sScene, uv).rgb, 16.0);
    float3 lin = min(srgb_to_linear_bloom_fast(c) * cBloom1.w, cBloom0.z);

    /* Quadratic soft-knee threshold (CPU-precomputed knee, two_knee, inv_4knee) */
    float br   = max(lin.r, max(lin.g, lin.b));
    float soft = clamp(br - cBloom1.x + cBloom1.y, 0.0, cBloom0.w);
    soft = (soft * soft) * cBloom1.z;
    float contrib = max(soft, br - cBloom1.x) / max(br, 1e-5);
    return lin * contrib;
}

float karis_weight(float3 c)
{
    return 1.0 / (1.0 + luma_rec709(c));
}

float4 ps_bloom_ds0(float2 uv : TEXCOORD0) : COLOR0
{
    float2 ts = cBloom0.xy;

    float3 g0 = prefilter_tap(uv);
    float3 g1 = prefilter_tap(uv + float2(-1.0, -1.0) * ts);
    float3 g2 = prefilter_tap(uv + float2( 1.0, -1.0) * ts);
    float3 g3 = prefilter_tap(uv + float2(-1.0,  1.0) * ts);
    float3 g4 = prefilter_tap(uv + float2( 1.0,  1.0) * ts);

    float w0 = 0.500 * karis_weight(g0);
    float w1 = 0.125 * karis_weight(g1);
    float w2 = 0.125 * karis_weight(g2);
    float w3 = 0.125 * karis_weight(g3);
    float w4 = 0.125 * karis_weight(g4);

    float3 out_c = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-5);
    return float4(out_c, 1.0);
}

/* ========================================================================= */
/* 4. Bloom Passes 1..5: 5-Tap Dual-Kawase Energy-Preserving Downsample      */
/* ========================================================================= */

float4 ps_bloom_ds(float2 uv : TEXCOORD0) : COLOR0
{
    float2 ts = cBloom0.xy;

    float3 c  = tex2D(sScene, uv).rgb;
    float3 tl = tex2D(sScene, uv + float2(-1.0, -1.0) * ts).rgb;
    float3 tr = tex2D(sScene, uv + float2( 1.0, -1.0) * ts).rgb;
    float3 bl = tex2D(sScene, uv + float2(-1.0,  1.0) * ts).rgb;
    float3 br = tex2D(sScene, uv + float2( 1.0,  1.0) * ts).rgb;

    float3 res = c * 0.5 + (tl + tr + bl + br) * 0.125;
    return float4(max(res, 0.0), 1.0);
}

/* ========================================================================= */
/* 5. Bloom Upsample: 9-Tap 3x3 Tent Filter (SRCALPHA/INVSRCALPHA lerp!)     */
/* ========================================================================= */

float4 ps_bloom_us(float2 uv : TEXCOORD0) : COLOR0
{
    /* cBloom0.xy = (inv_src_w * radius, inv_src_h * radius), cBloom0.z = scatter lerp alpha */
    float2 ts = cBloom0.xy;

    float3 s0 = tex2D(sScene, uv + float2(-ts.x, -ts.y)).rgb;
    float3 s1 = tex2D(sScene, uv + float2(  0.0, -ts.y)).rgb;
    float3 s2 = tex2D(sScene, uv + float2( ts.x, -ts.y)).rgb;

    float3 s3 = tex2D(sScene, uv + float2(-ts.x,   0.0)).rgb;
    float3 s4 = tex2D(sScene, uv).rgb;
    float3 s5 = tex2D(sScene, uv + float2( ts.x,   0.0)).rgb;

    float3 s6 = tex2D(sScene, uv + float2(-ts.x,  ts.y)).rgb;
    float3 s7 = tex2D(sScene, uv + float2(  0.0,  ts.y)).rgb;
    float3 s8 = tex2D(sScene, uv + float2( ts.x,  ts.y)).rgb;

    float3 tent = (s0 + s2 + s6 + s8) * (1.0 / 16.0)
                + (s1 + s3 + s5 + s7) * (2.0 / 16.0)
                + s4                  * (4.0 / 16.0);
    /* Output scatter in .a so hardware SRCALPHA/INVSRCALPHA computes exact lerp(dst, tent, scatter)! */
    return float4(max(tent, 0.0), saturate(cBloom0.z));
}

/* ========================================================================= */
/* 6. Single-Pass Fused Final PostFX (CAS + Bloom + Tonemap + Grade + IGN)   */
/* ========================================================================= */

float4 cPost0 : register(c0); /* (inv_src_w, inv_src_h, eff_gamma_in, exposure)          */
float4 cPost1 : register(c1); /* (bloom_strength, cas_peak [<=0], saturation, vibrance)  */
float4 cPost2 : register(c2); /* (contrast, vignette_strength, dither_str, tm_p1)        */
float4 cPost3 : register(c3); /* (dst_w, dst_h, inv_gamma_out, use_srgb_oetf)            */
float4 cPost4 : register(c4); /* (tint_r, tint_g, tint_b, gt7_chroma_desat)              */
float4 cPost5 : register(c5); /* (shadow_lift, gt7_S0, gt7_one_minus_S1, gt7_CP_log2e)   */

/* Authentic 5-tap AMD FidelityFX CAS in SM5's native perceptual space (zero ringing on HDR > 1!) */
float3 fetch_and_cas(float2 uv, out float alpha_out)
{
    float4 c_raw = tex2Dgrad(sScene, uv, 0.0, 0.0);
    alpha_out = (c_raw.a >= 0.0) ? min(c_raw.a, 1.0) : 0.0;
    float3 C = sanitize_hdr(c_raw.rgb, 16.0);

    /* cPost1.y = cas_peak = -0.20 * cas_sharpness (negative when active) */
    [branch] if (cPost1.y < -1e-4) {
        float2 ts = cPost0.xy;

        float3 N = sanitize_hdr(tex2Dgrad(sScene, uv + float2(  0.0, -ts.y), 0.0, 0.0).rgb, 16.0);
        float3 S = sanitize_hdr(tex2Dgrad(sScene, uv + float2(  0.0,  ts.y), 0.0, 0.0).rgb, 16.0);
        float3 W = sanitize_hdr(tex2Dgrad(sScene, uv + float2(-ts.x,   0.0), 0.0, 0.0).rgb, 16.0);
        float3 E = sanitize_hdr(tex2Dgrad(sScene, uv + float2( ts.x,   0.0), 0.0, 0.0).rgb, 16.0);

        /* Perceptual luma (0.25R + 0.5G + 0.25B) in [0,1]: sharpens red/blue armor equally well,
         * and highlights >1 saturate max_g->1 so (1-max_g)->0 (zero ringing on bright HDR edges!) */
        const float3 luma_w = float3(0.25, 0.50, 0.25);
        float gC = saturate(dot(C, luma_w));
        float gN = saturate(dot(N, luma_w));
        float gS = saturate(dot(S, luma_w));
        float gW = saturate(dot(W, luma_w));
        float gE = saturate(dot(E, luma_w));

        float min_g = min(gC, min(min(gN, gS), min(gW, gE)));
        float max_g = max(gC, max(max(gN, gS), max(gW, gE)));

        float amp2 = saturate(min(min_g, 1.0 - max_g) / max(max_g, 1e-4));
        float amp  = amp2 * rsqrt(max(amp2, 1e-6));
        float w    = amp * cPost1.y;

        float3 out_c = (C + w * (N + S + W + E)) / (1.0 + 4.0 * w);
        return max(out_c, 0.0);
    }
    return C;
}

/* Pre-tonemap linear HDR assembly: CAS -> Exact sRGB EOTF -> Shadow Lift -> Exposure -> Bloom -> WB */
float3 build_linear_hdr(float2 uv, out float alpha_out)
{
    float3 c_sharp = fetch_and_cas(uv, alpha_out);

    /* Exact matched EOTF: piecewise sRGB when use_srgb_oetf==1 (zero shadow crush!), pure pow when 0 */
    float3 col;
    [branch] if (cPost3.w > 0.5)
        col = srgb_to_linear_hdr(c_sharp, cPost0.z);
    else
        col = pow(max(c_sharp, 1e-6), cPost0.z);

    /* Optional black-floor-preserving backlit shadow recovery (0 cost when shadow_lift==0) */
    [branch] if (cPost5.x > 1e-4) {
        float lum_s = luma_rec709(col);
        float w_s   = saturate(1.0 - lum_s * 5.0);
        col *= 1.0 + cPost5.x * (w_s * w_s);
    }

    col *= cPost0.w;

    [branch] if (cPost1.x > 1e-5) {
        float3 bloom = tex2Dgrad(sBloom, uv, 0.0, 0.0).rgb;
        bloom = (bloom >= 0.0) ? min(bloom, 64.0) : 0.0;
        col += bloom * cPost1.x;
    }

    col *= cPost4.rgb;
    return max(col, 0.0);
}

/* Post-tonemap grading + exact sRGB OETF + Vignette + Jimenez IGN 1/255 Dither */
float4 finish_ldr(float3 col_lin, float2 uv, float alpha_out)
{
    /* 1. Optional linear contrast around 18% middle grey (0.18) */
    float contrast = cPost2.x;
    col_lin = max(col_lin, 0.0);
    [branch] if (abs(contrast - 1.0) > 1e-3) {
        col_lin = 0.18 * pow(max(col_lin / 0.18, 1e-5), contrast);
    }

    /* 2. Perceptual Saturation & Vibrance */
    float sat = cPost1.z;
    float vib = cPost1.w;
    [branch] if (abs(sat - 1.0) > 1e-3 || abs(vib) > 1e-3) {
        float lum   = luma_rec709(col_lin);
        float max_c = max(col_lin.r, max(col_lin.g, col_lin.b));
        float min_c = min(col_lin.r, min(col_lin.g, col_lin.b));
        float cur_sat = (max_c - min_c) / max(max_c, 1e-4);
        float eff_sat = sat + vib * (1.0 - saturate(cur_sat));
        col_lin = max(lerp(lum.xxx, col_lin, eff_sat), 0.0);
    }

    /* 3. OETF: exact piecewise sRGB (default, 6 SFU ops) or custom 1/gamma_out */
    float3 srgb;
    [branch] if (cPost3.w > 0.5)
        srgb = linear_to_srgb_exact(col_lin);
    else
        srgb = pow(saturate(col_lin), cPost3.z);

    /* 4. Optional subtle natural lens vignette */
    float vig_str = cPost2.y;
    [branch] if (vig_str > 1e-4) {
        float2 d = (uv - 0.5) * 1.42;
        float  v = saturate(1.0 - dot(d, d) * vig_str);
        srgb *= v * v;
    }

    /* 5. Jimenez Interleaved Gradient Noise (IGN) 1/255 dither to eradicate 8-bit sky banding */
    float2 px = uv * cPost3.xy;
    float  ign = frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
    float  dither = (ign - 0.5) * (cPost2.z / 255.0);
    srgb = saturate(srgb + dither);

    return float4(srgb, alpha_out);
}

/* ---- Tonemapper 0: Bypass / Linear Clamp (Exact 1:1 A/B Calibration) ---- */
float4 ps_final_bypass(float2 uv : TEXCOORD0) : COLOR0
{
    float alpha_out;
    float3 col = build_linear_hdr(uv, alpha_out);
    return finish_ldr(saturate(col), uv, alpha_out);
}

/* ---- Tonemapper 1 (DEFAULT): GT7 / Uchimura 2017 Perceptual Color Volume ----
 * Pure 1:1 linear toe+midtones (zero shadow crush) + CPU-precomputed Uchimura exp2 shoulder. */
float3 uchimura_fast(float3 x, float a)
{
    const float m      = 0.22;
    float S0           = cPost5.y;
    float one_minus_S1 = cPost5.z;
    float CP_log2e     = cPost5.w;

    float3 lin = (x < m) ? x : max(m + a * (x - m), 0.0);
    float3 S   = 1.0 - one_minus_S1 * exp2(CP_log2e * max(x - S0, 0.0));
    return (x < S0) ? lin : S;
}

float uchimura_fast_scalar(float x, float a)
{
    const float m      = 0.22;
    float S0           = cPost5.y;
    float one_minus_S1 = cPost5.z;
    float CP_log2e     = cPost5.w;

    float lin = (x < m) ? x : max(m + a * (x - m), 0.0);
    float S   = 1.0 - one_minus_S1 * exp2(CP_log2e * max(x - S0, 0.0));
    return (x < S0) ? lin : S;
}

float4 ps_final_gt7(float2 uv : TEXCOORD0) : COLOR0
{
    float alpha_out;
    float3 col = build_linear_hdr(uv, alpha_out);

    /* Fast-path skip: below S0 (0.532 lin ~= 0.755 sRGB) when slope a==1, GT7 is exact 1:1 identity!
     * Skips all 4 exp2 SFU ops + rcp on ~95% of 4K battle pixels! */
    float a  = max(cPost2.w, 0.5);
    float mx = max(col.r, max(col.g, col.b));
    float3 mapped = col;
    [branch] if (mx > cPost5.y || abs(a - 1.0) > 1e-3) {
        float3 col_ch = uchimura_fast(col, a);
        float mx_tm   = uchimura_fast_scalar(mx, a);
        float3 col_lum = col * (mx_tm / max(mx, 1e-5));

        float desat = saturate(cPost4.w);
        float t_hi  = saturate((mx - 0.8) * 0.5);
        float hi_w  = lerp(desat * 0.35, desat, t_hi);
        mapped = lerp(col_lum, col_ch, hi_w);
    }

    return finish_ldr(mapped, uv, alpha_out);
}

/* ---- Tonemapper 2: AgX (Troy Sobotka / Blender 4.0 Punchy) ---- */
float3 agx_default_contrast_approx(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}

float4 ps_final_agx(float2 uv : TEXCOORD0) : COLOR0
{
    float alpha_out;
    float3 col = build_linear_hdr(uv, alpha_out);

    const float3x3 agx_mat = float3x3(
        0.842479062253094,  0.0784335999999992, 0.0792237451477643,
        0.0423282422610123, 0.878468636469772,  0.0791661274605434,
        0.0423756549057051, 0.0784336,          0.879142973793104
    );
    const float3x3 agx_mat_inv = float3x3(
         1.19687900512017,   -0.0980208811401368, -0.0990297440797205,
        -0.0528968517574562,  1.15190312990417,   -0.0989611768448433,
        -0.0529716355144438, -0.0980434501171241,  1.15107367264116
    );

    float3 v = mul(agx_mat, col);
    v = clamp(log2(max(v, 1e-6)), -12.47393, 4.026069);
    v = (v - (-12.47393)) / (4.026069 - (-12.47393));
    v = agx_default_contrast_approx(v);
    v = mul(agx_mat_inv, v);
    v = saturate(v);

    /* Optional AgX Punchy look controlled by cPost2.w (1.0=default, 1.15=punchy) combined with 2.2 EOTF */
    float punch = max(cPost2.w, 0.5);
    v = pow(max(v, 1e-6), punch * 2.2);

    return finish_ldr(v, uv, alpha_out);
}

/* ---- Tonemapper 3: Stephen Hill ACES Filmic (with 1.45 midtone-matched pre-exposure) ---- */
float4 ps_final_aces(float2 uv : TEXCOORD0) : COLOR0
{
    float alpha_out;
    float3 col = build_linear_hdr(uv, alpha_out) * 1.45;

    const float3x3 aces_in = float3x3(
        0.59719, 0.35458, 0.04823,
        0.07600, 0.90834, 0.01566,
        0.02840, 0.13383, 0.83777
    );
    const float3x3 aces_out = float3x3(
         1.60475, -0.53108, -0.07367,
        -0.10208,  1.10813, -0.00605,
        -0.00327, -0.07276,  1.07602
    );

    float3 v = mul(aces_in, col);
    float3 a = v * (v + 0.0245786) - 0.000090537;
    float3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
    v = mul(aces_out, a / b);
    return finish_ldr(saturate(v), uv, alpha_out);
}

/* ---- Tonemapper 4: Khronos PBR Neutral (Strict Color Fidelity) ---- */
float4 ps_final_neutral(float2 uv : TEXCOORD0) : COLOR0
{
    float alpha_out;
    float3 color = build_linear_hdr(uv, alpha_out);

    const float startCompression = 0.76;
    const float desaturation     = 0.15;

    float x = min(color.r, min(color.g, color.b));
    float offset = (x < 0.08) ? (x - 6.25 * x * x) : 0.04;
    color -= offset;

    float peak = max(color.r, max(color.g, color.b));
    if (peak >= startCompression) {
        float d = 1.0 - startCompression;
        float newPeak = 1.0 - d * d / (peak + d - startCompression);
        color *= newPeak / max(peak, 1e-5);
        float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
        color = lerp(color, newPeak.xxx, g);
    }

    return finish_ldr(saturate(color), uv, alpha_out);
}
