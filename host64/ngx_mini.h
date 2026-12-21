#pragma once
/* ============================================================================
 * ngx_mini.h - Production ABI-Verified Dynamic Loader for NVIDIA NGX (_nvngx.dll)
 *              on x64 D3D11
 *
 * Verified against DriverStore _nvngx.dll disassembly:
 *   - _nvngx.dll exports NVSDK_NGX_D3D11_Init_ProjectID with
 *     (InSDKVersion, InFeatureInfo) in that exact order.
 *   - Must be compiled with MSVC x64 so NVSDK_NGX_Parameter overloaded virtual
 *     method vtable slots match _nvngx.dll 100%.
 * ============================================================================ */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <wchar.h>

typedef uint32_t NVSDK_NGX_Result;

#define NVSDK_NGX_Result_Success                        0x00000001u
#define NVSDK_NGX_Result_Fail                           0xBAD00000u
#define NVSDK_NGX_Result_FAIL_FeatureNotSupported       0xBAD00001u
#define NVSDK_NGX_Result_FAIL_PlatformError             0xBAD00002u
#define NVSDK_NGX_Result_FAIL_FeatureAlreadyExists      0xBAD00003u
#define NVSDK_NGX_Result_FAIL_FeatureNotFound           0xBAD00004u
#define NVSDK_NGX_Result_FAIL_InvalidParameter          0xBAD00005u
#define NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall     0xBAD00006u
#define NVSDK_NGX_Result_FAIL_NotInitialized            0xBAD00007u
#define NVSDK_NGX_Result_FAIL_UnsupportedInputFormat    0xBAD00008u
#define NVSDK_NGX_Result_FAIL_RWFlagMissing             0xBAD00009u
#define NVSDK_NGX_Result_FAIL_MissingInput              0xBAD0000Au
#define NVSDK_NGX_Result_FAIL_UnableToInitializeFeature 0xBAD0000Bu
#define NVSDK_NGX_Result_FAIL_OutOfDate                 0xBAD0000Cu
#define NVSDK_NGX_Result_FAIL_OutOfGPUMemory            0xBAD0000Du
#define NVSDK_NGX_Result_FAIL_UnsupportedFormat         0xBAD0000Eu
#define NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath 0xBAD0000Fu
#define NVSDK_NGX_Result_FAIL_UnsupportedParameter      0xBAD00010u
#define NVSDK_NGX_Result_FAIL_Denied                    0xBAD00011u
#define NVSDK_NGX_Result_FAIL_NotImplemented            0xBAD00012u

static inline bool NVSDK_NGX_SUCCEEDED(NVSDK_NGX_Result r) {
    return (r & 0xFFF00000u) != 0xBAD00000u;
}
static inline bool NVSDK_NGX_FAILED(NVSDK_NGX_Result r) {
    return (r & 0xFFF00000u) == 0xBAD00000u;
}

static inline const char *ngx_result_str(NVSDK_NGX_Result r) {
    switch (r) {
        case NVSDK_NGX_Result_Success:                        return "Success";
        case NVSDK_NGX_Result_Fail:                           return "Fail";
        case NVSDK_NGX_Result_FAIL_FeatureNotSupported:       return "FAIL_FeatureNotSupported";
        case NVSDK_NGX_Result_FAIL_PlatformError:             return "FAIL_PlatformError";
        case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists:      return "FAIL_FeatureAlreadyExists";
        case NVSDK_NGX_Result_FAIL_FeatureNotFound:           return "FAIL_FeatureNotFound";
        case NVSDK_NGX_Result_FAIL_InvalidParameter:          return "FAIL_InvalidParameter";
        case NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall:     return "FAIL_ScratchBufferTooSmall";
        case NVSDK_NGX_Result_FAIL_NotInitialized:            return "FAIL_NotInitialized";
        case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat:    return "FAIL_UnsupportedInputFormat";
        case NVSDK_NGX_Result_FAIL_RWFlagMissing:             return "FAIL_RWFlagMissing";
        case NVSDK_NGX_Result_FAIL_MissingInput:              return "FAIL_MissingInput";
        case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "FAIL_UnableToInitializeFeature";
        case NVSDK_NGX_Result_FAIL_OutOfDate:                 return "FAIL_OutOfDate";
        case NVSDK_NGX_Result_FAIL_OutOfGPUMemory:            return "FAIL_OutOfGPUMemory";
        case NVSDK_NGX_Result_FAIL_UnsupportedFormat:         return "FAIL_UnsupportedFormat";
        case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath:return "FAIL_UnableToWriteToAppDataPath";
        case NVSDK_NGX_Result_FAIL_UnsupportedParameter:      return "FAIL_UnsupportedParameter";
        case NVSDK_NGX_Result_FAIL_Denied:                    return "FAIL_Denied";
        case NVSDK_NGX_Result_FAIL_NotImplemented:            return "FAIL_NotImplemented";
        default:                                              return "Unknown";
    }
}

