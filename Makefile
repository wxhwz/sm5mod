# ============================================================================
# _sm5mod Unified Incremental Build System (MinGW32 GCC + MSYS2 make -j)
# ============================================================================

MSYS_ROOT ?= C:/msys64
CC        := $(MSYS_ROOT)/mingw32/bin/gcc.exe
OBJDUMP   := $(MSYS_ROOT)/mingw32/bin/objdump.exe

BUILD_DIR := build
OBJ_DIR   := $(BUILD_DIR)/obj

CFLAGS_COMMON := -std=c11 -O2 -masm=intel -m32 -msse2 -mfpmath=sse \
                 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
                 -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN \
                 -Isrc -Isrc/core -Isrc/addr -Isrc/d3d -Isrc/fixes -Isrc/fps -Isrc/gfx -Isrc/gfx/scene -Isrc/gfx/unit -Isrc/gfx/render -Isrc/gfx/shadow -Isrc/gfx/upscale -Isrc/hd -Isrc/ui -Isrc/video -Icodecs -Ishaders

# Keep sm5mod.dll static IAT minimal (kernel32 / user32 / gdi32 only);
# d3d9 / ole32 / mmdevapi / avrt / dbghelp / shell32 are resolved lazily in boot_thread.
DLL_LDFLAGS := -shared -static-libgcc -Wl,--exclude-all-symbols -luser32 -lgdi32
EXE_LDFLAGS := -static-libgcc

DLL_TARGET      := sm5mod.dll
CODECS_TARGET   := sm5codecs.dll
PROXY_TARGET    := dinput8.dll
LAUNCHER_TARGET := sm5launch.exe

FFMPEG_PREFIX ?= third_party/ffmpeg32
CODECS_CFLAGS := -std=c11 -O2 -masm=intel -m32 -msse2 -mfpmath=sse \
                 -Wall -Wextra -Wno-unused-parameter \
                 -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN \
                 -Icodecs -I"$(FFMPEG_PREFIX)/include"
CODECS_LDFLAGS := -shared -static-libgcc -Wl,--exclude-all-symbols \
                  -L"$(FFMPEG_PREFIX)/lib" \
                  -Wl,--start-group -lavformat -lavcodec -lswscale -lswresample -lavutil -Wl,--end-group \
                  -Wl,-Bstatic -lwinpthread -lz -liconv -Wl,-Bdynamic -lbcrypt

DLL_SRCS := \
	src/main.c \
	src/core/sm5_log.c \
	src/core/sm5_diag.c \
	src/core/sm5_hook.c \
	src/core/sm5_param.c \
	src/core/sm5_config.c \
	src/core/sm5_crc32.c \
	src/core/sm5_lz4.c \
	src/core/sm5_io.c \
	src/core/sm5_codecs.c \
	src/addr/sm5_exe_detect.c \
	src/addr/profiles/profile_tw.c \
	src/addr/profiles/profile_en.c \
	src/vfs/vfs_dispatch.c \
	src/vfs/vfs_fastload.c \
	src/vfs/vfs_portpak.c \
	src/fixes/fix_engine.c \
	src/fixes/frame_loop.c \
	src/fixes/perf_engine.c \
	src/fps/fps_pacer.c \
	src/fps/fps_interp_cam.c \
	src/fps/fps_interp_unit.c \
	src/fps/fps_interp_fx.c \
	src/fps/fps_shadow_rate.c \
	src/platform/win_ime.c \
	src/platform/win_input.c \
	src/platform/win_window.c \
	src/d3d/d3d_screenshot.c \
	src/d3d/d3d_ex.c \
	src/d3d/d3d_hub.c \
	src/d3d/d3d_scene_pipe.c \
	src/d3d/d3d_rt_scale.c \
	src/gfx/stage_profile.c \
	src/gfx/scene/draw_dist.c \
	src/gfx/scene/near_grass.c \
	src/gfx/scene/slot_pools.c \
	src/gfx/scene/terrain_tex.c \
	src/gfx/scene/tree_billboard.c \
	src/gfx/unit/unit_cap.c \
	src/gfx/unit/unit_lod_perf.c \
	src/gfx/unit/unit_visibility.c \
	src/gfx/render/atmo_fog.c \
	src/gfx/render/depth_intz.c \
	src/gfx/render/aa_msaa.c \
	src/gfx/render/postfx_hdr.c \
	src/gfx/render/lighting_gtao.c \
	src/gfx/render/pbr_material.c \
	src/gfx/render/water_phys.c \
	src/gfx/shadow/shadow_unit_pool.c \
	src/gfx/shadow/shadow_coverage.c \
	src/gfx/shadow/shadow_edge.c \
	src/gfx/shadow/shadow_item.c \
	src/gfx/shadow/shadow_cascade.c \
	src/gfx/upscale/velocity_m1.c \
	src/gfx/upscale/dlss_client.c \
	src/hd/hd_dds.c \
	src/hd/hd_sm5pak.c \
	src/hd/hd_vfs.c \
	src/hd/hd_io.c \
	src/hd/hd_stream.c \
	src/hd/hd_tex.c \
	src/ui/ui_resolution.c \
	src/ui/ui_game_gfx_lock.c \
	src/ui/ui_hud_layout.c \
	src/ui/ui_overlay_gfx.c \
	src/ui/ui_overlay_font.c \
	src/ui/ui_overlay_input.c \
	src/ui/ui_i18n.c \
	src/ui/ui_overlay_widgets.c \
	src/ui/ui_overlay_table.c \
	src/ui/ui_overlay.c \
	src/audio/audio_volume.c \
	src/audio/audio_out.c \
	src/audio/audio_bgm.c \
	src/audio/audio_voice.c \
	src/audio/audio_sfx_hal.c \
	src/audio/audio_combat_mix.c \
	src/video/video_dec.c \
	src/video/video_render.c \
	src/video/video_pacer.c \
	src/video/video_movie.c \
	src/content/content_i18n.c \
	src/content/content_moveset.c \
	src/content/content_map.c \
	src/content/content_musou.c \
	src/content/content_gallery.c \
	src/content/content_ui_save.c \
	src/content/content_scenario.c \
	src/content/content_menghuo.c

