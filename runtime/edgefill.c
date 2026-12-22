/* Widescreen: the ground carried on past the edge of the area (edgefill).
 *
 * An area's ground is one model (80128818: +0 the TMD, +4 a point for each of its objects), drawn by
 * the model renderer 8001C0D4: its objects are the cells of a grid of 1600 (x, z; a few layers in y)
 * sharing one vertex pool, each a list of polygons that 8001C37C draws (a0 the object table, a1 the
 * object). Past the last cell there is nothing. The game's camera stops where a 4:3 view stays inside
 * the area, so the console never shows it, but a wider view does: black wedges at the sides, at the
 * corners of the picture where the edge of the area comes into view.
 *
 * After the renderer has drawn the area (edge_fill, a site hook before its last call, 8001C194), the
 * ground of each column of cells at the edge (no column next to it on that side) is drawn again
 * outside it, shifted outward one, two, ... times (and diagonally from the corners) by the size of
 * that ground (1600 for a whole cell), wherever the area has no ground of its own on most of the spot:
 * through the game's own 8001C37C, one polygon at a time (an object of one polygon on the stack), with
 * the GTE translation moved by R (dx, dy, dz). So the copies are sorted, culled, drawn (and in-between
 * pictures made) like the area itself. dy carries on the rise of the ground across the column (outer
 * side - inner side, up to RISE_MAX a cell), so a copy meets a raised edge (the bank along the farm's
 * south side) instead of leaving a step with black under it.
 *
 * - The ground: polygons at most 45 degrees steep, with no such polygon under their middle and at
 *   most HIGH_MAX above the column's lowest (grass, roads, water, banks; not walls, fences, lamp posts,
 *   hedge tops or roofs). Worked out once per area (every area is loaded at the same place, so it is
 *   known by a hash of its objects, points and some of its data).
 * - What it can't fill: holes in a cell of the area (a cell with ground on part of it only, as at the
 *   town's east end), and black further out than REACH cells.
 * - Only copies that can be in the view (a corner of their box in front of the camera and inside the
 *   widened picture, with a margin), one per spot of the grid, nearest first.
 * - Only in the open-air areas (AREA_KIND, outdoor_kinds): copies of a room's floor would show outside
 *   its walls. Not while farmer 2's view is drawn.
 * - The game's primitive buffer (96000 bytes a frame, no check of its own) is used up to PRIM_KEEP from
 *   its end; the area takes 27-52 KB, the rest of the frame a few hundred bytes (a farm with fences and a greenhouse takes 78 KB: 16000 kept left room for 48 polygons of the extension, now 8000).
 * - No game time (g_cycle_scale 0), and the registers, the GTE, the polygon count (gp+628) and the
 *   words on the stack it uses are put back: only the primitive buffer and the ordering table differ,
 *   so the game plays the same, but recordings and co-op carry the option (edgefill). */
#include "psx.h"
#include "psx_recomp.h"
#include "gte.h"
#include "gpu.h"
#include "mapgen.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifdef __3DS__
#include <3ds.h>
uint64_t g_3ds_edge_ticks;      /* platform_3ds.c's frame report */
/* PERF4 gpuprof: the breakdown of edge= (the area hash, wide_parts, the copies' selection and
 * their drawing) and the counters of what they do */
uint64_t g_3ds_ef_t_hash, g_3ds_ef_t_parts, g_3ds_ef_t_sel, g_3ds_ef_t_draw;
uint32_t g_3ds_ef_n, g_3ds_ef_ntodo, g_3ds_ef_wdrawn, g_3ds_ef_ncopies, g_3ds_ef_cdrawn, g_3ds_ef_nhash;
/* PERF4: what the phases iterate over, per frame (the report divides by the frames of the window):
 * sel_iter = the copies' selection loop (columns x uncovered offsets); seen = the PART_SEEN calls
 * of wide_parts; pc = the polygons it parses there; cpol = the polygons the copies' loop considered,
 * cdrawn = the PART_DRAWs it made, coff = the polygons it skipped for being outside the view.
 * The edge copies' GPU commands are NOT told apart here: PART_DRAW only fills the game's primitive
 * buffer -- the commands reach the GPU when the game flushes that buffer, after edge_fill returned
 * (gpu.c's walk counters cannot see them either: it is the game's own DMA list by then). */
uint32_t g_3ds_ef_sel_iter, g_3ds_ef_seen, g_3ds_ef_pc, g_3ds_ef_cpol, g_3ds_ef_coff;
uint32_t g_3ds_ef_cfull;   /* frames the copies' loop stopped on the primitive buffer's room */
uint32_t g_3ds_ef_vfast, g_3ds_ef_vslow;   /* in_view calls on the 32-bit / the int64 path */
/* where parts= and sel= go (the pairs of svcGetSystemTick cost the frames they measure) */
uint64_t g_3ds_ef_t_planes, g_3ds_ef_t_todo, g_3ds_ef_t_seen, g_3ds_ef_t_rv, g_3ds_ef_t_selloop;
int g_3ds_ef_active;            /* gpu.c: 1 while the edge copies are drawn (attributes their GPU commands) */
extern int g_3ds_gpuprof;
/* the area hash of this frame, computed by wide_parts for edge_fill_run to reuse (the same TMD,
 * the same points, the same frame -- the second area_hash_of call per frame was pure repetition) */
static uint32_t g_wide_hash;
static int g_wide_hash_set;
#endif

#define AREA_KIND 0x800A0466u     /* halfword: the kind of area */
#define DRAW_SET 0x8005E3C0u      /* -> the frame's drawing set: +280 its primitive buffer's next free byte, +292 its start */
#define PRIM_ROOM 96000u
#define PRIM_KEEP 8000u
#define PART_DRAW 0x8001C37Cu     /* draws one object (a0 the object table, a1 the object) */
#define SAVED_SP 0x1F8003FCu      /* the model renderer runs on the scratchpad; the stack it left is here */
#define GP_POLYS 628u             /* gp+628: polygons drawn by the renderer (its result) */
#define CELL 1600
#define REACH 5                   /* copies outward, at most */
_Static_assert((REACH + 1) * (REACH + 1) <= 64, "edge offsets must fit in the coverage mask");
#define MARGIN 48                 /* picture units around the view */
#define FARM_KIND 1               /* the area the tuned values below were made for */
#define RISE_MAX 400              /* the most a copy is raised or lowered by, a cell further (the farm: FARM_RISE_MAX) */
#define FARM_RISE_MAX 900         /* the farm's south bank rises more than that */
#define OVERLAP 0                 /* a copy reaches this far under its neighbour (the farm's ragged edge: FARM_OVERLAP) */
#define FARM_OVERLAP 300
#define SLACK_MIN 80              /* a copy is raised by at least this much (and at most SLACK_MAX) */
#define SLACK_MAX 300
#define DY_MAX 1500               /* no copy is further up or down than this */
#define HIGH_MAX 600              /* ground is at most this far above the column's lowest */
#define MAX_COLS 1024
#define MAX_POLYS 32768
#define MAX_COPIES 4096
#define SPOTS 8192

/* the open-air areas, by AREA_KIND: 1 the farm, 8 the village by the farm (Ranch, the Poultry Farm
 * road), 12, 13, 14 and 15 the way up the mountain, the summit, 20, 26, 29 and 39 the town's streets, 34 the road from the
 * farm, 42 Rose Square, 44 the beach, 48 the Poultry Farm, 52 the lumberjack's wood. The house (2), the barn and coop (5, 4), the greenhouse
 * (6) and the town's houses are rooms. Not listed: no fill (as before). */
static const int16_t outdoor_kinds[] = {1, 8, 12, 13, 14, 15, 20, 26, 29, 34, 39, 42, 44, 48, 52};

typedef struct { int16_t x, z; int x0, x1, y0, y1, z0, z1, first, count, rise_x, rise_z, slack_x, slack_z; } Column;
typedef struct { int col, dx, dy, dz, depth; } Copy;

static Column cols[MAX_COLS];
static int ncols;
static struct { uint32_t off; uint16_t part; } polys[MAX_POLYS];
static int npolys;
static uint32_t area_hash;
static int area_n = -1;

/* a polygon packet of the renderer's kinds (header & FDFF0000: mode, flag 1 = no light): its size
 * and where its vertex numbers are (halfwords; vo[3] -1 for a triangle) */
static int packet(uint32_t h, int vo[4]) {
    static const struct { uint16_t k, size; int8_t v[4]; } kinds[] = {
        {0x2101, 16, {8, 10, 12, -1}},  {0x3101, 24, {16, 18, 20, -1}}, {0x2501, 28, {20, 22, 24, -1}},
        {0x3501, 36, {28, 30, 32, -1}}, {0x2901, 16, {8, 10, 12, 14}},  {0x3901, 28, {20, 22, 24, 26}},
        {0x2D01, 32, {24, 26, 28, 30}}, {0x3D01, 44, {36, 38, 40, 42}}};
    uint16_t k = (uint16_t)((h & 0xFDFF0000u) >> 16);
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (kinds[i].k == k) {
            for (int j = 0; j < 4; j++) vo[j] = kinds[i].v[j];
            return kinds[i].size;
        }
    return 0;
}

/* a polygon's box; 1 = ground-like (at most 45 degrees steep, not tiny) */
static int poly_box(uint32_t table, uint32_t verts, uint32_t off, const int vo[4], int b[6]) {
    b[0] = b[2] = b[4] = 99999;
    b[1] = b[3] = b[5] = -99999;
    for (int k = 0; k < 4 && vo[k] >= 0; k++) {
        uint32_t v = verts + 8u * MEM_R16(table + off + (uint32_t)vo[k]);
        int p[3] = {(int16_t)MEM_R16(v), (int16_t)MEM_R16(v + 2u), (int16_t)MEM_R16(v + 4u)};
        for (int j = 0; j < 3; j++) {
            if (p[j] < b[2 * j]) b[2 * j] = p[j];
            if (p[j] > b[2 * j + 1]) b[2 * j + 1] = p[j];
        }
    }
    int size = b[1] - b[0] > b[5] - b[4] ? b[1] - b[0] : b[5] - b[4], rise = b[3] - b[2];
    return size >= 32 && (rise <= 8 || rise <= size);
}

