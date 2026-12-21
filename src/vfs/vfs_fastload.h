/* ============================================================================
 * vfs_fastload.h - Stage & Asset Fast-Loading Subsystem
 *
 * Registers direct OVERLAPPED IO + inline LZP2 as Stage 2 on unified
 * vfs_dispatch (R_LinkData_LoadEntry_S191, TW: 0x004021D0), alongside F1
 * timer resolution, F3 zero-sleep patches, and F4 AsyncIO FrameTick pump.
 * ============================================================================ */
#ifndef VFS_FASTLOAD_H
#define VFS_FASTLOAD_H

void vfs_fastload_register_params(void);
int  vfs_fastload_install(void);
void vfs_fastload_shutdown(int process_terminating);

#endif /* VFS_FASTLOAD_H */
