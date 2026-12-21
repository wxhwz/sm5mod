/* ============================================================================
 * sm5_log.h - Thread-safe leveled logger with log rotation and zero hot-path cost
 * ============================================================================ */
#ifndef SM5_LOG_H
#define SM5_LOG_H

#include "sm5_core.h"

typedef enum sm5_log_level_e {
    SM5_LOG_ERR   = 0,
    SM5_LOG_WARN  = 1,
    SM5_LOG_INFO  = 2,
    SM5_LOG_DEBUG = 3,
    SM5_LOG_TRACE = 4
} sm5_log_level_t;

extern volatile int g_sm5_log_level;

void        sm5_log_init(const char *mod_dir);
void        sm5_log_set_terminating(void);
void        sm5_log_close(void);
void        sm5_log_set_level(int level);
void        sm5_log_write(int level, const char *domain, const char *fmt, ...)
                __attribute__((format(printf, 3, 4)));
const char *sm5_log_last_line(void);
void        sm5_log_flush(void);
uint32_t    sm5_log_copy_recent(char *out_buf, size_t out_cap);
DWORD       sm5_log_uptime_ms(void);

/* Fast inline level check keeps disabled DEBUG/TRACE sites at 1 branch. */
#define SM5_LOGE(dom, ...) do { if (SM5_LIKELY(g_sm5_log_level >= SM5_LOG_ERR))   sm5_log_write(SM5_LOG_ERR,   (dom), __VA_ARGS__); } while (0)
#define SM5_LOGW(dom, ...) do { if (SM5_LIKELY(g_sm5_log_level >= SM5_LOG_WARN))  sm5_log_write(SM5_LOG_WARN,  (dom), __VA_ARGS__); } while (0)
#define SM5_LOGI(dom, ...) do { if (SM5_LIKELY(g_sm5_log_level >= SM5_LOG_INFO))  sm5_log_write(SM5_LOG_INFO,  (dom), __VA_ARGS__); } while (0)
#define SM5_LOGD(dom, ...) do { if (SM5_UNLIKELY(g_sm5_log_level >= SM5_LOG_DEBUG)) sm5_log_write(SM5_LOG_DEBUG, (dom), __VA_ARGS__); } while (0)
#define SM5_LOGT(dom, ...) do { if (SM5_UNLIKELY(g_sm5_log_level >= SM5_LOG_TRACE)) sm5_log_write(SM5_LOG_TRACE, (dom), __VA_ARGS__); } while (0)

#endif /* SM5_LOG_H */
