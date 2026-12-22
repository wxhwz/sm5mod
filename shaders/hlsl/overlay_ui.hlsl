/* overlay_ui.hlsl - Unified SM3.0 SDF & Glyph UI Overlay Shaders
 *
 * Compiled offline via fxc.exe /O3 (tools/compile_shaders.py --target overlay)
 * -> shaders/compiled/overlay_ui_shaders.h (zero runtime d3dx9 dependency).
 *
 * Features:
 *   - Built-in D3D9 -0.5 half-pixel center compensation in VS so integer
 *     pixel coordinates map cleanly to pixel edges and GDI glyph texels align
 *     1:1 without subpixel blur.
 *   - Single unified PS supporting 4 modes (no shader switches within a frame):
 *       mode 0: Anti-aliased SDF rounded rectangle + optional Porter-Duff border
 *               + per-vertex linear gradient fill
 *       mode 1: Smooth SDF drop shadow / outer glow
 *       mode 2: GDI D3DFMT_A8 font atlas glyph (.a channel coverage)
 *       mode 3: General RGBA texture quad tinted by col_fill
 */

float4    cScreen : register(c0); /* (2.0 / bb_w, 2.0 / bb_h, 0.0, 0.0) */
sampler2D sAtlas  : register(s0);

struct VS_IN {
    float2 pos        : POSITION;   /* Screen pixel coordinates */
    float2 uv         : TEXCOORD0;  /* Local px from rect center (mode 0/1) or atlas UV (mode 2/3) */
    float4 rect_info  : TEXCOORD1;  /* (half_w, half_h, radius, border_px_or_blur_px) */
    float4 col_fill   : COLOR0;     /* Fill / glyph color (RGBA) */
    float4 col_border : COLOR1;     /* Border color (RGBA) */
    float2 mode_param : TEXCOORD2;  /* x = mode (0/1/2/3), y = aa_feather (default 0.5) */
};

struct VS_OUT {
    float4 pos        : POSITION;
    float2 uv         : TEXCOORD0;
    float4 rect_info  : TEXCOORD1;
    float4 col_fill   : COLOR0;
    float4 col_border : COLOR1;
    float2 mode_param : TEXCOORD2;
};

VS_OUT vs_overlay_ui(VS_IN i)
{
    VS_OUT o;
    /* D3D9 half-pixel offset compensation: pixel (x, y) center is at (x, y),
     * so shifting geometry by -0.5 aligns integer coords to pixel boundaries
     * and maps [0..1] UVs 1:1 onto texel centers. */
    float2 p = i.pos - 0.5;
    o.pos        = float4(p.x * cScreen.x - 1.0, 1.0 - p.y * cScreen.y, 0.0, 1.0);
    o.uv         = i.uv;
    o.rect_info  = i.rect_info;
    o.col_fill   = i.col_fill;
    o.col_border = i.col_border;
    o.mode_param = i.mode_param;
    return o;
}

float sd_round_box(float2 p, float2 half_ext, float radius)
{
    float r = min(radius, min(half_ext.x, half_ext.y));
    float2 q = abs(p) - (half_ext - r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float4 ps_overlay_ui(VS_OUT i) : COLOR0
{
    float mode = i.mode_param.x;

    if (mode < 0.5) {
        /* Mode 0: SDF rounded rectangle + optional Porter-Duff border */
        float2 half_ext = max(i.rect_info.xy, 0.001);
        float  radius   = max(i.rect_info.z, 0.0);
        float  border   = max(i.rect_info.w, 0.0);
        float  aa       = max(i.mode_param.y, 0.5);

        float d       = sd_round_box(i.uv, half_ext, radius);
        float outer_a = saturate((aa - d) / (2.0 * aa));

        float4 fill = i.col_fill;
        if (border > 0.001 && i.col_border.a > 0.001) {
            float d_in    = d + border;
            float inner_a = saturate((aa - d_in) / (2.0 * aa));
            float b_a     = i.col_border.a * (1.0 - inner_a);
            float f_a     = fill.a * (1.0 - b_a);
            float out_a   = b_a + f_a;
            float3 out_c  = (i.col_border.rgb * b_a + fill.rgb * f_a) / max(out_a, 1e-5);
            return float4(out_c, out_a * outer_a);
        }
        return float4(fill.rgb, fill.a * outer_a);
    }

    if (mode < 1.5) {
        /* Mode 1: Smooth SDF drop shadow / outer glow */
        float2 half_ext = max(i.rect_info.xy, 0.001);
        float  radius   = max(i.rect_info.z, 0.0);
        float  blur     = max(i.rect_info.w, 1.0);

        float d = sd_round_box(i.uv, half_ext, radius);
        float t = saturate(1.0 - (d + blur * 0.25) / (blur * 1.25));
        float shadow_a = t * t * (3.0 - 2.0 * t);
        return float4(i.col_fill.rgb, i.col_fill.a * shadow_a);
    }

    if (mode < 2.5) {
        /* Mode 2: GDI D3DFMT_A8 font glyph (coverage stored in .a channel) */
        float cov = tex2Dlod(sAtlas, float4(i.uv, 0.0, 0.0)).a;
        return float4(i.col_fill.rgb, i.col_fill.a * cov);
    }

    /* Mode 3: General RGBA texture quad */
    float4 tex = tex2Dlod(sAtlas, float4(i.uv, 0.0, 0.0));
    return tex * i.col_fill;
}
