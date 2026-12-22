/* PERF20: the 3DS's second copy of the GPU for the in-between pictures: the second half of one,
 * on the GPU worker, while gpu_replay.c's draws the first on the presentation thread (gpu.c
 * interp_vk_replay). Its public names are renamed as gpu_replay.c's are. */
#ifdef __3DS__
/* The worker writes these variables all the time: they get sections of their own, aligned to and
 * padded with whole cache lines, so they never share a cache line with the emulator's data (one
 * worker's sprite offsets had ended up next to the GTE registers). */
#ifdef __APPLE__
#pragma clang section bss="__DATA,__b_repb" data="__DATA,__d_repb"
#else
#pragma clang section bss=".bss$replayb" data=".data$replayb"
#endif
static char guard_head[64] __attribute__((aligned(64), used));
static char guard_data_head[64] __attribute__((aligned(64), used)) = { 1 };
#define GPU_REPLAY 1
#define GPU_VK_REPLAY 1     /* with renderer = vulkan, redraws in-between pictures for Vulkan */
#define GPU_REPLAY_RUN gpu_replayb_run
#define GPU_REPLAY_PART gpu_replayb_part   /* PERF20: the 3DS (GPU_REPLAY_PART in gpu.c) */
#define g_pgxp replayb_g_pgxp
#define g_pgxp_persp replayb_g_pgxp_persp
#define g_pgxp_cracks replayb_g_pgxp_cracks
#define g_gp0_addr replayb_g_gp0_addr
#define gpu_pgxp_store replayb_gpu_pgxp_store
#define g_sprite_tags replayb_g_sprite_tags
#define g_sprite_on replayb_g_sprite_on
#define g_sprite_depth replayb_g_sprite_depth
#define g_hud_call replayb_g_hud_call
#define g_held_call replayb_g_held_call
#define g_item_call replayb_g_item_call
#define g_menu_tile replayb_g_menu_tile
#define g_sprite_ws replayb_g_sprite_ws
#define gpu_sprite_anchor replayb_gpu_sprite_anchor
#define gpu_sprite_begin replayb_gpu_sprite_begin
#define gpu_held_begin replayb_gpu_held_begin
#define gpu_display_menu replayb_gpu_display_menu
#define gpu_menu_begin replayb_gpu_menu_begin
#define gpu_hud_begin replayb_gpu_hud_begin
#define gpu_sprite_alias replayb_gpu_sprite_alias
#define gpu_sprite_tag replayb_gpu_sprite_tag
#define g_scene_3d replayb_g_scene_3d
#define g_interp replayb_g_interp
#define gpu_set_camera replayb_gpu_set_camera
#define gpu_interp_enable replayb_gpu_interp_enable
#define gpu_render_interp replayb_gpu_render_interp
#define gpu_interp_prepare replayb_gpu_interp_prepare
#define gpu_interp_work replayb_gpu_interp_work
#define gpu_interp_late replayb_gpu_interp_late
#define gpu_write_gp0 replayb_gpu_write_gp0
#define gpu_dma_write replayb_gpu_dma_write
#define gpu_read_data replayb_gpu_read_data
#define gpu_dma_read replayb_gpu_dma_read
#define gpu_write_gp1 replayb_gpu_write_gp1
#define gpu_read_status replayb_gpu_read_status
#define gpu_vblank replayb_gpu_vblank
#define gpu_set_line_parity replayb_gpu_set_line_parity
#define gpu_get_display replayb_gpu_get_display
#define gpu_render_display replayb_gpu_render_display
#define gpu_vram replayb_gpu_vram
#define gpu_changes replayb_gpu_changes
#define gpu_init replayb_gpu_init
#define gpu_set_upscale replayb_gpu_set_upscale
#define gpu_upscale replayb_gpu_upscale
#define gpu_save_state replayb_gpu_save_state
#define gpu_load_state replayb_gpu_load_state
#define gpu_state_size replayb_gpu_state_size
#include "gpu.c"
static char guard_tail[64] __attribute__((aligned(64), used));
static char guard_data_tail[64] __attribute__((aligned(64), used)) = { 1 };
#endif
