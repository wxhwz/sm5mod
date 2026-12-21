/* ============================================================================
 * dlss_ipc.h - Fixed-Layout Cross-Bitness (x86 <-> x64) IPC Contract
 *
 * Shared directly (single source of truth) between:
 *   - 32-bit game DLL: src/gfx/upscale/dlss_client.c (MinGW32 C11)
 *   - 64-bit host exe: host64/dlss_host64.cpp        (MSVC x64 C++17)
 *
 * Zero pointer fields; all sizes & offsets explicitly fixed and static-asserted.
 * ============================================================================ */
#ifndef SM5_DLSS_IPC_H
#define SM5_DLSS_IPC_H

#include <stdint.h>
#include <stddef.h>

#define SM5_DLSS_IPC_MAGIC      0x32504C44u /* 'DLP2' */
#define SM5_DLSS_IPC_VERSION    6u
#define SM5_DLSS_RING_SLOTS     2u

/* Pipeline creation flags */
#define SM5_DLSS_CREATE_MV_DYN   (1u << 0) /* Shared R16G16B16A16_FLOAT T_mv_dyn (M1 dynamic velocity) */
#define SM5_DLSS_CREATE_HDR_FP16 (1u << 1) /* Shared R16G16B16A16_FLOAT T_color & T_out + NGX IsHDR|AutoExposure */

/* Commands sent from 32-bit client -> 64-bit host */
#define SM5_DLSS_CMD_NONE             0u
#define SM5_DLSS_CMD_INIT_DEVICE      1u /* Match adapter LUID, init D3D11 + NGX core */
#define SM5_DLSS_CMD_SETUP_PIPELINE   2u /* Create/recreate shared textures + NGX feature */
#define SM5_DLSS_CMD_RELEASE_PIPELINE 3u /* Release shared textures + NGX feature (pre-ResetEx / RT release) */
#define SM5_DLSS_CMD_RUN_FRAME        4u /* Run M0/M1 composite CS + NGX EvaluateFeature -> T_out */
#define SM5_DLSS_CMD_SHUTDOWN         5u /* Graceful exit */

/* PerfQuality values matching NVSDK_NGX_PerfQuality_Value */
#define SM5_DLSS_PQ_MAX_PERF          0u
#define SM5_DLSS_PQ_BALANCED          1u
#define SM5_DLSS_PQ_MAX_QUALITY       2u
#define SM5_DLSS_PQ_ULTRA_PERF        3u
#define SM5_DLSS_PQ_ULTRA_QUALITY     4u
#define SM5_DLSS_PQ_DLAA              5u

/* Per-frame flags */
#define SM5_DLSS_FF_RESET     (1u << 0)
#define SM5_DLSS_FF_DEPTH_OK  (1u << 1)
#define SM5_DLSS_FF_MV_ZERO   (1u << 2)
#define SM5_DLSS_FF_MV_NEG    (1u << 3)
#define SM5_DLSS_FF_DBG_MV    (1u << 4) /* Write M0/M1 MV heatmap into T_out instead of NGX */
#define SM5_DLSS_FF_DBG_DEPTH (1u << 5) /* Write unpacked R32F depth visual into T_out */
#define SM5_DLSS_FF_PROFILE   (1u << 6) /* Collect D3D11 GPU timestamps */
#define SM5_DLSS_FF_MV_DYN_OK (1u << 7) /* T_mv_dyn contains valid M1 dynamic velocity (z > 0.5) */
#define SM5_DLSS_FF_DBG_M1    (1u << 8) /* Write M1 dynamic mask + velocity viz into T_out */