DLL_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(DLL_SRCS))
DLL_DEPS := $(DLL_OBJS:.o=.d)

PROXY_SRCS := proxy/dinput8.c
PROXY_DEF  := proxy/dinput8.def
PROXY_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(PROXY_SRCS))
PROXY_DEPS := $(PROXY_OBJS:.o=.d)
PROXY_LDFLAGS := -shared -static-libgcc -Wl,--enable-stdcall-fixup

LAUNCHER_SRCS := launcher/sm5launch.c
LAUNCHER_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(LAUNCHER_SRCS))
LAUNCHER_DEPS := $(LAUNCHER_OBJS:.o=.d)

CODECS_SRCS := codecs/codecs_ffmpeg.c
CODECS_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(CODECS_SRCS))
CODECS_DEPS := $(CODECS_OBJS:.o=.d)

.PHONY: all clean check-iat

all: $(DLL_TARGET) $(CODECS_TARGET) $(PROXY_TARGET) $(LAUNCHER_TARGET)

$(OBJ_DIR)/codecs/%.o: codecs/%.c
	@mkdir -p "$(dir $@)"
	$(CC) $(CODECS_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/%.o: %.c
	@mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS_COMMON) -MMD -MP -c $< -o $@

$(DLL_TARGET): $(DLL_OBJS)
	$(CC) -m32 $(DLL_OBJS) $(DLL_LDFLAGS) -o $@

$(CODECS_TARGET): $(CODECS_OBJS)
	$(CC) -m32 $(CODECS_OBJS) $(CODECS_LDFLAGS) -o $@

$(PROXY_TARGET): $(PROXY_OBJS) $(PROXY_DEF)
	$(CC) -m32 $(PROXY_OBJS) $(PROXY_DEF) $(PROXY_LDFLAGS) -o $@

$(LAUNCHER_TARGET): $(LAUNCHER_OBJS)
	$(CC) -m32 $(LAUNCHER_OBJS) $(EXE_LDFLAGS) -o $@

check-iat: $(DLL_TARGET) $(PROXY_TARGET)
	@echo "=== Static DLL imports of $(DLL_TARGET) ==="
	@$(OBJDUMP) -p $(DLL_TARGET) | grep "DLL Name:"
	@echo "=== Static DLL imports of $(PROXY_TARGET) ==="
	@$(OBJDUMP) -p $(PROXY_TARGET) | grep "DLL Name:"

clean:
	rm -rf $(BUILD_DIR) $(DLL_TARGET) $(CODECS_TARGET) $(PROXY_TARGET) $(LAUNCHER_TARGET)

-include $(DLL_DEPS) $(CODECS_DEPS) $(PROXY_DEPS) $(LAUNCHER_DEPS)
