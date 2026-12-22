/* Stubs for desktop-only subsystems (netplay, P2 split-screen/second machine, CPU band threads,
 * ImGui overlay) not used on Nintendo 3DS. */
#include "psx.h"
#include "gpu.h"
#include "workers.h"

/* ---- workers.c stubs (Citro3D handles rendering on GPU) ---- */
int  wk_thread(int (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }
void wk_lock(void) {}
void wk_unlock(void) {}
void wk_wait(int c) { (void)c; }
void wk_wake(int c) { (void)c; }
int  wk_cpu_count(void) { return 1; }

/* ---- netplay.c stubs ---- */
void netplay_host(int port) { (void)port; }
void netplay_join(const char *address) { (void)address; }
void netplay_set_delay(int frames) { (void)frames; }
int  netplay_role(void) { return 0; }
int  netplay_active(void) { return 0; }
int  netplay_start(int *bank, const char *guest_dir) { (void)bank; (void)guest_dir; return 0; }
uint16_t netplay_frame(int frame, uint16_t local) { (void)frame; return local; }
const char *netplay_status(int *changed) { if (changed) *changed = 0; return ""; }
unsigned netplay_build_id(void) { return 0x3D500001u; }
void netplay_quit(void) {}

/* ---- machine.c stubs ---- */
int g_machine = 0;
int g_mirror = 0;
int g_split = 0;
int g_machine_probe = 0;
int g_heard = 0;
int g_mirror_park = 0;
int g_mirror_resume = 0;

void machine_init(void (*boot)(void)) { (void)boot; }
void machine_parts(MachineAdd add) { (void)add; }
int  machine_vblank(void) { return 0; }
void machine_hold(void) {}
void machine_unhold(void) {}
void machine_split_request(void) {}
int  machine_split(void) { return 0; }
void machine_bring_back(void) {}
uint32_t machine_hash(uint32_t h) { return h; }
int  machine_split_player(void) { return 0; }
void machine_farm_frame(CPU *c) { (void)c; }
void machine_door_arm(void) {}
void machine_door_cancel(void) {}

/* ---- p2view.c stubs ---- */
int g_view2 = 0;
int g_view2_run = 0;

void p2view_init(void) {}
void p2view_abort(void) { for (;;) {} }
void p2view_events(CPU *c) { (void)c; }
const uint8_t *p2view_ram(void) { return NULL; }
int  p2view_scene(void) { return 0; }
int  p2view_held(void) { return 0; }
void p2view_rejoin(void) {}
void p2view_frame(CPU *c) { (void)c; }
int  p2view_swapped(void) { return 0; }
void p2view_cd_skip(void) {}

/* ---- gpu_band1..4 / gpu_replay2..3 / gpu_view2 stubs ---- */
void gpu_band_work(int band) { (void)band; }
void gpu_band1_work(void) {}
void gpu_band2_work(void) {}
void gpu_band3_work(void) {}
void gpu_band4_work(void) {}
void band1_run(int32_t y0, int32_t y1) { (void)y0; (void)y1; }
void band2_run(int32_t y0, int32_t y1) { (void)y0; (void)y1; }
void band3_run(int32_t y0, int32_t y1) { (void)y0; (void)y1; }
void band4_run(int32_t y0, int32_t y1) { (void)y0; (void)y1; }
void gpu_replay_run2(const void *j, int32_t y0, int32_t y1) { (void)j; (void)y0; (void)y1; }
void gpu_replay_run3(const void *j, int32_t y0, int32_t y1) { (void)j; (void)y0; (void)y1; }

int g_view2_uploads_only = 0;
uint32_t view2_g_gp0_addr = ~0u;
int view2_g_pgxp = 0;
int view2_g_pgxp_persp = 0;
int view2_g_pgxp_cracks = 0;
int view2_g_sprite_depth = 0;
int view2_g_sprite_tags = 0;
float view2_g_sprite_ws = 1.0f;
int (*view2_g_scene_3d)(void) = NULL;
int view2_follows_player = 0;

void view2_gpu_init(void) {}
void view2_gpu_set_upscale(int n) { (void)n; }
int  view2_gpu_upscale(void) { return 1; }
void view2_gpu_set_threads(int n) { (void)n; }
int  view2_gpu_threads(void) { return 0; }
void view2_gpu_interp_enable(void) {}
int  view2_gpu_render_interp(uint32_t *out, int *w, int *h) { (void)out; (void)w; (void)h; return 0; }
int  view2_gpu_interp_prepare(void) { return 0; }
void view2_gpu_interp_work(int part) { (void)part; }
void view2_gpu_interp_late(void) {}
void view2_gpu_write_gp0(uint32_t v) { (void)v; }
void view2_gpu_write_gp1(uint32_t v) { (void)v; }
const uint16_t *view2_gpu_vram(void) { return NULL; }
uint32_t view2_gpu_read_data(void) { return 0; }
uint32_t view2_gpu_read_status(void) { return 0x1C000000u; }
void view2_gpu_vblank(void) {}
void view2_gpu_set_line_parity(int odd) { (void)odd; }
void view2_gpu_get_display(GpuDisplay *d) { if (d) memset(d, 0, sizeof *d); }
int  view2_gpu_hd_pieces(HdPiece *out, int max) { (void)out; (void)max; return 0; }
void view2_gpu_render_display(uint32_t *out, int *w, int *h) { (void)out; if (w) *w = 0; if (h) *h = 0; }
uint32_t view2_gpu_changes(void) { return 0; }
int  view2_gpu_display_menu(void) { return 0; }
void view2_gpu_pgxp_store(uint32_t addr, uint32_t value, int ok, float x, float y, float w) {
    (void)addr; (void)value; (void)ok; (void)x; (void)y; (void)w;
}
void view2_gpu_sprite_anchor(int x, int y, float dx, float dy, float s, float z, int player) {
    (void)x; (void)y; (void)dx; (void)dy; (void)s; (void)z; (void)player;
}
void view2_gpu_sprite_begin(int x, int y) { (void)x; (void)y; }
void view2_gpu_held_begin(int on) { (void)on; }
void view2_gpu_menu_begin(int period) { (void)period; }
void view2_gpu_hud_begin(int on) { (void)on; }
void view2_gpu_sprite_alias(int ax, int ay, int bx, int by) { (void)ax; (void)ay; (void)bx; (void)by; }
void view2_gpu_sprite_tag(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
void view2_gpu_set_camera(const int16_t r[9], int32_t tx, int32_t ty, int32_t tz, uint32_t h, int32_t ofx, int32_t ofy) {
    (void)r; (void)tx; (void)ty; (void)tz; (void)h; (void)ofx; (void)ofy;
}
void view2_gpu_load_state(const void *src) { (void)src; }
