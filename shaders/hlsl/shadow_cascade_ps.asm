; ============================================================================
; shadow_cascade_ps.asm - Dual-Cascade Shadow Receiver Pixel Shaders
;
; Precompiled offline by tools/compile_shaders.py into
; shaders/compiled/shadow_cascade_shaders.h (zero runtime d3dx9 dependency).
;
; Runtime constant registers uploaded by shadow_cascade.c (c19..c24):
;   c19..c22 : transposed T = inv(M_far_uv) * M_near_uv
;   c23      : (1 / near_size, 1 / near_size, 0, 0)
;   c24      : (-0.5, 0.48, 12.5, near_size)
; Near shadow map sampler is fixed at s7.
; ============================================================================

; === SHADER: k_shcas_ps_c363_far_fog ===
; CRC 0xC363FD27 - Stock 4-tap Far PCF + atmospheric fog (CascadeEnable=0, ShadowFog=1)
    ps_2_0
    def c0, 0, 1, -0, -1
    def c1, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_pp t2.xyz
    dcl_pp t3.xyz
    dcl_2d s0
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov r0.w, c1.x
    mad_pp r1.x, r0.x, c27.z, r0.w
    mad_pp r1.y, r0.y, c27.w, r0.w
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c27, r0
    mov_sat r0.z, r0.z
    mov_pp r2.y, r0.y
    add_pp r3.xy, r0, c27
    mov_pp r2.x, r3.x
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s0
    texld r3, r3, s0
    texld r4, r4, s0
    texld r5, r0, s0
    dp3 r2.w, r2, c1.wzyx
    dp3 r2.y, r4, c1.wzyx
    dp3 r2.x, r5, c1.wzyx
    dp3 r2.z, r3, c1.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c0.x, c0.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r2.x, r1.y, r7.y, r7.x
    dp4_sat_pp r0.x, c2, t1
    mul_pp r0.x, r2.x, r0.x
    mul_pp r0.w, r0.x, c3.w
    mov_pp r1.xyz, t3
    mad_pp r0.xyz, t2, c3, r1
    mov_pp oC0, r0

; === SHADER: k_shcas_ps_c363_dual_fog ===
; CRC 0xC363FD27 - Dual-cascade 4-tap Near + 4-tap Far + atmospheric fog
    ps_2_0
    def c0, 0, 1, -0, -1
    def c1, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_pp t2.xyz
    dcl_pp t3.xyz
    dcl_2d s0
    dcl_2d s7
    dp4 r4.x, t1, c19
    dp4 r4.y, t1, c20
    dp4 r4.z, t1, c21
    dp4 r4.w, t1, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    dp3 r2.w, r2, c1.wzyx
    dp3 r2.y, r4, c1.wzyx
    dp3 r2.x, r5, c1.wzyx
    dp3 r2.z, r3, c1.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c0.x, c0.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov r0.w, c1.x
    mad_pp r1.x, r0.x, c27.z, r0.w
    mad_pp r1.y, r0.y, c27.w, r0.w
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c27, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c27
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s0
    texld r3, r3, s0
    texld r4, r4, s0
    texld r5, r0, s0
    dp3 r2.w, r2, c1.wzyx
    dp3 r2.y, r4, c1.wzyx
    dp3 r2.x, r5, c1.wzyx
    dp3 r2.z, r3, c1.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c0.x, c0.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r2.x, r1.y, r7.y, r7.x
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c2, t1
    mul_pp r0.x, r7.x, r0.x
    mul_pp r0.w, r0.x, c3.w
    mov_pp r1.xyz, t3
    mad_pp r0.xyz, t2, c3, r1
    mov_pp oC0, r0

