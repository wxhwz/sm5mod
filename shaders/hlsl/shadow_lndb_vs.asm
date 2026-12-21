; ============================================================================
; shadow_lndb_vs.asm - Terrain Shadow Overlay (LNDB) Vertex Shader (vs_2_0)
; Stock CRC: 0x94E6E33F
;
; Extends stock LandscapeBlendShadow.g1s VS with exact atmospheric scattering
; and fog output using c200..c209:
;   oT2.xyz = ext^8  (preserves vanilla c3 shadow tint near camera)
;   oT3.xyz = (1 - ext) * inscatter (hands off cleanly at mid/far distances)
; ============================================================================
    vs_2_0
    def c0, 16, 0.0625, 0.25, 4
    def c1, 64, 256, 127, 1
    def c2, 1.44269502, -1.5, 0, 1
    def c3, 0.0001, 0, 0, 0
    dcl_position v0
    dcl_texcoord1 v1
    mul r0.xyz, v0.wzyw, c0
    frc r1.xy, r0.yzzw
    add r1.zw, r0.xyyz, -r1.xyxy
    slt r1.xy, -r1, r1
    slt r0.yz, r0, -r0
    mad r0.yz, r0, r1.xxyw, r1.xzww
    add r0.x, r0.x, r0.y
    dp4 r0.w, v1, c162
    add r0.w, r0.x, -r0.w
    add r0.w, r0.w, c1.z
    lrp r1.x, c163.x, r0.x, r0.w
    mul r1.y, r1.x, c160.x
    mad r0.xy, r0.yzzw, -c0.xwzw, v0.zyzw
    mul r0.xy, r0, c1
    add r0.x, r0.z, r0.x
    add r0.y, r0.y, v0.x
    mul r1.xz, r0.yyxw, c161.x
    mov r1.w, c1.w
    dp4 r0.x, r1, c7
    dp4 r0.y, r1, c8
    dp4 r0.z, r1, c9
    dp4 r0.w, r1, c10
    dp4 oT1.x, r0, c11
    dp4 oT1.y, r0, c12
    dp4 oT1.z, r0, c13
    dp4 oT1.w, r0, c14
    mov oPos, r0
    dp4 r2.x, r1, c200
    dp4 r2.y, r1, c201
    dp4 r2.z, r1, c202
    add r0.xyz, -r2, c203
    dp3 r2.w, r0, r0
    max r2.w, r2.w, c3.x
    rsq r3.x, r2.w
    mul r0.xyz, r0, r3.x
    mul r3.y, r2.w, r3.x
    lrp r4.w, c205.w, r2.w, r3.y
    mad r3.w, c205.x, r4.w, c205.y
    mul r4.xyz, r3.w, c208
    mul r4.xyz, r4, c2.x
    expp r5.x, r4.x
    expp r5.y, r4.y
    expp r5.z, r4.z
    min r5.xyz, r5, c2.w
    max r5.xyz, r5, c2.z
    max r3.w, r3.w, c2.z
    min r3.w, r3.w, c2.w
    lrp r4.xyz, c205.z, r3.w, r5
    mul r5.xyz, r4, r4
    mul r5.xyz, r5, r5
    mul oT2.xyz, r5, r5
    dp3 r0.x, r0, c204
    mov r3.w, c206.w
    mad r0.y, r3.w, r0.x, c207.w
    max r0.y, r0.y, c3.x
    mad r0.x, r0.x, r0.x, c2.w
    pow r3.x, r0.y, c2.y
    mul r0.xyz, r0.x, c206
    mad r0.xyz, c207, r3.x, r0
    add r0.xyz, r0, c209
    add r4.xyz, -r4, c2.w
    mul oT3.xyz, r4, r0