static int floor_div(int a, int b) {
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static int find_col(int x, int z) {
    for (int k = 0; k < ncols; k++)
        if (cols[k].x == x && cols[k].z == z) return k;
    return -1;
}

/* the area's ground, column by column */
static void build(uint32_t table, uint32_t points, int n) {
    static int box[4096][6];
    static uint32_t offs[4096];
    static int parts[4096];
    ncols = npolys = 0;
    for (int i = 0; i < n && ncols < MAX_COLS; i++) {
        int16_t x = (int16_t)MEM_R16(points + 8u * i), z = (int16_t)MEM_R16(points + 8u * i + 4u);
        if (find_col(x, z) < 0) { cols[ncols].x = x; cols[ncols].z = z; ncols++; }
    }
    for (int k = 0; k < ncols; k++) {
        Column *col = &cols[k];
        int nc = 0;
        for (int i = 0; i < n; i++) {
            if ((int16_t)MEM_R16(points + 8u * i) != col->x || (int16_t)MEM_R16(points + 8u * i + 4u) != col->z) continue;
            uint32_t obj = table + 28u * (uint32_t)i, verts = table + MEM_R32(obj), off = MEM_R32(obj + 16);
            int32_t np = (int32_t)MEM_R32(obj + 20);
            for (int j = 0; j < np; j++) {
                int vo[4], size = packet(MEM_R32(table + off), vo);
                if (!size) break;
                if (nc < 4096 && poly_box(table, verts, off, vo, box[nc])) { offs[nc] = off; parts[nc] = i; nc++; }
                off += (uint32_t)size;
            }
        }
        col->first = npolys;
        col->count = 0;
        col->x0 = col->z0 = col->y0 = 99999;
        col->x1 = col->z1 = col->y1 = -99999;
        int low = -99999;                                  /* the column's lowest ground (y grows downward) */
        for (int a = 0; a < nc; a++) if (box[a][3] > low) low = box[a][3];
        for (int a = 0; a < nc && npolys < MAX_POLYS; a++) {
            int cx = (box[a][0] + box[a][1]) / 2, cz = (box[a][4] + box[a][5]) / 2, under = 0;
            if (box[a][2] < low - HIGH_MAX) continue;      /* the top of a lamp post, a roof's ridge */
            for (int b = 0; b < nc && !under; b++)      /* another one lower (y grows downward) under its middle */
                under = b != a && box[b][2] > box[a][3] + 40 && box[b][0] <= cx && cx <= box[b][1] &&
                        box[b][4] <= cz && cz <= box[b][5];
            if (under) continue;
            polys[npolys].off = offs[a];
            polys[npolys].part = (uint16_t)parts[a];
            npolys++;
            col->count++;
            if (box[a][0] < col->x0) col->x0 = box[a][0];
            if (box[a][1] > col->x1) col->x1 = box[a][1];
            if (box[a][4] < col->z0) col->z0 = box[a][4];
            if (box[a][5] > col->z1) col->z1 = box[a][5];
            if (box[a][2] < col->y0) col->y0 = box[a][2];
            if (box[a][3] > col->y1) col->y1 = box[a][3];
        }
        /* the height of its ground along its four sides: a copy outward is raised or lowered by
         * the rise across it (outer side - inner side), so that it meets the edge (a bank at the
         * edge of the farm goes on rising gently); a rise over RISE_MAX (a cliff, a wall) not */
        int64_t sum[4] = {0}, cnt[4] = {0};
        int lo[4] = {99999, 99999, 99999, 99999}, hi[4] = {-99999, -99999, -99999, -99999};
        for (int j = col->first; j < col->first + col->count; j++) {
            uint32_t obj = table + 28u * polys[j].part, verts = table + MEM_R32(obj);
            int vo[4];
            packet(MEM_R32(table + polys[j].off), vo);
            for (int q = 0; q < 4 && vo[q] >= 0; q++) {
                uint32_t vv = verts + 8u * MEM_R16(table + polys[j].off + (uint32_t)vo[q]);
                int x = (int16_t)MEM_R16(vv), y = (int16_t)MEM_R16(vv + 2u), z = (int16_t)MEM_R16(vv + 4u);
                int side[4] = {abs(x - col->x0) <= 50, abs(x - col->x1) <= 50, abs(z - col->z0) <= 50, abs(z - col->z1) <= 50};
                for (int s = 0; s < 4; s++) if (side[s]) { sum[s] += y; cnt[s]++; if (y < lo[s]) lo[s] = y; if (y > hi[s]) hi[s] = y; }
            }
        }
        int hgt[4], rise_max = (int16_t)MEM_R16(AREA_KIND) == FARM_KIND ? FARM_RISE_MAX : RISE_MAX;
        for (int s = 0; s < 4; s++) hgt[s] = cnt[s] ? (int)(sum[s] / cnt[s]) : 0;
        col->rise_x = cnt[0] && cnt[1] && abs(hgt[1] - hgt[0]) <= rise_max ? hgt[1] - hgt[0] : 0;   /* x1 side - x0 side */
        /* the heights along a side are not level, so a copy is raised by how much they differ (both sides of
         * the column): a copy lower than the edge it meets shows the edge's cliff, black, to a camera outside
         * the area; a little higher only hides a sliver of the ground behind it */
        for (int s = 0; s < 4; s++) if (!cnt[s]) lo[s] = hi[s] = 0;
        col->slack_x = (hi[0] - lo[0]) + (hi[1] - lo[1]);
        col->slack_z = (hi[2] - lo[2]) + (hi[3] - lo[3]);
        if (col->slack_x < SLACK_MIN) col->slack_x = SLACK_MIN;
        if (col->slack_x > SLACK_MAX) col->slack_x = SLACK_MAX;
        if (col->slack_z < SLACK_MIN) col->slack_z = SLACK_MIN;
        if (col->slack_z > SLACK_MAX) col->slack_z = SLACK_MAX;
        col->rise_z = cnt[2] && cnt[3] && abs(hgt[3] - hgt[2]) <= rise_max ? hgt[3] - hgt[2] : 0;
    }
}

/* the area has ground of its own on more than half of the box */
static int covered(int x0, int x1, int z0, int z1) {
    int64_t area = (int64_t)(x1 - x0) * (z1 - z0), on = 0;
    for (int k = 0; k < ncols; k++) {
        const Column *c = &cols[k];
        int ox = (x1 < c->x1 ? x1 : c->x1) - (x0 > c->x0 ? x0 : c->x0);
        int oz = (z1 < c->z1 ? z1 : c->z1) - (z0 > c->z0 ? z0 : c->z0);
        if (c->count && ox > 0 && oz > 0) on += (int64_t)ox * oz;
    }
    return on * 2 > area;
}

/* Which outward offsets survive the terrain overlap test. This depends on the
 * area's model and overlap, while the camera still picks the copies every frame. */
static struct {
    uint64_t uncovered;
    int ex, ez, sx, sz;
} edge_cols[MAX_COLS];

static void build_edge_columns(int overlap) {
    for (int k = 0; k < ncols; k++) {
        const Column *col = &cols[k];
        edge_cols[k].uncovered = 0;
        if (!col->count) continue;
        int ex = find_col(col->x + CELL, col->z) < 0 ? 1 : find_col(col->x - CELL, col->z) < 0 ? -1 : 0;
        int ez = find_col(col->x, col->z + CELL) < 0 ? 1 : find_col(col->x, col->z - CELL) < 0 ? -1 : 0;
        int sx = col->x1 - col->x0, sz = col->z1 - col->z0;
        if ((!ex && !ez) || sx < 200 || sz < 200) continue;
        if (abs(sx - CELL) <= 200) sx = CELL;
        if (abs(sz - CELL) <= 200) sz = CELL;
        edge_cols[k].ex = ex; edge_cols[k].ez = ez;
        edge_cols[k].sx = sx; edge_cols[k].sz = sz;
        for (int a = 0; a <= (ex ? REACH : 0); a++)
            for (int b = 0; b <= (ez ? REACH : 0); b++) {
                if (!a && !b) continue;
                int dx = ex * a * (sx - overlap), dz = ez * b * (sz - overlap);
                if (!covered(col->x0 + dx, col->x1 + dx, col->z0 + dz, col->z1 + dz))
                    edge_cols[k].uncovered |= UINT64_C(1) << (a * (REACH + 1) + b);
            }
    }
}

typedef struct { int32_t r[9], t[3], h, left, right, top, bottom; } View;   /* bounds: projection units about the centre */

#ifdef __3DS__
/* ARMv6 has no 64x64 multiply: int64 * int64 expands to ~10 instructions, and in_view runs thousands
 * of times per frame. When the view matrix is small (|r| <= 2^16, |t| <= 2^24, set by read_view) and
 * the box is near the origin, every product fits int32 operands -> single smull/umull each, and the
 * arithmetic is exact in both widths, so the result is identical. view_small/IVRANGE pick the path.
 * PC keeps the original int64 body below (x86-64 has a native 64x64 multiply; nothing to gain). */
static int view_small;
#define IVRANGE(p) ((uint32_t)((p) + (1 << 17)) < (uint32_t)(1 << 18))
/* PERF19: with |r| < 2^13, |coordinates| <= 2^15, |t| <= 2^19, h and the bounds < 2^10 every value
 * below fits in 32 bits: a corner's sum < 3 * 2^28, its view coordinate < 2^19 + 2^18, times h or a
 * bound < 2^30 */
static int view_tiny;
#define IVTINY(p) ((uint32_t)((p) + (1 << 15)) <= (uint32_t)(1 << 16))

/* in_view, all of it in 32 bits. The sides matter only with no corner behind, so the depths come first. */
static int in_view32(const View *v, int x0, int x1, int y0, int y1, int z0, int z1,
                     int32_t left, int32_t right, int32_t top, int32_t bottom) {
    const int32_t *r = v->r;
    const int32_t zx[2] = {r[6] * x0, r[6] * x1}, zy[2] = {r[7] * y0, r[7] * y1}, zz[2] = {r[8] * z0, r[8] * z1};
    int32_t vz[8], depth = 0x7FFFFFFF;
    int behind = 0;
    for (int k = 0; k < 8; k++) {
        const int32_t d = vz[k] = v->t[2] + ((zx[k & 1] + zy[k >> 2] + zz[(k >> 1) & 1]) >> 12);
        if (d < 64) behind = 1;
        else if (d < depth) depth = d;
    }
    if (depth == 0x7FFFFFFF) return -1;
    if (behind) return depth;
    /* out on the left: s <= (left - 1) z for left <= 0 and s < left z above; and so on */
    const int32_t h = v->h;
    const int32_t la = left <= 0, ta = top <= 0, ra = right >= 0, ba = bottom >= 0;
    const int32_t xx[2] = {r[0] * x0, r[0] * x1}, xy[2] = {r[1] * y0, r[1] * y1}, xz[2] = {r[2] * z0, r[2] * z1};
    int l = 1, o = 1;
    for (int k = 0; k < 8 && (l | o); k++) {
        const int32_t s = (v->t[0] + ((xx[k & 1] + xy[k >> 2] + xz[(k >> 1) & 1]) >> 12)) * h;
        if (s >= (left - la) * vz[k] + la) l = 0;
        if (s <= (right + ra) * vz[k] - ra) o = 0;
    }
    if (l | o) return -1;
    const int32_t yx[2] = {r[3] * x0, r[3] * x1}, yy[2] = {r[4] * y0, r[4] * y1}, yz[2] = {r[5] * z0, r[5] * z1};
    l = o = 1;
    for (int k = 0; k < 8 && (l | o); k++) {
        const int32_t s = (v->t[1] + ((yx[k & 1] + yy[k >> 2] + yz[(k >> 1) & 1]) >> 12)) * h;
        if (s >= (top - ta) * vz[k] + ta) l = 0;
        if (s <= (bottom + ba) * vz[k] - ba) o = 0;
    }
    return l | o ? -1 : depth;
}

/* 1: in_view is -1 for every box inside the box (middle c, half sizes hs). The true (unrounded) view
 * coordinates are linear, so what holds at the corners holds inside; the rounding (down, by less
 * than 1 each) is covered by the slack: a corner's s < s + h, z < z + 1, and the same inside. */
static int none_in_view(const View *v, const int c[3], const int hs[3]) {
    if (!view_tiny) return 0;
    const int32_t *r = v->r;
    int32_t x[3][2];
    for (int a = 0; a < 3; a++) {
        x[a][0] = c[a] - hs[a] - 1; x[a][1] = c[a] + hs[a] + 1;      /* (the middle is rounded) */
        if (!IVTINY(x[a][0]) || !IVTINY(x[a][1])) return 0;
    }
    const int32_t h = v->h, left = v->left - MARGIN - 1, right = v->right + MARGIN + 1;
    const int32_t top = v->top - MARGIN - 1, bottom = v->bottom + MARGIN + 1;
    int far_ = 1, near_ = 1, l = 1, o = 1, u = 1, d = 1;
    for (int k = 0; k < 8 && (near_ | (far_ & (l | o | u | d))); k++) {
        const int32_t px = x[0][k & 1], py = x[1][k >> 2], pz = x[2][(k >> 1) & 1];
        const int32_t z = v->t[2] + ((r[6] * px + r[7] * py + r[8] * pz) >> 12);
        if (z >= 64) near_ = 0;
        if (z < 65) far_ = 0;
        const int32_t sx = (v->t[0] + ((r[0] * px + r[1] * py + r[2] * pz) >> 12)) * h;
        const int32_t sy = (v->t[1] + ((r[3] * px + r[4] * py + r[5] * pz) >> 12)) * h;
        if (sx - left * z > -h - 2 * abs(left)) l = 0;
        if (sx - right * z < h + 2 * abs(right)) o = 0;
        if (sy - top * z > -h - 2 * abs(top)) u = 0;
        if (sy - bottom * z < h + 2 * abs(bottom)) d = 0;
    }
    return near_ | (far_ & (l | o | u | d));
}
#endif

/* the depth of the box (x0..x1, y0..y1, z0..z1) if it can be in the picture, else -1 */
static int in_view(const View *v, int x0, int x1, int y0, int y1, int z0, int z1) {
    int out_l = 1, out_r = 1, out_u = 1, out_d = 1, depth = 0x7FFFFFFF, front = 0, behind = 0;
    int left = v->left - MARGIN, top = v->top - MARGIN;
    int right = v->right + MARGIN, bottom = v->bottom + MARGIN;
    /* Compare against the projected bounds before dividing. Adjust each bound
     * to reproduce the original signed division, which truncates toward zero. */
    int left_adjust = left <= 0, top_adjust = top <= 0;
    int right_adjust = right >= 0, bottom_adjust = bottom >= 0;
#ifdef __3DS__
    int fast = view_small && IVRANGE(x0) && IVRANGE(x1) && IVRANGE(y0) && IVRANGE(y1) && IVRANGE(z0) && IVRANGE(z1);
    if (g_3ds_gpuprof) { if (fast) g_3ds_ef_vfast++; else g_3ds_ef_vslow++; }
    if (view_tiny && IVTINY(x0) && IVTINY(x1) && IVTINY(y0) && IVTINY(y1) && IVTINY(z0) && IVTINY(z1))
        return in_view32(v, x0, x1, y0, y1, z0, z1, left, right, top, bottom);
#endif
#ifdef __3DS__
    /* PERF18: each corner's products, made once per coordinate (a box has two values of each) and
     * summed per corner: the same exact int64 sums, 18 multiplies instead of up to 72 */
    int64_t px[2][3], py[2][3], pz[2][3];
    if (fast)
        for (int r = 0; r < 3; r++) {
            px[0][r] = (int64_t)v->r[r * 3] * x0;
            px[1][r] = (int64_t)v->r[r * 3] * x1;
            py[0][r] = (int64_t)v->r[r * 3 + 1] * y0;
            py[1][r] = (int64_t)v->r[r * 3 + 1] * y1;
            pz[0][r] = (int64_t)v->r[r * 3 + 2] * z0;
            pz[1][r] = (int64_t)v->r[r * 3 + 2] * z1;
        }
#endif
    for (int k = 0; k < 8; k++) {
#ifdef __3DS__
        if (fast) {
            const int bx = k & 1, bz = (k >> 1) & 1, by = (k >> 2) & 1;
            int64_t vz = (int64_t)v->t[2] + ((px[bx][2] + py[by][2] + pz[bz][2]) >> 12);
            if (vz < 64) { behind = 1; continue; }
            front = 1;
            if (vz < depth) depth = (int)vz;
            if (!behind && (out_l || out_r)) {
                int64_t vx = (int64_t)v->t[0] + ((px[bx][0] + py[by][0] + pz[bz][0]) >> 12);
                int64_t sx = (int64_t)(int32_t)vx * v->h;
                if (sx >= (int64_t)(int32_t)(left - left_adjust) * (int32_t)vz + left_adjust) out_l = 0;
                if (sx <= (int64_t)(int32_t)(right + right_adjust) * (int32_t)vz - right_adjust) out_r = 0;
            }
            if (!behind && (out_u || out_d)) {
                int64_t vy = (int64_t)v->t[1] + ((px[bx][1] + py[by][1] + pz[bz][1]) >> 12);
                int64_t sy = (int64_t)(int32_t)vy * v->h;
                if (sy >= (int64_t)(int32_t)(top - top_adjust) * (int32_t)vz + top_adjust) out_u = 0;
                if (sy <= (int64_t)(int32_t)(bottom + bottom_adjust) * (int32_t)vz - bottom_adjust) out_d = 0;
            }
            continue;
        }
#endif
        int64_t x = k & 1 ? x1 : x0, z = k & 2 ? z1 : z0, y = k & 4 ? y1 : y0;
        int64_t vz = v->t[2] + ((v->r[6] * x + v->r[7] * y + v->r[8] * z) >> 12);
        if (vz < 64) { behind = 1; continue; }            /* near or behind: the sides can't rule it out */
        front = 1;
        if (vz < depth) depth = (int)vz;
        if (!behind && (out_l || out_r)) {
            int64_t vx = v->t[0] + ((v->r[0] * x + v->r[1] * y + v->r[2] * z) >> 12);
            int64_t sx = vx * v->h;
            if (sx >= (left - left_adjust) * vz + left_adjust) out_l = 0;
            if (sx <= (right + right_adjust) * vz - right_adjust) out_r = 0;
        }
        if (!behind && (out_u || out_d)) {
            int64_t vy = v->t[1] + ((v->r[3] * x + v->r[4] * y + v->r[5] * z) >> 12);
            int64_t sy = vy * v->h;
            if (sy >= (top - top_adjust) * vz + top_adjust) out_u = 0;
            if (sy <= (bottom + bottom_adjust) * vz - bottom_adjust) out_d = 0;
        }
    }
    if (!front || (!behind && (out_l || out_r || out_u || out_d))) return -1;
    return depth;
}

static int by_depth(const void *a, const void *b) {
    return ((const Copy *)a)->depth - ((const Copy *)b)->depth;
}

static int outdoor(int kind) {
    for (size_t i = 0; i < sizeof outdoor_kinds / sizeof outdoor_kinds[0]; i++)
        if (outdoor_kinds[i] == kind) return 1;
    return 0;
}

/* the area's identity: a hash of its n objects (table), their points and some of its data. Every area is
 * loaded at the same place, so this tells them apart; the files of an authored extension are named by it. */
static uint32_t area_hash_of(uint32_t table, uint32_t points, int n) {
    uint32_t hash = 2166136261u;
    for (uint32_t a = 0; a < 28u * (uint32_t)n; a += 4) hash = (hash ^ MEM_R32(table + a)) * 16777619u;
    for (uint32_t a = 0; a < 8u * (uint32_t)n; a += 4) hash = (hash ^ MEM_R32(points + a)) * 16777619u;
    uint32_t last = table + 28u * (uint32_t)(n - 1), verts = table + MEM_R32(last), prims = table + MEM_R32(last + 16);
    for (uint32_t a = 0; a < 64; a += 4) hash = (hash ^ MEM_R32(verts + a) ^ MEM_R32(prims + a)) * 16777619u;
    return hash;
}

/* ---- EF_EXPORT=<folder>: the area's whole model written out, to author an extension of it in Blender.
 * Once per area (its hash), EXPORT_DELAY frames after it is first drawn (also the delay of the extension's second look) (its textures are in VRAM by then),
 * into <folder>, which must exist, as <hash>.json (everything, exact: the model's vertex pool, each polygon's
 * vertices in the game's order, UVs, texture page, CLUT, blend, colours), <hash>.obj + <hash>.mtl (the same
 * to look at: y down, game units, a quad's corners in the order 0 1 3 2 because the game's are a Z) and
 * <hash>_t<tsb>_c<cba>.png (the 256 x 256 texels a polygon with that texture page and CLUT reads, from
 * VRAM). Reads memory and VRAM only, so the game plays as before. Not part of any recording. */
#define EXPORT_DELAY 60
#define EXPORT_AREAS 64
#define EXPORT_VERTS (1 << 18)

typedef MgPoly XPoly;
typedef struct { uint32_t addr; int idx; } XSlot;

static const char *export_dir(void) {
    static const char *dir;
    static int read;
    if (!read) { dir = getenv("EF_EXPORT"); if (dir && !*dir) dir = NULL; read = 1; }
    return dir;
}

/* 1 on the frame this area is to be written: once per hash, EXPORT_DELAY calls after it was first seen */
static int export_due(uint32_t hash) {
    static uint32_t cur, done[EXPORT_AREAS];
    static int calls, ndone;
    if (hash != cur) { cur = hash; calls = 0; }
    for (int i = 0; i < ndone; i++) if (done[i] == hash) return 0;
    if (++calls < EXPORT_DELAY) return 0;
    if (ndone < EXPORT_AREAS) done[ndone++] = hash;
    return 1;
}

/* the 256 x 256 texels that texture page tsb shows through the palette at cba, as the GPU reads VRAM:
 * a halfword is 4 (4-bit), 2 (8-bit) or 1 (15-bit) texels, the palette entry 0 is transparent */
static void page_texels(const uint16_t *vr, int tsb, int cba, uint16_t *out) {
    int depth = (tsb >> 7) & 3, px0 = (tsb & 15) * 64, py0 = ((tsb >> 4) & 1) * 256;
    const uint16_t *pal = vr + (size_t)((cba >> 6) & 511) * 1024;
    int cx = (cba & 63) * 16;
    for (int y = 0; y < 256; y++) {
        const uint16_t *row = vr + (size_t)((py0 + y) & 511) * 1024;
        for (int x = 0; x < 256; x++) {
            uint16_t t;
            if (depth == 0) t = pal[(cx + ((row[(px0 + (x >> 2)) & 1023] >> (4 * (x & 3))) & 15)) & 1023];
            else if (depth == 1) t = pal[(cx + ((row[(px0 + (x >> 1)) & 1023] >> (8 * (x & 1))) & 255)) & 1023];
            else t = row[(px0 + x) & 1023];
            out[y * 256 + x] = t;
        }
    }
}

/* the area's whole model as arrays (every polygon of every object, the shared vertex pool once): 1 made (free it
 * with gather_free), 0 if the area is not what it should be or memory is short */
static int gather(uint32_t table, uint32_t points, int n, MgModel *m, int *unknown_out, int *skipped_out) {
    (void)points;
    int32_t total = 0;
    for (int i = 0; i < n; i++) total += (int32_t)MEM_R32(table + 28u * (uint32_t)i + 20u);
    if (total < 0 || total > 1000000) return 0;
    XPoly *xp = calloc((size_t)total + 1, sizeof *xp);
    XSlot *slots = calloc(2 * EXPORT_VERTS, sizeof *slots);
    int16_t (*vert)[3] = malloc(EXPORT_VERTS * sizeof *vert);
    if (!xp || !slots || !vert) { free(xp); free(slots); free(vert); return 0; }
    int nx = 0, nvert = 0, unknown = 0, skipped = 0;

    for (int i = 0; i < n; i++) {
        uint32_t obj = table + 28u * (uint32_t)i, verts = table + MEM_R32(obj), off = MEM_R32(obj + 16);
        int32_t np = (int32_t)MEM_R32(obj + 20);
        for (int j = 0; j < np; j++) {
            uint32_t p = table + off, h = MEM_R32(p);
            int vo[4], size = packet(h, vo);
            if (!size) {                                   /* a kind of polygon the renderer's list lacks: the rest can't be walked */
                static int told;
                if (told++ < 8) LOGW("area export: object %d polygon %d has header %08x, kind unknown", i, j, h);
                unknown += np - j;
                break;
            }
            XPoly *q = &xp[nx];
            int mode = (int)(h >> 24), tex = (mode & 4) != 0, gour = (mode & 0x10) != 0, nv = vo[3] >= 0 ? 4 : 3, ok = 1;
            q->obj = i; q->hdr = h; q->nv = nv; q->tex = tex;
            for (int k = 0; k < nv && ok; k++) {
                uint32_t addr = verts + 8u * MEM_R16(p + (uint32_t)vo[k]);
                uint32_t s = ((addr >> 3) * 2654435761u) % (2 * EXPORT_VERTS);
                while (slots[s].addr && slots[s].addr != addr) s = (s + 1) % (2 * EXPORT_VERTS);
                if (!slots[s].addr) {
                    if (nvert >= EXPORT_VERTS) { ok = 0; break; }
                    slots[s].addr = addr;
                    slots[s].idx = nvert;
                    for (int a = 0; a < 3; a++) vert[nvert][a] = (int16_t)MEM_R16(addr + 2u * (uint32_t)a);
                    nvert++;
                }
                q->vi[k] = slots[s].idx;
            }
            if (!ok) { skipped++; off += (uint32_t)size; continue; }
            /* textured: the corners' u, v words (4 bytes each, from +4: the CLUT after corner 0's u, v, the
             * texture page after corner 1's), then the colours (one, or one a corner if gouraud), then the
             * vertex numbers; untextured: the colours right after the header */
            if (tex) {
                for (int k = 0; k < nv; k++) { q->uv[k][0] = (int)MEM_R8(p + 4u + 4u * (uint32_t)k); q->uv[k][1] = (int)MEM_R8(p + 5u + 4u * (uint32_t)k); }
                q->cba = (int)MEM_R16(p + 6u);
                q->tsb = (int)MEM_R16(p + 10u);
            }
            q->ncol = gour ? nv : 1;
            for (int k = 0; k < q->ncol; k++) {
                uint32_t co = p + (tex ? 4u + 4u * (uint32_t)nv : 4u) + 4u * (uint32_t)k;
                for (int a = 0; a < 3; a++) q->col[k][a] = (uint8_t)MEM_R8(co + (uint32_t)a);
            }
            nx++;
            off += (uint32_t)size;
        }
    }
    free(slots);
    m->vert = vert; m->nvert = nvert; m->poly = xp; m->npoly = nx;
    *unknown_out = unknown; *skipped_out = skipped;
    return 1;
}

static void gather_free(MgModel *m) { free(m->vert); free(m->poly); memset(m, 0, sizeof *m); }

/* ---- the extension made at run time (mapgen.c) from the area's model, once per area, GEN_DELAY calls after it is
 * first drawn: by then its textures are in VRAM, which two of the passes look at (until then the procedural copies are
 * drawn). The texels of a texture page + CLUT are read from VRAM once and kept while it runs. */
typedef struct { int tsb, cba; uint16_t *texels; } TexCache;
static TexCache texcache[64];
static int ntexcache;

static const uint16_t *vram_texels(int tsb, int cba, void *user) {
    (void)user;
    const uint16_t *vr = gpu_vram();
    if (!vr) return NULL;
    for (int i = 0; i < ntexcache; i++) if (texcache[i].tsb == tsb && texcache[i].cba == cba) return texcache[i].texels;
    if (ntexcache >= 64) return NULL;
    uint16_t *t = malloc(256 * 256 * sizeof *t);
    if (!t) return NULL;
    page_texels(vr, tsb, cba, t);
    texcache[ntexcache].tsb = tsb; texcache[ntexcache].cba = cba; texcache[ntexcache].texels = t;
    return texcache[ntexcache++].texels;
}

static void texcache_free(void) {
    for (int i = 0; i < ntexcache; i++) free(texcache[i].texels);
    ntexcache = 0;
}

/* the generated extension of the area in memory: 1 made */
static int generate_ext(uint32_t table, uint32_t points, int n, uint32_t hash, int kind, Ext *out) {
    MgModel m;
    int unknown, skipped, ok = 0;
    memset(out, 0, sizeof *out);
    if (!gather(table, points, n, &m, &unknown, &skipped)) return 0;
    if (unknown || skipped) LOGW("map extension %08x: %d polygons of unknown kinds, %d skipped: not generated", hash, unknown, skipped);
    else ok = mg_generate(&m, kind, hash, vram_texels, NULL, out);
    gather_free(&m);
    texcache_free();
    return ok;
}

static void area_export(const char *dir, uint32_t table, uint32_t points, int n, uint32_t hash, int kind) {
    char path[1024];
    MgModel model;
    int unknown, skipped;
    if (!gather(table, points, n, &model, &unknown, &skipped)) return;
    XPoly *xp = model.poly;
    int16_t (*vert)[3] = model.vert;
    int nx = model.npoly, nvert = model.nvert;

    /* the textures the polygons read */
    static uint16_t texels[256 * 256];
    const uint16_t *vr = gpu_vram();
    int ntex = 0, tex_tsb[512], tex_cba[512];
    for (int i = 0; i < nx; i++) {
        if (!xp[i].tex) continue;
        int k = 0, key = xp[i].tsb & 0x1FF;
        while (k < ntex && !(tex_tsb[k] == key && tex_cba[k] == xp[i].cba)) k++;
        if (k == ntex && ntex < 512) { tex_tsb[ntex] = key; tex_cba[ntex] = xp[i].cba; ntex++; }
    }
    int pngs = 0;
    for (int k = 0; k < ntex && vr; k++) {
        page_texels(vr, tex_tsb[k], tex_cba[k], texels);
        snprintf(path, sizeof path, "%s/%08x_t%03x_c%04x.png", dir, hash, tex_tsb[k], tex_cba[k]);
        pngs += texpack_write_png(path, 256, 256, texels);
    }

    /* <hash>.json: exact integers, one polygon a line */
    snprintf(path, sizeof path, "%s/%08x.json", dir, hash);
    FILE *f = fopen(path, "w");
    if (!f) { LOGW("area export: can't write %s (the folder must exist)", path); gather_free(&model); return; }
    fprintf(f, "{\"format\": \"hmbtn-area/1\", \"hash\": \"%08x\", \"kind\": %d, \"grid\": %d, \"unknown_polygons\": %d, \"skipped_polygons\": %d,\n", hash, kind, CELL, unknown, skipped);
    fprintf(f, " \"note\": \"game units, y down; a polygon's vertices are in the game's order (a quad is a Z: 0 1 2 3, edges 0-1 1-3 3-2 2-0)\",\n \"points\": [");
    for (int i = 0; i < n; i++)
        fprintf(f, "%s[%d,%d,%d]", i ? "," : "", (int16_t)MEM_R16(points + 8u * (uint32_t)i), (int16_t)MEM_R16(points + 8u * (uint32_t)i + 2u), (int16_t)MEM_R16(points + 8u * (uint32_t)i + 4u));
    fprintf(f, "],\n \"vertices\": [");
    for (int i = 0; i < nvert; i++) fprintf(f, "%s[%d,%d,%d]", i ? "," : "", vert[i][0], vert[i][1], vert[i][2]);
    fprintf(f, "],\n \"textures\": [");
    for (int k = 0; k < ntex; k++)
        fprintf(f, "%s\n  {\"tsb\": %d, \"cba\": %d, \"file\": \"%08x_t%03x_c%04x.png\", \"page\": [%d,%d], \"clut\": [%d,%d], \"bits\": %d}", k ? "," : "",
                tex_tsb[k], tex_cba[k], hash, tex_tsb[k], tex_cba[k], (tex_tsb[k] & 15) * 64, ((tex_tsb[k] >> 4) & 1) * 256, (tex_cba[k] & 63) * 16, (tex_cba[k] >> 6) & 511,
                (tex_tsb[k] >> 7 & 3) == 0 ? 4 : (tex_tsb[k] >> 7 & 3) == 1 ? 8 : 16);
    fprintf(f, "],\n \"polys\": [");
    for (int i = 0; i < nx; i++) {
        const XPoly *q = &xp[i];
        fprintf(f, "%s\n  {\"obj\": %d, \"mode\": %d, \"flag\": %d, \"lo\": %d, \"v\": [", i ? "," : "", q->obj, (int)(q->hdr >> 24), (int)((q->hdr >> 16) & 0xFF), (int)(q->hdr & 0xFFFF));
        for (int k = 0; k < q->nv; k++) fprintf(f, "%s%d", k ? "," : "", q->vi[k]);
        fprintf(f, "], \"rgb\": [");
        for (int k = 0; k < q->ncol; k++) fprintf(f, "%s[%d,%d,%d]", k ? "," : "", q->col[k][0], q->col[k][1], q->col[k][2]);
        fprintf(f, "]");
        if (q->tex) {
            fprintf(f, ", \"uv\": [");
            for (int k = 0; k < q->nv; k++) fprintf(f, "%s[%d,%d]", k ? "," : "", q->uv[k][0], q->uv[k][1]);
            fprintf(f, "], \"tsb\": %d, \"cba\": %d, \"abr\": %d, \"semi\": %d", q->tsb, q->cba, (q->tsb >> 5) & 3, (int)((q->hdr >> 25) & 1));
        }
        fprintf(f, "}");
    }
    fprintf(f, "\n ]}\n");
    fclose(f);

    /* <hash>.mtl and <hash>.obj, to look at */
    snprintf(path, sizeof path, "%s/%08x.mtl", dir, hash);
    if ((f = fopen(path, "w")) != NULL) {
        for (int k = 0; k < ntex; k++)
            fprintf(f, "newmtl t%03x_c%04x\nKd 1 1 1\nmap_Kd %08x_t%03x_c%04x.png\nmap_d %08x_t%03x_c%04x.png\n\n", tex_tsb[k], tex_cba[k], hash, tex_tsb[k], tex_cba[k], hash, tex_tsb[k], tex_cba[k]);
        static uint32_t seen[4096];
        int nseen = 0;
        for (int i = 0; i < nx; i++) {
            if (xp[i].tex) continue;
            uint32_t col = (uint32_t)xp[i].col[0][0] << 16 | (uint32_t)xp[i].col[0][1] << 8 | xp[i].col[0][2];
            int k = 0;
            while (k < nseen && seen[k] != col) k++;
            if (k < nseen || nseen >= 4096) continue;
            seen[nseen++] = col;
            fprintf(f, "newmtl c%06x\nKd %.3f %.3f %.3f\n\n", col, xp[i].col[0][0] / 255.0, xp[i].col[0][1] / 255.0, xp[i].col[0][2] / 255.0);
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/%08x.obj", dir, hash);
    if ((f = fopen(path, "w")) != NULL) {
        fprintf(f, "# area kind %d, hash %08x: %d objects, %d vertices, %d polygons (%d of unknown kinds)\n# game units, y down; <hash>.json is the exact version\nmtllib %08x.mtl\n", kind, hash, n, nvert, nx, unknown, hash);
        for (int i = 0; i < nvert; i++) fprintf(f, "v %d %d %d\n", vert[i][0], vert[i][1], vert[i][2]);
        static const int zorder[4] = {0, 1, 3, 2};
        int vt = 0, cur = -1;
        for (int i = 0; i < nx; i++) {
            const XPoly *q = &xp[i];
            if (q->obj != cur) {
                cur = q->obj;
                fprintf(f, "o cell_%d_%d_%d\n", cur, (int16_t)MEM_R16(points + 8u * (uint32_t)cur), (int16_t)MEM_R16(points + 8u * (uint32_t)cur + 4u));
            }
            if (q->tex) {
                fprintf(f, "usemtl t%03x_c%04x\n", q->tsb & 0x1FF, q->cba);
                for (int k = 0; k < q->nv; k++) fprintf(f, "vt %.6f %.6f\n", q->uv[k][0] / 256.0, 1.0 - q->uv[k][1] / 256.0);
            } else
                fprintf(f, "usemtl c%06x\n", (uint32_t)q->col[0][0] << 16 | (uint32_t)q->col[0][1] << 8 | q->col[0][2]);
            fprintf(f, "f");
            for (int k = 0; k < q->nv; k++) {
                int m = q->nv == 4 ? zorder[k] : k;
                if (q->tex) fprintf(f, " %d/%d", q->vi[m] + 1, vt + m + 1);
                else fprintf(f, " %d", q->vi[m] + 1);
            }
            fprintf(f, "\n");
            if (q->tex) vt += q->nv;
        }
        fclose(f);
    }
    LOGI("area export: kind %d hash %08x: %d objects, %d vertices, %d polygons (%d unknown, %d skipped), %d textures -> %s", kind, hash, n, nvert, nx, unknown, skipped, pngs, dir);
    gather_free(&model);

    /* <hash>.base.hmx: the extension the game makes of this area itself (before any <hash>.hmxp), to import into Blender */
    Ext base;
    if (generate_ext(table, points, n, hash, kind, &base)) {
        uint8_t *bytes;
        size_t size;
        if (mg_pack(&base, hash, &bytes, &size)) {
            snprintf(path, sizeof path, "%s/%08x.base.hmx", dir, hash);
            if ((f = fopen(path, "wb")) != NULL) { fwrite(bytes, 1, size, f); fclose(f); LOGI("area export: %d extension polygons -> %s", base.npolys, path); }
            free(bytes);
        }
        mg_free(&base);
    } else LOGW("area export: the generator made nothing for %08x (kind %d)", hash, kind);
}

/* ---- the extension of the area (mapext = 1, with widescreen): an authored textures/maps/<hash>.hmx
 * (tools/blender/hmbtn_area.py), else the one mapgen.c makes of the area's model (+ <hash>.hmxp, fixes by hand): polygons
 * in the area's own coordinates, with the game's own texture pages and CLUTs, drawn instead of the procedural copies. One at a time through 8001C37C like the copies: the polygon is written as a
 * TMD packet (gouraud textured, 3 or 4 corners) below the object, which is an object of one polygon. Format:
 * "HMX1", u32 hash, u32 nverts, u32 npolys, nverts x {i16 x, y, z, 0}, npolys x 40 bytes (u32 header, u16 v[4],
 * u8 uv[4][2], u16 tsb, u16 cba, u8 rgb[4][3], u8 nv, 3 pad). */
#define EXT_MAX_POLYS 65536
typedef struct { int depth, idx; } ExtDraw;

static Ext ext;
static uint32_t ext_hash;
static int ext_tried, ext_wait, ext_check;  /* calls still to wait before the generator runs / before it runs again to check its textures were in VRAM */
static uint32_t ext_sum;                    /* checksum of the generated extension, before any patch */

static void ext_free(void) {
    mg_free(&ext);
    memset(&ext, 0, sizeof ext);
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = len > 0 && len < (64 << 20) ? malloc((size_t)len) : NULL;
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f);
    *size = b ? (size_t)len : 0;
    return b;
}

/* generate the extension of the area into *out and apply textures/maps/<hash>.hmxp; *sum is a checksum of what was generated */
static int make_ext(uint32_t table, uint32_t points, int n, uint32_t hash, int kind, Ext *out, uint32_t *sum, int verbose) {
    if (!generate_ext(table, points, n, hash, kind, out)) return 0;
    uint8_t *pk;
    size_t pks;
    uint32_t fnv = 2166136261u;
    if (mg_pack(out, hash, &pk, &pks)) { for (size_t i = 0; i < pks; i++) fnv = (fnv ^ pk[i]) * 16777619u; free(pk); }
    *sum = fnv;
    if (verbose) LOGI("map extension: %d polygons made for area %08x (kind %d, checksum %08x)", out->npolys, hash, kind, fnv);
    char path[1200];
    size_t size;
    snprintf(path, sizeof path, "%stextures/maps/%08x.hmxp", exe_dir_path(), hash);
    uint8_t *patch = read_file(path, &size);
    if (patch) {
        MgPatchStats st;
        if (mg_patch_apply(out, patch, size, hash, &st)) {
            if (verbose) LOGI("map extension: patch %s: %d vertices moved, %d UVs set, %d polygons left out, %d added (%d polygons now)", path, st.moved, st.uvs, st.removed, st.added, out->npolys);
        } else if (verbose) LOGW("map extension: patch %s is not a patch for this area, ignored", path);
        free(patch);
    }
    return 1;
}

/* the area's extension (NULL: none yet, or none). In order: an authored textures/maps/<hash>.hmx (EF_NO_HMX=1 ignores
 * them: to try the generator where there is one); else the one mapgen.c makes of the area's own model on its first draw (the procedural copies for good if it fails or is
 * too big), with the hand-made fixes of textures/maps/<hash>.hmxp applied, and checked again EXPORT_DELAY calls later. Nothing generated is stored. */
static const Ext *ext_for(uint32_t hash, uint32_t table, uint32_t points, int n, int kind) {
    if (!ext_tried || ext_hash != hash) {
        ext_free();
        ext_tried = 1;
        ext_hash = hash;
        ext_wait = 1;
        ext_check = 0;
        char path[1200];
        snprintf(path, sizeof path, "%stextures/maps/%08x.hmx", exe_dir_path(), hash);
        size_t size;
        uint8_t *b = getenv("EF_NO_HMX") ? NULL : read_file(path, &size);
        if (b) {
            if (mg_unpack(b, size, hash, &ext)) { LOGI("map extension: %d polygons from %s", ext.npolys, path); ext_wait = 0; }
            else LOGW("map extension %s: not a valid file for this area", path);
            free(b);
        }
    }
    if (ext_wait && --ext_wait == 0) {
        if (make_ext(table, points, n, hash, kind, &ext, &ext_sum, 1)) ext_check = EXPORT_DELAY;
        else {
            LOGW("map extension: none made for area %08x (kind %d): the procedural copies", hash, kind);
            mg_free(&ext);
            memset(&ext, 0, sizeof ext);
        }
    } else if (ext_check && --ext_check == 0) {
        /* made on the first draw; the two passes that read textures saw VRAM as it was then: once more, a change replaces it */
        Ext e2;
        uint32_t sum2;
        if (make_ext(table, points, n, hash, kind, &e2, &sum2, 0)) {
            if (sum2 != ext_sum) { LOGW("map extension: area %08x came out different once its textures were in (%d polygons now)", hash, e2.npolys); mg_free(&ext); ext = e2; ext_sum = sum2; }
            else mg_free(&e2);
        }
    }
    return ext.npolys ? &ext : NULL;
}

/* write polygon q as a packet and its corners below the object, and draw it through 8001C37C */
static void ext_poly(CPU *c, uint32_t table, uint32_t obj, const ExtPoly *q) {
    uint32_t va = obj - 0x80u, pa = obj - 0x40u, nv = q->nv;
    for (uint32_t k = 0; k < nv; k++) {
        const int16_t *p = ext.vert[q->v[k]];
        MEM_W16(va + 8u * k, (uint16_t)p[0]); MEM_W16(va + 8u * k + 2u, (uint16_t)p[1]); MEM_W16(va + 8u * k + 4u, (uint16_t)p[2]); MEM_W16(va + 8u * k + 6u, 0);
    }
    MEM_W32(pa, q->hdr);
    for (uint32_t k = 0; k < nv; k++) {
        MEM_W32(pa + 4u + 4u * k, (uint32_t)q->uv[k][0] | (uint32_t)q->uv[k][1] << 8 | (k == 0 ? (uint32_t)q->cba << 16 : k == 1 ? (uint32_t)q->tsb << 16 : 0u));
        MEM_W32(pa + 4u + 4u * nv + 4u * k, (uint32_t)q->rgb[k][0] | (uint32_t)q->rgb[k][1] << 8 | (uint32_t)q->rgb[k][2] << 16);
        MEM_W16(pa + 4u + 8u * nv + 2u * k, (uint16_t)k);
    }
    MEM_W32(obj, va - table);
    MEM_W32(obj + 16, pa - table);
    MEM_W32(obj + 20, 1);
    c->r[4] = table;
    c->r[5] = obj;
    call_addr(c, PART_DRAW);
}

static int by_depth_ext(const void *a, const void *b) {
    return ((const ExtDraw *)a)->depth - ((const ExtDraw *)b)->depth;
}

static void ext_draw(CPU *c, const Ext *e, const View *v, uint32_t table) {
    static ExtDraw list[EXT_MAX_POLYS];
    int n = 0;
    for (int i = 0; i < e->npolys; i++) {
        const int *b = e->poly[i].box;
        int depth = in_view(v, b[0], b[1], b[2], b[3], b[4], b[5]);
        if (depth >= 0) { list[n].depth = depth; list[n].idx = i; n++; }
    }
    if (!n) { if (getenv("EF_DEBUG_EXT")) LOGI("map extension: nothing in view, camera t %d,%d,%d", v->t[0], v->t[1], v->t[2]); return; }
    qsort(list, (size_t)n, sizeof list[0], by_depth_ext);
    static uint8_t *gte_keep;
    if (!gte_keep) gte_keep = malloc(gte_state_size());
    if (!gte_keep) return;
    gte_save_state(gte_keep);
    uint32_t regs[32], hi = c->hi, lo = c->lo, scale = g_cycle_scale, gp = c->r[28];
    uint16_t polys_drawn = MEM_R16(gp + GP_POLYS);
    memcpy(regs, c->r, sizeof regs);
    uint32_t obj = MEM_R32(SAVED_SP) - 0x800u, keep[7];
    for (int k = 0; k < 7; k++) keep[k] = MEM_R32(obj + 4u * k);
    uint32_t set = MEM_R32(DRAW_SET), limit = MEM_R32(set + 292) + PRIM_ROOM - PRIM_KEEP;
    for (int k = 1; k < 7; k++) MEM_W32(obj + 4u * k, MEM_R32(table + 4u * k));   /* the first object's other fields */
    g_cycle_scale = 0;
    int drawn = 0;
    for (int i = 0; i < n; i++, drawn++) {
        if (MEM_R32(set + 280) + 64u > limit) break;
        ext_poly(c, table, obj, &e->poly[list[i].idx]);
    }
    if (getenv("EF_DEBUG_EXT")) LOGI("map extension: %d in view, %d drawn, buffer used %u of %u, camera t %d,%d,%d", n, drawn, MEM_R32(set + 280) - MEM_R32(set + 292), limit - MEM_R32(set + 292), v->t[0], v->t[1], v->t[2]);
    g_cycle_scale = scale;
    for (int k = 0; k < 7; k++) MEM_W32(obj + 4u * k, keep[k]);
    MEM_W16(gp + GP_POLYS, polys_drawn);
    gte_load_state(gte_keep);
    memcpy(c->r, regs, sizeof regs);
    c->hi = hi;
    c->lo = lo;
}

/* ---- parts the game drops while their polygons are in view. The model renderer (8001C0D4) draws a part of the
 * area (a cell of its ground) only if the part's point, one point, is inside four planes through the camera (the
 * test at 8001C1C0, planes at 80061EA8, camera at 80061EC8; the side planes are opened for the wider view). A part
 * is 1600 across: with its point just outside a plane a good part of it is in view and none of it is drawn, which
 * shows as black triangles where the wall of a cliff or the ground meets the top, bottom or a corner of the picture.
 * Here, after the loop, each part the game did not draw whose box is not wholly outside one of the planes is
 * looked at polygon by polygon, and each polygon that is in the picture (the extension's test) is drawn by the
 * renderer's own routine, one at a time, as the loop would have: no game time, the registers, the GTE and the
 * polygon count put back (as the extension below). Whole parts are not drawn: the planes are loose and most of a
 * part is out of the picture, and the primitive buffer (96000 bytes, the game's own drawing in a town street takes
 * 70000 of it) has no room for that; with it full the extension past the edge was left out and the ground there
 * showed as black triangles. PARTS_LEAVE of the buffer stays for the extension. Only with widescreen (the
 * console's own view is as it was). */
#define PART_SEEN 0x8001C1C0u     /* (a point): inside the four planes? */
#define AREA_MODEL 0x80128818u    /* the area's model; +4 its parts' points */
#define PLANES 0x80061EA8u        /* 4 x (x, y, z) halfwords: the normals, 4096 long */
#define CAMERA 0x80061EC8u        /* 3 words: the point the test measures from */
#define PARTS_LEAVE 8000u         /* the primitive buffer's room left for the extension */

static struct { int c[3], h[3]; } part_box[4096];       /* each part's box: middle and half sizes (h < 0: no polygons) */
static uint32_t part_hash;
static int part_n = -1;

static void part_boxes(uint32_t table, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t obj = table + 28u * (uint32_t)i, verts = table + MEM_R32(obj), off = MEM_R32(obj + 16);
        int32_t np = (int32_t)MEM_R32(obj + 20), lo[3] = {99999, 99999, 99999}, hi[3] = {-99999, -99999, -99999};
        for (int j = 0; j < np; j++) {
            int vo[4], size = packet(MEM_R32(table + off), vo);
            if (!size) break;
            for (int k = 0; k < 4 && vo[k] >= 0; k++) {
                uint32_t v = verts + 8u * MEM_R16(table + off + (uint32_t)vo[k]);
                for (int a = 0; a < 3; a++) {
                    int p = (int16_t)MEM_R16(v + 2u * (uint32_t)a);
                    if (p < lo[a]) lo[a] = p;
                    if (p > hi[a]) hi[a] = p;
                }
            }
            off += (uint32_t)size;
        }
        for (int a = 0; a < 3; a++) {
            part_box[i].c[a] = (lo[a] + hi[a]) / 2;
            part_box[i].h[a] = hi[a] < lo[a] ? -1 : (hi[a] - lo[a] + 1) / 2;
        }
    }
}

/* the view the renderer has set up (the GTE's matrix, translation, projection), the picture widened about its centre */
static int read_view(View *v) {
    uint32_t rm[5];
    for (int k = 0; k < 5; k++) rm[k] = gte_read_ctrl(k);
    v->r[0] = (int16_t)rm[0]; v->r[1] = (int16_t)(rm[0] >> 16); v->r[2] = (int16_t)rm[1];
    v->r[3] = (int16_t)(rm[1] >> 16); v->r[4] = (int16_t)rm[2]; v->r[5] = (int16_t)(rm[2] >> 16);
    v->r[6] = (int16_t)rm[3]; v->r[7] = (int16_t)(rm[3] >> 16); v->r[8] = (int16_t)rm[4];
    for (int k = 0; k < 3; k++) v->t[k] = (int32_t)gte_read_ctrl(5 + k);
    v->h = (int32_t)(gte_read_ctrl(26) & 0xFFFFu);
    int32_t ofx = (int32_t)gte_read_ctrl(24) >> 16, ofy = (int32_t)gte_read_ctrl(25) >> 16;
    v->left = -gte_widescreen_widen(ofx);
    v->right = gte_widescreen_widen(320 - ofx);
    v->top = -ofy;
    v->bottom = 240 - ofy;
#ifdef __3DS__
    view_small = 1;
    for (int k = 0; k < 9; k++) if (v->r[k] > (1 << 16) || v->r[k] < -(1 << 16)) view_small = 0;
    for (int k = 0; k < 3; k++) if (v->t[k] > (1 << 24) || v->t[k] < -(1 << 24)) view_small = 0;
    view_tiny = v->h > 0 && v->h < 1024 && abs(v->left) < 900 && abs(v->right) < 900 && abs(v->top) < 900 && abs(v->bottom) < 900;
    for (int k = 0; k < 9; k++) if (v->r[k] >= (1 << 13) || v->r[k] <= -(1 << 13)) view_tiny = 0;
    for (int k = 0; k < 3; k++) if (v->t[k] > (1 << 19) || v->t[k] < -(1 << 19)) view_tiny = 0;
#endif
    return v->h > 0;
}

/* a box (middle c, half sizes h) that is not wholly outside one of the four planes */
static int box_in_planes(const int16_t nrm[4][3], const int32_t cam[3], const int c[3], const int h[3]) {
    for (int k = 0; k < 4; k++) {
        int64_t dot = 0, slack = 0;
        for (int a = 0; a < 3; a++) {
            dot += (int64_t)nrm[k][a] * (cam[a] - c[a]);
            slack += (int64_t)abs(nrm[k][a]) * h[a];
        }
        if (dot + slack < 0) return 0;
    }
    return 1;
}

static void wide_parts(CPU *c) {
    static int off = -1;
    if (off < 0) off = getenv("EF_NO_PARTS") != NULL;
    uint32_t tmd = c->r[19], table = tmd + 12u;                /* s3: the model being drawn */
    if (off || !g_cfg.ws_w || g_view2_run || tmd != MEM_R32(AREA_MODEL)) return;
    int32_t n = (int32_t)MEM_R32(tmd + 8u);
    if (n <= 0 || n > 4096) return;
    uint32_t points = c->r[16] - 8u * (uint32_t)n;             /* s0 walked past the objects' points (as in edge_fill) */
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_n = (uint32_t)n;
    u64 gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    uint32_t hash = area_hash_of(table, points, n);
#ifdef __3DS__
    g_wide_hash = hash; g_wide_hash_set = 1;   /* edge_fill_run reuses it instead of hashing again */
    if (g_3ds_gpuprof) { g_3ds_ef_t_hash += svcGetSystemTick() - gp4_t0; g_3ds_ef_nhash++; }
#endif
    if (hash != part_hash || n != part_n) { part_boxes(table, n); part_hash = hash; part_n = n; }

    int16_t nrm[4][3];
    int32_t cam[3];
    for (int k = 0; k < 4; k++) for (int a = 0; a < 3; a++) nrm[k][a] = (int16_t)MEM_R16(PLANES + 6u * (uint32_t)k + 2u * (uint32_t)a);
    for (int a = 0; a < 3; a++) cam[a] = (int32_t)MEM_R32(CAMERA + 4u * (uint32_t)a);

    int todo[4096], ntodo = 0;
#ifdef __3DS__
    u64 gp4_tp = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    for (int i = 0; i < n; i++)                                /* the part's box is not wholly outside a plane */
        if (part_box[i].h[0] >= 0 && box_in_planes(nrm, cam, part_box[i].c, part_box[i].h)) todo[ntodo++] = i;
#ifdef __3DS__
    if (g_3ds_gpuprof) { g_3ds_ef_t_planes += svcGetSystemTick() - gp4_tp; g_3ds_ef_ntodo = (uint32_t)ntodo; }
#endif
    if (!ntodo) return;

    static uint8_t *gte_keep;
    if (!gte_keep) gte_keep = malloc(gte_state_size());
    if (!gte_keep) return;
    gte_save_state(gte_keep);
    uint32_t regs[32], hi = c->hi, lo = c->lo, scale = g_cycle_scale, gp = c->r[28], sp = c->r[29];
    uint16_t polys_drawn = MEM_R16(gp + GP_POLYS);
    memcpy(regs, c->r, sizeof regs);
    uint32_t obj = MEM_R32(SAVED_SP) - 0x800u, keep[7];        /* below the game's stack: an object of one polygon, as the extension's */
    for (int k = 0; k < 7; k++) keep[k] = MEM_R32(obj + 4u * k);
    /* the primitive buffer is shared with the extension below, which gets its share too */
    uint32_t set = MEM_R32(DRAW_SET), limit = MEM_R32(set + 292) + PRIM_ROOM - PRIM_KEEP - PARTS_LEAVE;
    g_cycle_scale = 0;
    int drawn = 0, npart = 0;
    View view;
#ifdef __3DS__
    u64 gp4_tr = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    if (!read_view(&view)) { g_cycle_scale = scale; return; }
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_t_rv += svcGetSystemTick() - gp4_tr;
#endif
    int cut = 0;
#ifdef __3DS__
    u64 gp4_tt = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    for (int q = 0; q < ntodo; q++) {
        int i = todo[q];
#ifdef __3DS__
        /* PERF19: no polygon of the part can be in view: neither the game's test nor theirs are needed
         * (the last part's test is run all the same: it leaves the stack below as every one would) */
        if (q < ntodo - 1 && none_in_view(&view, part_box[i].c, part_box[i].h)) continue;
#endif
        c->r[29] = sp - 0x80;
        c->r[4] = points + 8u * (uint32_t)i;                   /* the game's own test of the part's point: drawn already if it passes */
#ifdef __3DS__
        g_3ds_ef_seen++;
        {
            u64 gp4_ts = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
            call_addr(c, PART_SEEN);
#ifdef __3DS__
            if (g_3ds_gpuprof) g_3ds_ef_t_seen += svcGetSystemTick() - gp4_ts;
        }
#endif
        if (c->r[2]) continue;
        uint32_t from = table + 28u * (uint32_t)i, verts = table + MEM_R32(from), poff = MEM_R32(from + 16);
        int32_t np = (int32_t)MEM_R32(from + 20), did = 0;
        for (int j = 0; j < np; j++) {                         /* only the polygons that can be in view */
#ifdef __3DS__
            g_3ds_ef_pc++;
#endif
            int vo[4], size = packet(MEM_R32(table + poff), vo), lo3[3] = {99999, 99999, 99999}, hi3[3] = {-99999, -99999, -99999};
            if (!size) break;
            for (int k = 0; k < 4 && vo[k] >= 0; k++) {
                uint32_t v = verts + 8u * MEM_R16(table + poff + (uint32_t)vo[k]);
                for (int a = 0; a < 3; a++) {
                    int pv = (int16_t)MEM_R16(v + 2u * (uint32_t)a);
                    if (pv < lo3[a]) lo3[a] = pv;
                    if (pv > hi3[a]) hi3[a] = pv;
                }
            }
            uint32_t this_off = poff;
            poff += (uint32_t)size;
            if (in_view(&view, lo3[0], hi3[0], lo3[1], hi3[1], lo3[2], hi3[2]) < 0) continue;
            if (MEM_R32(set + 280) + 64u > limit) { cut++; continue; }
            for (int k = 0; k < 7; k++) MEM_W32(obj + 4u * k, MEM_R32(from + 4u * k));
            MEM_W32(obj + 16, this_off);
            MEM_W32(obj + 20, 1);
            c->r[29] = sp - 0x80;
            c->r[4] = table;
            c->r[5] = obj;
            call_addr(c, PART_DRAW);
            drawn++, did = 1;
        }
        npart += did;
    }
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_t_todo += svcGetSystemTick() - gp4_tt;
#endif
    g_cycle_scale = scale;
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_wdrawn += (uint32_t)drawn;
#endif
    if (getenv("EF_DEBUG_PARTS")) LOGI("wide parts: %d of %d parts in the planes by box, %d polygons of %d parts drawn that the game dropped, buffer %u of %u, %d left out for want of room", ntodo, n, drawn, npart, MEM_R32(set + 280) - MEM_R32(set + 292), limit - MEM_R32(set + 292), cut);
    for (int k = 0; k < 7; k++) MEM_W32(obj + 4u * k, keep[k]);
    MEM_W16(gp + GP_POLYS, polys_drawn);
    gte_load_state(gte_keep);
    memcpy(c->r, regs, sizeof regs);
    c->hi = hi;
    c->lo = lo;
}

#ifdef __3DS__
static void edge_fill_run(CPU *c);
void edge_fill(CPU *c) {
    u64 t0 = svcGetSystemTick();
    g_3ds_ef_active = 1;
    edge_fill_run(c);
    g_3ds_ef_active = 0;
    g_3ds_edge_ticks += svcGetSystemTick() - t0;
}
static void edge_fill_run(CPU *c) {
#else
void edge_fill(CPU *c) {
#endif
#ifdef __3DS__
    u64 gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
    g_wide_hash_set = 0;   /* wide_parts sets it if it hashes the area this frame */
#endif
    wide_parts(c);
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_t_parts += svcGetSystemTick() - gp4_t0;
#endif
    const char *dir = export_dir();
    int fill = g_cfg.edgefill && g_cfg.ws_w, authored = g_cfg.mapext && g_cfg.ws_w;
    if (getenv("EF_DEBUG_EXT")) { static int last = -1; int st = g_view2_run ? 1 : !outdoor((int16_t)MEM_R16(AREA_KIND)) ? 2 : 0; if (st != last) { last = st; LOGI("edge_fill: state %d (1 second view, 2 not outdoor, 0 runs), area kind %d", st, (int16_t)MEM_R16(AREA_KIND)); } }
    if ((!fill && !authored && !dir) || g_view2_run || !outdoor((int16_t)MEM_R16(AREA_KIND))) return;
    uint32_t tmd = c->r[19], table = tmd + 12u;               /* s3: the TMD */
    int32_t n = (int32_t)MEM_R32(tmd + 8u);
    if (n <= 0 || n > 4096) return;
    uint32_t points = c->r[16] - 8u * (uint32_t)n;           /* s0 walked past the objects' points */

#ifdef __3DS__
    gp4_t0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
#ifdef __3DS__
    /* the same hash wide_parts computed this frame (same TMD, same points, same frame): the second
     * area_hash_of -- ~2700 RAM reads per call -- was pure repetition */
    uint32_t hash;
    int hashed_now = !g_wide_hash_set;
    if (g_wide_hash_set) { hash = g_wide_hash; g_wide_hash_set = 0; }
    else hash = area_hash_of(table, points, n);
#else
    uint32_t hash = area_hash_of(table, points, n);
    int hashed_now = 1;
#endif
#ifdef __3DS__
    if (g_3ds_gpuprof && hashed_now) { g_3ds_ef_t_hash += svcGetSystemTick() - gp4_t0; g_3ds_ef_nhash++; }
#endif
    (void)hashed_now;
    if (dir && export_due(hash)) area_export(dir, table, points, n, hash, (int16_t)MEM_R16(AREA_KIND));
    const Ext *authored_ext = authored ? ext_for(hash, table, points, n, (int16_t)MEM_R16(AREA_KIND)) : NULL;
    if (getenv("EF_DEBUG_EXT")) { static uint32_t last; if (hash != last) { last = hash; LOGI("edge_fill: area %08x kind %d, %d objects, %s", hash, (int16_t)MEM_R16(AREA_KIND), n, authored_ext ? "extension" : "no extension"); } }
    if (!fill && !authored_ext) return;

#ifdef __3DS__
    u64 gp4_sel0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#define EF_SEL_END() do { if (g_3ds_gpuprof) g_3ds_ef_t_sel += svcGetSystemTick() - gp4_sel0; } while (0)
#else
#define EF_SEL_END() ((void)0)
#endif
    View v;
    if (!read_view(&v)) { EF_SEL_END(); return; }
    if (authored_ext) { EF_SEL_END(); ext_draw(c, authored_ext, &v, table); return; }       /* the authored ground, instead of the copies */
    int area_changed = hash != area_hash || n != area_n;
    if (area_changed) { build(table, points, n); area_hash = hash; area_n = n; }

    /* the camera's place in the area: view = t + R p, so p = -R^T t */
    int cam[3];
    for (int k = 0; k < 3; k++)
        cam[k] = (int)(-((int64_t)v.r[k] * v.t[0] + (int64_t)v.r[3 + k] * v.t[1] + (int64_t)v.r[6 + k] * v.t[2]) / 4096);

    /* the overlap and the raising/lowering by the edge's unevenness were tuned on the farm; elsewhere they
     * shift roads and make steps, so the other areas get none (EF_OVERLAP, EF_SLACK: to try other values) */
    int farm = (int16_t)MEM_R16(AREA_KIND) == FARM_KIND;
    const char *eo = getenv("EF_OVERLAP"), *es = getenv("EF_SLACK");
    int overlap = eo ? atoi(eo) : farm ? FARM_OVERLAP : OVERLAP, slack_pct = es ? atoi(es) : farm ? 100 : 0;
    static int edge_overlap;
    if (area_changed || overlap != edge_overlap) {
        build_edge_columns(overlap);
        edge_overlap = overlap;
    }
    /* the copies that can be seen, one per spot */
    static Copy copies[MAX_COPIES];
    static uint32_t spots[SPOTS];
    int ncopies = 0;
    memset(spots, 0, sizeof spots);
#ifdef __3DS__
    u64 gp4_tsl = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    for (int k = 0; k < ncols && ncopies < MAX_COPIES; k++) {
        const Column *col = &cols[k];
        int ex = edge_cols[k].ex, ez = edge_cols[k].ez;
        int sx = edge_cols[k].sx, sz = edge_cols[k].sz;
        for (uint64_t mask = edge_cols[k].uncovered; mask && ncopies < MAX_COPIES; mask &= mask - 1) {
#ifdef __3DS__
            g_3ds_ef_sel_iter++;
#endif
            unsigned index = __builtin_ctzll(mask);
            int a = index / (REACH + 1), b = index % (REACH + 1);
            int dx = ex * a * (sx - overlap), dz = ez * b * (sz - overlap), dy = (a * ex * col->rise_x * (sx - overlap) / sx) + (b * ez * col->rise_z * (sz - overlap) / sz);
            /* the camera outside the edge a copy meets sees the edge's cliff (undrawn) if the copy is lower:
             * raise it; the camera inside sees the copy's own cliff if it is higher: lower it. Once per
             * axis it is shifted along, so that copies next to each other keep meeting */
            if (a) dy += (cam[0] - (ex > 0 ? col->x1 : col->x0)) * ex > 0 ? -(col->slack_x * slack_pct / 100) : (col->slack_x * slack_pct / 100);
            if (b) dy += (cam[2] - (ez > 0 ? col->z1 : col->z0)) * ez > 0 ? -(col->slack_z * slack_pct / 100) : (col->slack_z * slack_pct / 100);
            if (abs(dy) > DY_MAX) continue;
            int x0 = col->x0 + dx, x1 = col->x1 + dx, z0 = col->z0 + dz, z1 = col->z1 + dz;
            int depth = in_view(&v, x0, x1, col->y0 + dy, col->y1 + dy, z0, z1);
            if (depth < 0) continue;
            /* the spot of the grid it covers (its middle), once */
            int gx = floor_div((x0 + x1) / 2, CELL), gz = floor_div((z0 + z1) / 2, CELL);
            uint32_t key = ((uint32_t)(gx & 0xFFFF) << 16 | (uint32_t)(gz & 0xFFFF)) + 1u, slot = (key * 2654435761u) % SPOTS;
            while (spots[slot] && spots[slot] != key) slot = (slot + 1) % SPOTS;
            if (spots[slot]) continue;
            spots[slot] = key;
            copies[ncopies].col = k; copies[ncopies].dx = dx; copies[ncopies].dy = dy; copies[ncopies].dz = dz; copies[ncopies].depth = depth;
            ncopies++;
        }
    }
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_t_selloop += svcGetSystemTick() - gp4_tsl;
#endif
    { const char *e = getenv("EF_DEBUG"); FILE *dbg = e ? fopen(e, "w") : NULL; if (dbg) {
        fprintf(dbg, "EFDBG area %d n=%d ncols=%d ncopies=%d view l%d r%d t%d b%d h%d t=%d,%d,%d\n", (int16_t)MEM_R16(AREA_KIND), n, ncols, ncopies, v.left, v.right, v.top, v.bottom, v.h, v.t[0], v.t[1], v.t[2]);
        fprintf(dbg, "R %d %d %d %d %d %d %d %d %d\n", v.r[0], v.r[1], v.r[2], v.r[3], v.r[4], v.r[5], v.r[6], v.r[7], v.r[8]);
        for (int k = 0; k < ncols; k++) { const Column *q = &cols[k];
            fprintf(dbg, "COL %d,%d cnt=%d x %d..%d z %d..%d y %d..%d rise %d %d\n", q->x, q->z, q->count, q->x0, q->x1, q->z0, q->z1, q->y0, q->y1, q->rise_x, q->rise_z); }
        for (int i = 0; i < ncopies; i++) fprintf(dbg, "COPY col%d d %d %d %d depth %d\n", copies[i].col, copies[i].dx, copies[i].dy, copies[i].dz, copies[i].depth);
        for (int k = 0; k < ncols; k++) for (int j = cols[k].first; j < cols[k].first + cols[k].count; j++) {
            uint32_t obj = table + 28u * polys[j].part, verts = table + MEM_R32(obj); int vo[4];
            packet(MEM_R32(table + polys[j].off), vo);
            fprintf(dbg, "POLY %d part %d", k, polys[j].part);
            for (int q = 0; q < 4 && vo[q] >= 0; q++) { uint32_t vv = verts + 8u * MEM_R16(table + polys[j].off + (uint32_t)vo[q]);
                fprintf(dbg, " %d,%d,%d", (int16_t)MEM_R16(vv), (int16_t)MEM_R16(vv + 2u), (int16_t)MEM_R16(vv + 4u)); }
            fprintf(dbg, "\n"); }
        fclose(dbg);
    } }
    if (!ncopies) { EF_SEL_END(); return; }
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_ncopies = (uint32_t)ncopies;
#endif
    qsort(copies, (size_t)ncopies, sizeof copies[0], by_depth);

    /* draw them, nearest first, while the primitive buffer has room */
    static uint8_t *gte_keep;
    if (!gte_keep) gte_keep = malloc(gte_state_size());
    if (!gte_keep) { EF_SEL_END(); return; }
    gte_save_state(gte_keep);
    uint32_t regs[32], hi = c->hi, lo = c->lo, scale = g_cycle_scale, gp = c->r[28];
    uint16_t polys_drawn = MEM_R16(gp + GP_POLYS);
    memcpy(regs, c->r, sizeof regs);
    uint32_t obj = MEM_R32(SAVED_SP) - 0x800u, keep[7];      /* below the game's stack */
    for (int k = 0; k < 7; k++) keep[k] = MEM_R32(obj + 4u * k);
    uint32_t set = MEM_R32(DRAW_SET), limit = MEM_R32(set + 292) + PRIM_ROOM - PRIM_KEEP;
    g_cycle_scale = 0;
    EF_SEL_END();
#ifdef __3DS__
    u64 gp4_draw0 = g_3ds_gpuprof ? svcGetSystemTick() : 0;
#endif
    for (int i = 0, full = 0; i < ncopies && !full; i++) {
        const Column *col = &cols[copies[i].col];
        int64_t dx = copies[i].dx, dy = copies[i].dy, dz = copies[i].dz;
        gte_write_ctrl(5, (uint32_t)(v.t[0] + (int32_t)((v.r[0] * dx + v.r[1] * dy + v.r[2] * dz) >> 12)));
        gte_write_ctrl(6, (uint32_t)(v.t[1] + (int32_t)((v.r[3] * dx + v.r[4] * dy + v.r[5] * dz) >> 12)));
        gte_write_ctrl(7, (uint32_t)(v.t[2] + (int32_t)((v.r[6] * dx + v.r[7] * dy + v.r[8] * dz) >> 12)));
        for (int j = 0; j < col->count; j++) {
            if (MEM_R32(set + 280) + 64u > limit) {
                full = 1;
#ifdef __3DS__
                g_3ds_ef_cfull++;   /* the loop stopped on the buffer's room: which copies get cut
                                     * depends on the buffer's occupancy, so this must stay ahead */
#endif
                break;
            }
            uint32_t from = table + 28u * polys[col->first + j].part;
#ifdef __3DS__
            if (g_3ds_gpuprof) { g_3ds_ef_cpol++; g_3ds_ef_cdrawn++; }
#endif
            for (int k = 0; k < 7; k++) MEM_W32(obj + 4u * k, MEM_R32(from + 4u * k));
            MEM_W32(obj + 16, polys[col->first + j].off);    /* its one polygon */
            MEM_W32(obj + 20, 1);
            c->r[4] = table;
            c->r[5] = obj;
            call_addr(c, PART_DRAW);
        }
    }
#ifdef __3DS__
    if (g_3ds_gpuprof) g_3ds_ef_t_draw += svcGetSystemTick() - gp4_draw0;
#endif
    g_cycle_scale = scale;
    for (int k = 0; k < 7; k++) MEM_W32(obj + 4u * k, keep[k]);
    MEM_W16(gp + GP_POLYS, polys_drawn);
    gte_load_state(gte_keep);
    memcpy(c->r, regs, sizeof regs);
    c->hi = hi;
    c->lo = lo;
}