typedef struct sm5_dlss_ipc_shm_s {
    /* Header (0x00..0x1F) */
    uint32_t magic;
    uint32_t version;
    uint32_t parent_pid;
    uint32_t cmd;
    int32_t  status;           /* 0 = OK, <0 = error or NGX failure code */
    uint32_t luid_low;
    int32_t  luid_high;
    uint32_t _pad0;

    /* Pipeline setup request (0x20..0x3F) */
    uint32_t render_w;
    uint32_t render_h;
    uint32_t display_w;
    uint32_t display_h;
    uint32_t perf_quality;     /* SM5_DLSS_PQ_* */
    uint32_t preset;           /* 0=default, 5=E, 6=F, 10=J, 11=K */
    uint32_t create_flags;     /* SM5_DLSS_CREATE_* */
    uint32_t _pad1;

    /* Host -> Client reverse-owned WDDM KMT 32-bit shared handles (0x40..0x6F, dual-slot ring) */
    uint32_t h_color[SM5_DLSS_RING_SLOTS];  /* BGRA8 or RGBA16F (SRV|RTV), renderW x renderH */
    uint32_t h_depth[SM5_DLSS_RING_SLOTS];  /* BGRA8 (SRV|RTV), 24-bit packed INTZ, renderW x renderH */
    uint32_t h_out[SM5_DLSS_RING_SLOTS];    /* BGRA8 or RGBA16F (SRV|RTV|UAV), displayW x displayH */
    uint32_t h_mv_dyn[SM5_DLSS_RING_SLOTS]; /* R16G16B16A16_FLOAT (M1 dynamic velocity) */
    uint32_t ngx_available;                 /* 1 if NGX SuperSampling available */
    uint32_t ngx_init_result;               /* Raw NVSDK_NGX_Result */
    uint32_t host_ready_flags;              /* Bit0=device ok, Bit1=ngx ok, Bit2=pipeline ok */
    uint32_t _pad2;

    /* Per-frame parameters (0x70..0x20F) */
    uint32_t frame_index;
    uint32_t sync_mode;        /* 1 = EventQuery (default & async host side), 0 = Flush-only */
    uint32_t frame_flags;      /* SM5_DLSS_FF_* */
    uint32_t slot;             /* 0 or 1 (dual-slot ring index) */
    float    jitter_x;         /* Passed directly to NGX Jitter.Offset.X (sign already applied) */
    float    jitter_y;         /* Passed directly to NGX Jitter.Offset.Y (sign already applied) */
    float    mv_scale_x;       /* Default 1.0f */
    float    mv_scale_y;       /* Default 1.0f */

    /* Exact unjittered camera matrices (row-vector) for 64-bit double M_reproj & M_sky */
    float    cur_view[16];     /* 64 B */
    float    cur_proj[16];     /* 64 B */
    float    cur_vp[16];       /* 64 B */
    float    prev_view[16];    /* 64 B */
    float    prev_proj[16];    /* 64 B */
    float    prev_vp[16];      /* 64 B */

    /* Host -> Client telemetry (0x210..0x21F) */
    uint32_t host_total_us;    /* Host wall time per frame (us) */
    uint32_t host_cs_gpu_us;   /* M0/M1 CS GPU time (us, when PROFILE set) */
    uint32_t host_ngx_gpu_us;  /* NGX Evaluate GPU time (us, when PROFILE set) */
    uint32_t ngx_eval_result;  /* Last EvaluateFeature NVSDK_NGX_Result */

    /* Diagnostics strings */
    char     adapter_name[128];
    char     last_msg[256];
} sm5_dlss_ipc_shm_t;

#ifdef __cplusplus
static_assert(offsetof(sm5_dlss_ipc_shm_t, h_color)       == 0x40,  "h_color offset");
static_assert(offsetof(sm5_dlss_ipc_shm_t, frame_index)   == 0x70,  "frame_index offset");
static_assert(offsetof(sm5_dlss_ipc_shm_t, cur_view)      == 0x90,  "cur_view offset");
static_assert(offsetof(sm5_dlss_ipc_shm_t, host_total_us) == 0x210, "host_total_us offset");
static_assert(sizeof(sm5_dlss_ipc_shm_t) <= 4096, "IPC fits in 4KB page");
#else
_Static_assert(offsetof(sm5_dlss_ipc_shm_t, h_color)       == 0x40,  "h_color offset");
_Static_assert(offsetof(sm5_dlss_ipc_shm_t, frame_index)   == 0x70,  "frame_index offset");
_Static_assert(offsetof(sm5_dlss_ipc_shm_t, cur_view)      == 0x90,  "cur_view offset");
_Static_assert(offsetof(sm5_dlss_ipc_shm_t, host_total_us) == 0x210, "host_total_us offset");
_Static_assert(sizeof(sm5_dlss_ipc_shm_t) <= 4096, "IPC fits in 4KB page");
#endif

#endif /* SM5_DLSS_IPC_H */
