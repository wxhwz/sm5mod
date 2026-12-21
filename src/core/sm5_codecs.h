/* ============================================================================
 * sm5_codecs.h - Lazy On-Demand Loader for sm5codecs.dll
 * ============================================================================ */
#ifndef SM5_CODECS_H
#define SM5_CODECS_H

#include "sm5_core.h"
#include "codecs_api.h"

/* Loads sm5codecs.dll on demand (MUST only be called outside DllMain, e.g.
 * inside sm5_boot_thread). Thread-safe; returns NULL if DLL missing or ABI mismatch. */
const sm5_codecs_api_t *sm5_codecs_acquire(void);

/* Returns cached API pointer without attempting LoadLibrary (NULL if not loaded). */
const sm5_codecs_api_t *sm5_codecs_get(void);

/* Unloads sm5codecs.dll on clean shutdown (after all decode threads stopped).
 * When process_terminating != 0 (DllMain DLL_PROCESS_DETACH with reserved != NULL),
 * skips FreeLibrary and cross-DLL callbacks to avoid loader-lock deadlocks. */
void sm5_codecs_release(int process_terminating);

#endif /* SM5_CODECS_H */