; === SHADER: k_shcas_ps_c363_dual_nofog ===
; CRC 0xC363FD27 - Dual-cascade 4-tap Near + 4-tap Far (no fog)
    ps_2_0
    def c0, 0, 1, -0, -1
    def c1, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_2d s0
    dcl_2d s7
    dp4 r4.x, t1, c19
    dp4 r4.y, t1, c20
    dp4 r4.z, t1, c21
    dp4 r4.w, t1, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    dp3 r2.w, r2, c1.wzyx
    dp3 r2.y, r4, c1.wzyx
    dp3 r2.x, r5, c1.wzyx
    dp3 r2.z, r3, c1.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c0.x, c0.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov r0.w, c1.x
    mad_pp r1.x, r0.x, c27.z, r0.w
    mad_pp r1.y, r0.y, c27.w, r0.w
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c27, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c27
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s0
    texld r3, r3, s0
    texld r4, r4, s0
    texld r5, r0, s0
    dp3 r2.w, r2, c1.wzyx
    dp3 r2.y, r4, c1.wzyx
    dp3 r2.x, r5, c1.wzyx
    dp3 r2.z, r3, c1.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c0.x, c0.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r2.x, r1.y, r7.y, r7.x
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c2, t1
    mul_pp r0.x, r7.x, r0.x
    mul_pp r0.w, r0.x, c3.w
    mov_pp r0.xyz, c3
    mov_pp oC0, r0

; === SHADER: k_shcas_ps_9fb4_dual ===
; CRC 0x9FB4F212 - Lit textured (4-tap Near + 1-tap Far)
    ps_2_0
    def c1, 0, 1, -0, -1
    def c3, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_pp t2
    dcl_pp t3.xyz
    dcl_pp t4.xyz
    dcl_pp t5.xyz
    dcl_pp t6.xyz
    dcl_pp t7.xyz
    dcl_pp t0.xy
    dcl_2d s0
    dcl_2d s1
    dcl_2d s7
    dp4 r4.x, t1, c19
    dp4 r4.y, t1, c20
    dp4 r4.z, t1, c21
    dp4 r4.w, t1, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    texld_pp r6, t0, s0
    dp3 r2.w, r2, c3.wzyx
    dp3 r2.y, r4, c3.wzyx
    dp3 r2.x, r5, c3.wzyx
    dp3 r2.z, r3, c3.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c1.x, c1.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov_sat r0.z, r0.z
    texld r2, r0, s1
    dp3 r2.x, r2, c3.wzyx
    add r0.x, -r0.z, r2.x
    cmp_pp r2.x, r0.x, c1.x, c1.y
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c0, t1
    mad_pp r0.x, r7.x, -r0.x, c1.y
    mov_pp r1.xyz, t5
    mad_pp r0.yzw, r1.wzyx, r0.x, t3.wzyx
    mov_pp r1.xyz, t2
    mad_pp r1.xyz, t4, r0.x, r1
    mov_pp r1.w, t2.w
    mad_sat_pp r2.w, r6.w, c26.y, c26.z
    mov_pp r2.xyz, r6
    mad_sat_pp r0.x, r6.w, c26.w, c26.x
    mul_pp r1, r1, r2
    mad_pp r0.xyz, r0.wzyx, r0.x, r1
    add_pp r0.xyz, r0, -t7
    mov_pp r2.xyz, t7
    mad_pp r1.xyz, t6, r0, r2
    mov_pp oC0, r1

; === SHADER: k_shcas_ps_d796_dual ===
; CRC 0xD796AC6C - Lit textured B (4-tap Near + 1-tap Far)
    ps_2_0
    def c3, 0, 1, -0, -1
    def c4, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_pp t2
    dcl_pp t3.xyz
    dcl_pp t4.xyz
    dcl_pp t5.xyz
    dcl_pp t6.xyz
    dcl_pp t7.xyz
    dcl_pp t0.xy
    dcl_2d s0
    dcl_2d s1
    dcl_2d s7
    dp4 r4.x, t1, c19
    dp4 r4.y, t1, c20
    dp4 r4.z, t1, c21
    dp4 r4.w, t1, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    texld_pp r6, t0, s0
    dp3 r2.w, r2, c4.wzyx
    dp3 r2.y, r4, c4.wzyx
    dp3 r2.x, r5, c4.wzyx
    dp3 r2.z, r3, c4.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c3.x, c3.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov_sat r0.z, r0.z
    texld r2, r0, s1
    dp3 r2.x, r2, c4.wzyx
    add r0.x, -r0.z, r2.x
    cmp_pp r2.x, r0.x, c3.x, c3.y
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c2, t1
    mad_pp r0.x, r7.x, -r0.x, c3.y
    mov_pp r1.xyz, t5
    mad_pp r0.yzw, r1.wzyx, r0.x, t3.wzyx
    mov_pp r1.xyz, t2
    mad_pp r1.xyz, t4, r0.x, r1
    mov_pp r1.w, t2.w
    mad_sat_pp r2.w, r6.w, c0.y, c0.z
    mov_pp r2.xyz, r6
    mad_sat_pp r0.x, r6.w, c0.w, c0.x
    mul_pp r1, r1, r2
    mad_pp r0.xyz, r0.wzyx, r0.x, r1
    add_pp r0.xyz, r0, -t7
    mov_pp r2.xyz, t7
    mad_pp r1.xyz, t6, r0, r2
    mov_pp oC0, r1

