/* ============================================================================
 * sm5_codecs.c - Lazy On-Demand Loader for sm5codecs.dll
 * ============================================================================ */
#include "sm5_codecs.h"
#include "sm5_log.h"
#include <stdio.h>

static HMODULE                           g_codecs_dll   = NULL;
static const sm5_codecs_api_t * volatile g_codecs_api   = NULL;
static volatile LONG                     g_codecs_state = 0; /* 0=uninit, 1=loading, 2=done */

static void __cdecl codecs_log_bridge(int level, const char *msg)
{
    if (!msg || !msg[0]) return;
    if (level <= 0)
        SM5_LOGW("codecs", "ffmpeg: %s", msg);
    else
        SM5_LOGD("codecs", "ffmpeg: %s", msg);
}

const sm5_codecs_api_t *sm5_codecs_acquire(void)
{
    if (InterlockedCompareExchange(&g_codecs_state, 2, 2) == 2)
        return g_codecs_api;

    LONG prev = InterlockedCompareExchange(&g_codecs_state, 1, 0);
    if (prev != 0) {
        while (InterlockedCompareExchange(&g_codecs_state, 2, 2) == 1)
            Sleep(1);
        return g_codecs_api;
    }

    char dll_path[MAX_PATH];
    _snprintf(dll_path, sizeof(dll_path), "%s\\sm5codecs.dll", g_sm5_mod_dir);
    dll_path[sizeof(dll_path) - 1] = '\0';

    HMODULE h = LoadLibraryA(dll_path);
    if (!h) {
        h = LoadLibraryA("sm5codecs.dll");
    }
    if (!h) {
        SM5_LOGE("codecs", "Failed to load %s (err=%lu)", dll_path, (unsigned long)GetLastError());
        InterlockedExchange(&g_codecs_state, 2);
        return NULL;
    }

    sm5_codecs_get_api_fn pfn = (sm5_codecs_get_api_fn)(void *)GetProcAddress(h, "sm5_codecs_get_api");
    if (!pfn) {
        SM5_LOGE("codecs", "sm5_codecs_get_api export missing in %s", dll_path);
        FreeLibrary(h);
        InterlockedExchange(&g_codecs_state, 2);
        return NULL;
    }

    const sm5_codecs_api_t *api = pfn(SM5_CODECS_ABI_VERSION);
    if (!api || api->abi_version != SM5_CODECS_ABI_VERSION) {
        SM5_LOGE("codecs", "sm5codecs.dll ABI mismatch (expected=%u)", SM5_CODECS_ABI_VERSION);
        FreeLibrary(h);
        InterlockedExchange(&g_codecs_state, 2);
        return NULL;
    }

    if (api->set_log_callback)
        api->set_log_callback(codecs_log_bridge);

    g_codecs_dll = h;
    g_codecs_api = api;
    InterlockedExchange(&g_codecs_state, 2);
    SM5_LOGI("codecs", "Loaded sm5codecs.dll (ABI v%u) from %s", api->abi_version, dll_path);
    return g_codecs_api;
}

const sm5_codecs_api_t *sm5_codecs_get(void)
{
    return g_codecs_api;
}

void sm5_codecs_release(int process_terminating)
{
    if (process_terminating) {
        g_codecs_api = NULL;
        return;
    }
    if (g_codecs_api && g_codecs_api->set_log_callback)
        g_codecs_api->set_log_callback(NULL);
    g_codecs_api = NULL;
    if (g_codecs_dll) {
        FreeLibrary(g_codecs_dll);
        g_codecs_dll = NULL;
    }
    InterlockedExchange(&g_codecs_state, 0);
}
