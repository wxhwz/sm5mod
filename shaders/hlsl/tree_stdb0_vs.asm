// ============================================================================
// tree_stdb0_vs.asm - Patched STD-B0 / STD-B1 vs_2_0 (stock CRC 0xAF433FB7)
//
// Pure oPos.z depth push along -c13 (+CamForward) by c210.x world units for
// giant backdrop forest-wall billboards (n_vb == 1, max|bx| >= min_card_rad):
//   - When c210.x < 1.0 (normal fine trees/shrubs/grass) or r6.w < 1.0
//     (behind camera), output is bit-for-bit identical to vanilla.
//   - When c210.x >= 1.0 and r6.w >= 1.0, oPos.z is pushed deeper while
//     oPos.x/y/w, lighting, and atmospheric scattering stay unmodified.
// ============================================================================
    vs_2_0
    def c24, 1, 1.44269502, -1.5, 0
    dcl_position v0
    dcl_normal v1
    dcl_color v2
    dcl_texcoord v3
    dcl_psize v4
    mul r0.xyz, v4.y, c12
    mad r0.xyz, v4.x, c11, r0
    mad r0.xyz, v4.z, c13, r0
    dp4 r1.x, v0, c8
    dp4 r1.y, v0, c9
    dp4 r1.z, v0, c10
    add r0.xyz, r0, r1
    mov r0.w, v0.w
    dp4 r6.x, r0, c4
    dp4 r6.y, r0, c5
    dp4 r6.z, r0, c6
    dp4 r6.w, r0, c7
    mov r2.x, c210.x
    mad r1.xyz, -r2.x, c13, r0
    mov r1.w, r0.w
    dp4 r2.z, r1, c6
    dp4 r2.w, r1, c7
    max r2.w, r2.w, c24.x
    rcp r2.w, r2.w
    mul r2.z, r2.z, r2.w
    min r2.z, r2.z, c24.x
    mul r2.z, r2.z, r6.w
    sge r2.x, r2.x, c24.x
    sge r2.y, r6.w, c24.x
    mul r2.x, r2.x, r2.y
    add r2.z, r2.z, -r6.z
    mad r6.z, r2.x, r2.z, r6.z
    mov oPos, r6
    add r0.xyz, -r0, c19
    dp3 r0.w, r0, r0
    rsq r1.x, r0.w
    mul r0.w, r0.w, r1.x
    mad r1.yzw, r0.xxyz, r1.x, -c15.xxyz
    nrm r2.xyz, r1.yzww
    mul r1.yzw, v1.y, c12.xxyz
    mad r1.yzw, v1.x, c11.xxyz, r1
    mad r1.yzw, v1.z, c13.xxyz, r1
    dp3 r2.y, r1.yzww, r2
    mov r2.zw, c22.w
    dp3 r2.x, r1.yzww, -c15
    lit r2, r2
    mul r2.xzw, r2.z, c17.xyyz
    mul r3.xyz, r2.y, c17
    mad r4.xyz, r0, r1.x, -c14
    mul r0.xyz, r0, r1.x
    nrm r5.xyz, r4
    dp3 r4.y, r1.yzww, r5
    dp3 r4.x, r1.yzww, -c14
    mov r4.zw, c22.w
    lit r1, r4
    mad r1.xzw, c16.xyyz, r1.z, r2
    mad r2.xyz, c16, r1.y, r3
    mul oT2.xyz, r1.xzww, c22
    mul r1, v2, c20
    mov r2.w, c24.x
    mul r1, r2, r1
    mul r2.xyz, v2, c21
    mad oT1.xyz, c18, r2, r1
    mov oT1.w, r1.w
    mad r0.w, c23.x, r0.w, c23.y
    mul r1.xyz, r0.w, c2
    mul r1.xyz, r1, c24.y
    expp r2.x, r1.x
    expp r2.y, r1.y
    expp r2.z, r1.z
    min oT3.xyz, r2, c24.x
    dp3 r0.x, r0, c14
    mov r0.w, c0.w
    mad r0.y, r0.w, r0.x, c1.w
    mad r0.x, r0.x, r0.x, c24.x
    pow r1.x, r0.y, c24.z
    mul r0.xyz, r0.x, c0
    mad r0.xyz, c1, r1.x, r0
    add oT4.xyz, r0, c3
    mov oT0.xy, v3