typedef enum NVSDK_NGX_Version {
    NVSDK_NGX_Version_API = 0x00000015
} NVSDK_NGX_Version;

typedef enum NVSDK_NGX_EngineType {
    NVSDK_NGX_ENGINE_TYPE_CUSTOM = 0
} NVSDK_NGX_EngineType;

typedef enum NVSDK_NGX_Feature {
    NVSDK_NGX_Feature_SuperSampling = 1
} NVSDK_NGX_Feature;

typedef enum NVSDK_NGX_PerfQuality_Value {
    NVSDK_NGX_PerfQuality_Value_MaxPerf          = 0,
    NVSDK_NGX_PerfQuality_Value_Balanced         = 1,
    NVSDK_NGX_PerfQuality_Value_MaxQuality       = 2,
    NVSDK_NGX_PerfQuality_Value_UltraPerformance = 3,
    NVSDK_NGX_PerfQuality_Value_UltraQuality     = 4,
    NVSDK_NGX_PerfQuality_Value_DLAA             = 5
} NVSDK_NGX_PerfQuality_Value;

typedef enum NVSDK_NGX_DLSS_Feature_Flags {
    NVSDK_NGX_DLSS_Feature_Flags_None          = 0,
    NVSDK_NGX_DLSS_Feature_Flags_IsHDR         = 1 << 0,
    NVSDK_NGX_DLSS_Feature_Flags_MVLowRes      = 1 << 1,
    NVSDK_NGX_DLSS_Feature_Flags_MVJittered    = 1 << 2,
    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted = 1 << 3,
    NVSDK_NGX_DLSS_Feature_Flags_DoSharpening  = 1 << 5,
    NVSDK_NGX_DLSS_Feature_Flags_AutoExposure  = 1 << 6
} NVSDK_NGX_DLSS_Feature_Flags;

typedef enum NVSDK_NGX_DLSS_Hint_Render_Preset {
    NVSDK_NGX_DLSS_Hint_Render_Preset_Default = 0,
    NVSDK_NGX_DLSS_Hint_Render_Preset_E       = 5,
    NVSDK_NGX_DLSS_Hint_Render_Preset_F       = 6,
    NVSDK_NGX_DLSS_Hint_Render_Preset_J       = 10,
    NVSDK_NGX_DLSS_Hint_Render_Preset_K       = 11
} NVSDK_NGX_DLSS_Hint_Render_Preset;

typedef enum NVSDK_NGX_Logging_Level {
    NVSDK_NGX_LOGGING_LEVEL_OFF     = 0,
    NVSDK_NGX_LOGGING_LEVEL_ON      = 1,
    NVSDK_NGX_LOGGING_LEVEL_VERBOSE = 2
} NVSDK_NGX_Logging_Level;

typedef void (__cdecl *NVSDK_NGX_AppLogCallback)(
    const char *message, NVSDK_NGX_Logging_Level loggingLevel, int sourceComponent);

typedef struct NVSDK_NGX_PathListInfo {
    wchar_t const * const *Path;
    unsigned int Length;
} NVSDK_NGX_PathListInfo;

typedef struct NVSDK_NGX_LoggingInfo {
    NVSDK_NGX_AppLogCallback LoggingCallback;
    NVSDK_NGX_Logging_Level  MinimumLoggingLevel;
    bool                     DisableOtherLoggingSinks;
} NVSDK_NGX_LoggingInfo;