; === SHADER: k_shcas_ps_e6b8_dual ===
; CRC 0xE6B834AB - nStageNum lit (4-tap Near + 1-tap Far)
    ps_2_0
    def c4, 0, 1, -0, -1
    def c5, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t1
    dcl_pp t2
    dcl_pp t3.xyz
    dcl_pp t4.xyz
    dcl_pp t5.xyz
    dcl_pp t6.xyz
    dcl_pp t7.xyz
    dcl_pp t0.xy
    dcl_2d s0
    dcl_2d s1
    dcl_2d s7
    dp4 r4.x, t1, c19
    dp4 r4.y, t1, c20
    dp4 r4.z, t1, c21
    dp4 r4.w, t1, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    texld_pp r6, t0, s0
    dp3 r2.w, r2, c5.wzyx
    dp3 r2.y, r4, c5.wzyx
    dp3 r2.x, r5, c5.wzyx
    dp3 r2.z, r3, c5.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c4.x, c4.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t1.w
    mul r0.xyz, r0.w, t1
    mov_sat r0.z, r0.z
    texld r2, r0, s1
    dp3 r2.x, r2, c5.wzyx
    add r0.x, -r0.z, r2.x
    cmp_pp r2.x, r0.x, c4.x, c4.y
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c3, t1
    mad_pp r0.x, r7.x, -r0.x, c4.y
    mov_pp r1.xyz, t2
    mad_pp r1.xyz, t4, r0.x, r1
    mov_pp r2.xyz, t5
    mad_pp r0.xyz, r2, r0.x, t3
    mad_sat_pp r1.w, r6.w, c1.w, c1.x
    mul_pp r2.xyz, r0, r1.w
    mov r0.w, c5.x
    add r0.w, -r0.w, -c0.x
    cmp_pp r0.xyz, r0.w, r0, r2
    mad_sat_pp r6.w, r6.w, c1.y, c1.z
    cmp_pp r2, r0.w, c4.y, r6
    mad_pp r0.xyz, r1, r2, r0
    add_pp r0.xyz, r0, -t7
    mov_pp r1.xyz, t7
    mad_pp r0.xyz, t6, r0, r1
    mov_pp r1.x, t2.w
    mul_pp r0.w, r2.w, r1.x
    mov_pp oC0, r0

