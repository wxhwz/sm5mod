// ============================================================================
// video_yuv.hlsl - Planar YUV420P (L8 Y/U/V) -> RGB PS 2.0 Shader
// Compiled offline with fxc /T ps_2_0 -> shaders/compiled/video_yuv_shader.h
// ============================================================================
sampler2D sY : register(s0);
sampler2D sU : register(s1);
sampler2D sV : register(s2);

float4 cR : register(c0);
float4 cG : register(c1);
float4 cB : register(c2);

float4 main(float2 uv : TEXCOORD0) : COLOR0
{
    float4 yuv1 = float4(
        tex2D(sY, uv).r,
        tex2D(sU, uv).r,
        tex2D(sV, uv).r,
        1.0
    );
    return float4(
        saturate(dot(yuv1, cR)),
        saturate(dot(yuv1, cG)),
        saturate(dot(yuv1, cB)),
        1.0
    );
}