typedef struct NVSDK_NGX_FeatureCommonInfo {
    NVSDK_NGX_PathListInfo PathListInfo;
    void                  *InternalData;
    NVSDK_NGX_LoggingInfo  LoggingInfo;
} NVSDK_NGX_FeatureCommonInfo;

typedef struct NVSDK_NGX_Handle {
    unsigned int Id;
} NVSDK_NGX_Handle;

struct ID3D12Resource;

/* MSVC x64 exact vtable layout matching _nvngx.dll */
struct NVSDK_NGX_Parameter {
    virtual void Set(const char *InName, unsigned long long InValue) = 0;
    virtual void Set(const char *InName, float InValue) = 0;
    virtual void Set(const char *InName, double InValue) = 0;
    virtual void Set(const char *InName, unsigned int InValue) = 0;
    virtual void Set(const char *InName, int InValue) = 0;
    virtual void Set(const char *InName, ID3D11Resource *InValue) = 0;
    virtual void Set(const char *InName, ID3D12Resource *InValue) = 0;
    virtual void Set(const char *InName, void *InValue) = 0;

    virtual NVSDK_NGX_Result Get(const char *InName, unsigned long long *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, float *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, double *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, unsigned int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D11Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D12Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, void **OutValue) const = 0;

    virtual void Reset() = 0;
};

#define NGX_PARAM_SUPERSAMPLING_AVAILABLE        "SuperSampling.Available"
#define NGX_PARAM_SUPERSAMPLING_NEEDS_UPD        "SuperSampling.NeedsUpdatedDriver"
#define NGX_PARAM_SUPERSAMPLING_MIN_DRV_MAJ      "SuperSampling.MinDriverVersionMajor"
#define NGX_PARAM_SUPERSAMPLING_MIN_DRV_MIN      "SuperSampling.MinDriverVersionMinor"
#define NGX_PARAM_WIDTH                          "Width"
#define NGX_PARAM_HEIGHT                         "Height"
#define NGX_PARAM_OUT_WIDTH                      "OutWidth"
#define NGX_PARAM_OUT_HEIGHT                     "OutHeight"
#define NGX_PARAM_PERF_QUALITY                   "PerfQualityValue"
#define NGX_PARAM_CREATION_NODE_MASK             "CreationNodeMask"
#define NGX_PARAM_VISIBILITY_NODE_MASK           "VisibilityNodeMask"
#define NGX_PARAM_DLSS_CREATE_FLAGS              "DLSS.Feature.Create.Flags"
#define NGX_PARAM_DLSS_PRESET_DLAA               "DLSS.Hint.Render.Preset.DLAA"
#define NGX_PARAM_DLSS_PRESET_QUALITY            "DLSS.Hint.Render.Preset.Quality"
#define NGX_PARAM_DLSS_PRESET_BALANCED           "DLSS.Hint.Render.Preset.Balanced"
#define NGX_PARAM_DLSS_PRESET_PERFORMANCE        "DLSS.Hint.Render.Preset.Performance"
#define NGX_PARAM_DLSS_PRESET_ULTRA_PERF         "DLSS.Hint.Render.Preset.UltraPerformance"
#define NGX_PARAM_COLOR                          "Color"
#define NGX_PARAM_OUTPUT                         "Output"
#define NGX_PARAM_DEPTH                          "Depth"
#define NGX_PARAM_MOTION_VECTORS                 "MotionVectors"
#define NGX_PARAM_JITTER_X                       "Jitter.Offset.X"
#define NGX_PARAM_JITTER_Y                       "Jitter.Offset.Y"
#define NGX_PARAM_MV_SCALE_X                     "MV.Scale.X"
#define NGX_PARAM_MV_SCALE_Y                     "MV.Scale.Y"
#define NGX_PARAM_RESET                          "Reset"
#define NGX_PARAM_SUBRECT_W                      "DLSS.Render.Subrect.Dimensions.Width"
#define NGX_PARAM_SUBRECT_H                      "DLSS.Render.Subrect.Dimensions.Height"

typedef void (__cdecl *PFN_NVSDK_NGX_ProgressCallback)(float InCurrentProgress, bool &OutShouldCancel);

typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_Init_ProjectID)(
    const char *InProjectId,
    NVSDK_NGX_EngineType InEngineType,
    const char *InEngineVersion,
    const wchar_t *InApplicationDataPath,
    ID3D11Device *InDevice,
    NVSDK_NGX_Version InSDKVersion,
    const NVSDK_NGX_FeatureCommonInfo *InFeatureInfo);

typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_Shutdown1)(ID3D11Device *InDevice);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_GetCapabilityParameters)(NVSDK_NGX_Parameter **OutParameters);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_AllocateParameters)(NVSDK_NGX_Parameter **OutParameters);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_DestroyParameters)(NVSDK_NGX_Parameter *InParameters);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_CreateFeature)(
    ID3D11DeviceContext *InDevCtx,
    NVSDK_NGX_Feature InFeatureID,
    NVSDK_NGX_Parameter *InParameters,
    NVSDK_NGX_Handle **OutHandle);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_ReleaseFeature)(NVSDK_NGX_Handle *InHandle);
typedef NVSDK_NGX_Result (__cdecl *PFN_NGX_D3D11_EvaluateFeature)(
    ID3D11DeviceContext *InDevCtx,
    const NVSDK_NGX_Handle *InFeatureHandle,
    const NVSDK_NGX_Parameter *InParameters,
    PFN_NVSDK_NGX_ProgressCallback InCallback);

struct NgxApi {
    HMODULE                                hMod;
    wchar_t                                coreDir[MAX_PATH];
    PFN_NGX_D3D11_Init_ProjectID           Init_ProjectID;
    PFN_NGX_D3D11_Shutdown1                Shutdown1;
    PFN_NGX_D3D11_GetCapabilityParameters  GetCapabilityParameters;
    PFN_NGX_D3D11_AllocateParameters       AllocateParameters;
    PFN_NGX_D3D11_DestroyParameters        DestroyParameters;
    PFN_NGX_D3D11_CreateFeature            CreateFeature;
    PFN_NGX_D3D11_ReleaseFeature           ReleaseFeature;
    PFN_NGX_D3D11_EvaluateFeature          EvaluateFeature;
};

static inline bool ngx_load_core(NgxApi *api) {
    memset(api, 0, sizeof(*api));
    wchar_t regPath[MAX_PATH] = {0};
    DWORD cb = sizeof(regPath);
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
                      0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD type = 0;
        if (RegQueryValueExW(hk, L"NGXPath", NULL, &type, (LPBYTE)regPath, &cb) != ERROR_SUCCESS)
            regPath[0] = 0;
        RegCloseKey(hk);
    }

    wchar_t dllPath[MAX_PATH] = {0};
    if (regPath[0]) {
        wcsncpy(api->coreDir, regPath, MAX_PATH - 1);
        _snwprintf(dllPath, MAX_PATH - 1, L"%s\\_nvngx.dll", regPath);
        api->hMod = LoadLibraryExW(dllPath, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!api->hMod) {
        api->hMod = LoadLibraryW(L"_nvngx.dll");
    }
    if (!api->hMod)
        return false;

    api->Init_ProjectID          = (PFN_NGX_D3D11_Init_ProjectID)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_Init_ProjectID");
    api->Shutdown1               = (PFN_NGX_D3D11_Shutdown1)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_Shutdown1");
    api->GetCapabilityParameters = (PFN_NGX_D3D11_GetCapabilityParameters)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    api->AllocateParameters      = (PFN_NGX_D3D11_AllocateParameters)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_AllocateParameters");
    api->DestroyParameters       = (PFN_NGX_D3D11_DestroyParameters)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_DestroyParameters");
    api->CreateFeature           = (PFN_NGX_D3D11_CreateFeature)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_CreateFeature");
    api->ReleaseFeature          = (PFN_NGX_D3D11_ReleaseFeature)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_ReleaseFeature");
    api->EvaluateFeature         = (PFN_NGX_D3D11_EvaluateFeature)GetProcAddress(api->hMod, "NVSDK_NGX_D3D11_EvaluateFeature");

    return api->Init_ProjectID && api->Shutdown1 && api->GetCapabilityParameters &&
           api->AllocateParameters && api->DestroyParameters &&
           api->CreateFeature && api->ReleaseFeature && api->EvaluateFeature;
}