; === SHADER: k_shcas_ps_d672_dual ===
; CRC 0xD672DDB7 - Untextured lit (4-tap Near + 1-tap Far)
    ps_2_0
    def c2, 0, 1, -0, -1
    def c3, -0.5, 1.52587891e-005, 0.00389099121, 0.99609375
    dcl t0
    dcl_pp t1
    dcl_pp t2.xyz
    dcl_pp t3.xyz
    dcl_pp t4.xyz
    dcl_pp t5.xyz
    dcl_pp t6.xyz
    dcl_2d s0
    dcl_2d s7
    dp4 r4.x, t0, c19
    dp4 r4.y, t0, c20
    dp4 r4.z, t0, c21
    dp4 r4.w, t0, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r0.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r0, c23
    mov_pp r2.x, r3.x
    mov_pp r2.y, r0.y
    mov_pp r4.x, r0.x
    mov_pp r4.y, r3.y
    texld r2, r2, s7
    texld r3, r3, s7
    texld r4, r4, s7
    texld r5, r0, s7
    dp3 r2.w, r2, c3.wzyx
    dp3 r2.y, r4, c3.wzyx
    dp3 r2.x, r5, c3.wzyx
    dp3 r2.z, r3, c3.wzyx
    add r0, -r0.z, r2
    cmp_pp r0, r0, c2.x, c2.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.w, t0.w
    mul r0.xyz, r0.w, t0
    mov_sat r0.z, r0.z
    texld r2, r0, s0
    dp3 r2.x, r2, c3.wzyx
    add r0.x, -r0.z, r2.x
    cmp_pp r2.x, r0.x, c2.x, c2.y
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c1, t0
    mad_pp r0.x, r7.x, -r0.x, c2.y
    mov_pp r1.xyz, t1
    mad_pp r1.xyz, t3, r0.x, r1
    mov_pp r2.xyz, t4
    mad_pp r0.xyz, r2, r0.x, t2
    mov_pp r1.w, t1.w
    mov_pp r0.w, c2.x
    add_pp r0, r1, r0
    add_pp r1.xyz, r0, -t6
    mov_pp r2.xyz, t6
    mad_pp r0.xyz, t5, r1, r2
    mov_pp oC0, r0

; === SHADER: k_shcas_ps_53a4_dual ===
; CRC 0x53A40F31 - Water ps_3_0 (4-tap Near + 4-tap Far)
    ps_3_0
    def c17, -1, 1, 0, -0.5
    def c18, 0.99609375, 0.00389099121, 1.52587891e-005, 0
    dcl_color_pp v0
    dcl_texcoord2 v1.xyz
    dcl_texcoord4_pp v2
    dcl_texcoord5 v3.xyz
    dcl_texcoord7_pp v4.xyz
    dcl_texcoord3_pp v5.xyz
    dcl_color1_pp v6.xyz
    dcl_texcoord1 v7
    dcl_2d s0
    dcl_2d s1
    dcl_2d s3
    dcl_2d s4
    dcl_2d s7
    dp4 r4.x, v7, c19
    dp4 r4.y, v7, c20
    dp4 r4.z, v7, c21
    dp4 r4.w, v7, c22
    rcp r0.w, r4.w
    mul r0.xyz, r0.w, r4
    add r5.xyz, r0, c24.x
    max r5.xyz, r5, -r5
    max r5.x, r5.x, r5.y
    max r5.x, r5.x, r5.z
    add r5.x, -r5.x, c24.y
    mul_sat r8.w, r5.x, c24.z
    mad_pp r1.xy, r0, c24.w, c24.x
    frc_pp r1.xy, r1
    mad_pp r2.xy, r1, -c23, r0
    mov_sat r0.z, r0.z
    add_pp r3.xy, r2, c23
    mov_pp r2.w, r3.x
    mov_pp r2.z, c17.z
    texldl r4, r2.wyzz, s7
    dp3 r4.w, r4, c18
    texldl r5, r2.xyzz, s7
    mov_pp r3.zw, r2.xyxz
    dp3 r4.x, r5, c18
    texldl r2, r3.zyww, s7
    texldl r3, r3.xyww, s7
    dp3 r4.y, r2, c18
    dp3 r4.z, r3, c18
    add r0, -r0.z, r4
    cmp_pp r0, r0, c17.z, c17.y
    lrp_pp r7.xy, r1.x, r0.wzyx, r0
    lrp_pp r8.x, r1.y, r7.y, r7.x
    rcp r0.x, v7.w
    mul r0.xyz, r0.x, v7.zxyw
    mov_sat r0.x, r0.x
    mov r1.yw, c17
    mad_pp r1.xz, r0.yyzw, c8.zyww, r1.w
    frc_pp r1.xz, r1
    mad_pp r2.xy, r1.xzzw, -c8, r0.yzzw
    add_pp r3.xy, r2, c8
    mov_pp r2.w, r3.x
    mov_pp r2.z, c17.z
    texldl r4, r2.wyzz, s0
    dp3 r4.w, r4, c18
    texldl r5, r2.xyzz, s0
    mov_pp r3.zw, r2.xyxz
    dp3 r4.x, r5, c18
    texldl r2, r3.zyww, s0
    texldl r3, r3.xyww, s0
    dp3 r4.y, r2, c18
    dp3 r4.z, r3, c18
    add r0, -r0.x, r4
    cmp_pp r2.xy, r0, -c17.z, -c17.y
    cmp_pp r0, r0, c17.z, c17.y
    add_pp r0.zw, r2.xyxy, r0.xywz
    mad_pp r0.xy, r1.x, r0.zwzw, r0
    lrp_pp r2.x, r1.z, r0.y, r0.x
    lrp_pp r7.x, r8.w, r8.x, r2.x
    dp4_sat_pp r0.x, c9, v7
    mad_pp r0.x, r7.x, -r0.x, c17.y
    texld_pp r2, v2, s3
    texld_pp r3, v2.zwzw, s4
    add_pp r0.yzw, r2.xxzy, r3.xxzy
    add_pp r0.yzw, r0, c17.x
    nrm_pp r2.xyz, r0.yzww
    mad_pp r0.yzw, v4.xzzx, c17.xyzx, c17.xzyz
    mul_pp r0.yzw, r2.xxyx, r0
    mad_pp r0.yzw, r2.z, v4.xxyz, r0
    dp3_pp r1.x, r0.yzww, -c3
    cmp_pp r1.x, r1.x, c17.y, c17.z
    nrm_pp r2.xyz, v1
    dp3_pp r1.z, r2, r0.yzww
    add r1.w, r1.z, r1.z
    add_sat r1.z, -r1.z, c17.y
    mad_pp r2.xzw, r1.w, r0.yyzw, -r2.xyyz
    dp3_pp r0.y, r0.yzww, -c4
    mov_sat_pp r0.z, r2.y
    dp3_sat_pp r0.w, r2.xzww, -c3
    pow_pp r1.w, r0.w, c7.w
    mul_pp r0.w, r1.x, r1.w
    mul_pp r3.xyz, r0.w, c5
    cmp_pp r0.y, r0.y, c17.y, c17.z
    dp3_sat_pp r0.w, r2.xzww, -c4
    pow_pp r1.x, r0.w, c7.w
    mul_pp r0.y, r0.y, r1.x
    mul_pp r4.xyz, r0.y, c6
    mad_pp r0.xyw, r3.xyzz, r0.x, r4.xyzz
    mul_pp r0.xyw, r0, c7.xyzz
    dp3 r3.x, r2.xzww, c0
    dp3 r3.y, r2.xzww, c1
    dp3 r3.z, r2.xzww, c2
    mul r1.x, c16.x, v3.z
    mad r2, r1.x, r3.xyzz, v3.xyzz
    texldp_pp r2, r2, s1
    mul r1.x, r1.z, r1.z
    mul r1.x, r1.x, r1.x
    mul_pp r1.x, r1.z, r1.x
    mov r3, c15
    mad_pp r3, r1.x, r3, c14
    mul_pp r3, r3, v0
    mul_pp r1.xzw, r2.xyyz, r3.xyyz
    mad_pp r0.xyw, r0, v0.x, r1.xzzw
    rcp r1.x, r0.z
    mad r0.z, r0.z, c13.w, r1.y
    add r1.x, r1.x, c13.w
    mul r1.xyz, r1.x, c13
    mul r1.xyz, r1, v0.x
    exp_pp r2.xw, r1.x
    exp_pp r2.y, r1.y
    exp_pp r2.z, r1.z
    mad_pp r1, r2, -r3.xyzx, r2
    rcp_pp r0.z, r0.z
    mov r2, c10
    mad_pp r4, r0.z, r2, c11
    mad_pp r2, r0.z, r2, c12
    mad_pp r3, r4, -r3, r4
    mad_pp r1, r2, r1, r3
    add_pp r0.xyz, r0.xyww, r1
    mov_pp oC0.w, r1.w
    add_pp r0.xyz, r0, -v6
    mov_pp r1.xyz, v6
    mad_pp oC0.xyz, v5, r0, r1
