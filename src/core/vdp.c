#include "vdp.h"
#include "m68k_rt.h"
#include "genesis.h"
#include "ser.h"

#include <string.h>
#ifdef TJE_SAT_TRACE
#include <stdio.h>
#include <stdlib.h>
#endif

uint8_t vdp_vram[0x10000];
uint16_t vdp_cram[64];
uint16_t vdp_vsram[40];
uint8_t vdp_reg[32];
VdpLineState vdp_lines[VDP_HEIGHT];
uint16_t vdp_cram_version;
uint32_t vdp_vram_changes, vdp_sat_changes;

static uint32_t framebuffer[VDP_MAX_WIDTH * VDP_HEIGHT];
static uint32_t palette_rgb[64];

static int write_pending;
static uint32_t code;          /* CD5..CD0 */
static uint32_t addr;          /* 16-bit VRAM address (17 bits for 128K mode, unused) */
static int fill_pending;
static int vblank_flag;
static int vint_flag;
static int cur_line;
static int freeze_frames;          /* clean transitions: -1 frozen until released, n > 0: n more frames */
static int frame_visible = 1;      /* clean transitions: this frame may be shown */
static int frames_on = 2;          /* clean transitions: frames in a row with the display on at line 0 */

static const uint8_t level3[8] = {0, 52, 87, 116, 144, 172, 206, 255};

/* Port overlays: pictures drawn over the finished line, outside the Genesis
 * hardware (no tiles, sprites or palette lines of the game are used). */
#define OVERLAYS 8
static struct {
    int on, x, y, w, h;
    const uint8_t *px;        /* w*h colour numbers, 0 = clear */
    uint32_t rgb[16];
} overlay[OVERLAYS];

static uint32_t genesis_rgb(uint16_t c);

static uint32_t overlay_ver;   /* (every change of the overlays: lines drawn with them follow it) */
void vdp_overlay(int slot, int x, int y, int w, int h, const uint8_t *pixels, const uint16_t colors[16])
{
    int i;
    overlay_ver++;
    if (slot < 0 || slot >= OVERLAYS) return;
    overlay[slot].x = x; overlay[slot].y = y; overlay[slot].w = w; overlay[slot].h = h;
    overlay[slot].px = pixels;
    for (i = 0; i < 16; i++) overlay[slot].rgb[i] = genesis_rgb(colors[i]);
    overlay[slot].on = pixels != NULL;
}

int vdp_overlay_get(int slot, int *x, int *y, int *w, int *h, const uint8_t **px, const uint32_t **rgb)
{
    if (slot < 0 || slot >= OVERLAYS || !overlay[slot].on) return 0;
    *x = overlay[slot].x; *y = overlay[slot].y; *w = overlay[slot].w; *h = overlay[slot].h;
    *px = overlay[slot].px;
    *rgb = overlay[slot].rgb;
    return 1;
}

void vdp_overlay_off(int slot)
{
    if (slot >= 0 && slot < OVERLAYS) overlay[slot].on = 0;
    overlay_ver++;
}

static void draw_overlays(uint32_t *fb, int line, int width)
{
    int i, x;
    for (i = 0; i < OVERLAYS; i++) {
        const uint8_t *row;
        if (!overlay[i].on || line < overlay[i].y || line >= overlay[i].y + overlay[i].h) continue;
        row = overlay[i].px + (line - overlay[i].y) * overlay[i].w;
        for (x = 0; x < overlay[i].w; x++) {
            int sx = overlay[i].x + x;
            if (sx >= 0 && sx < width && row[x]) fb[sx] = overlay[i].rgb[row[x] & 15];
        }
    }
}

static uint32_t genesis_rgb(uint16_t c)
{
    uint32_t r = level3[(c >> 1) & 7], g = level3[(c >> 5) & 7], b = level3[(c >> 9) & 7];
    return (r << 16) | (g << 8) | b;
}

static uint32_t cram_ver32;   /* (vdp_cram_version, not wrapping) */
static void update_palette(int i)
{
    palette_rgb[i] = genesis_rgb(vdp_cram[i]);
    vdp_cram_version++;   /* (every change of the colours: copies of them follow it) */
    cram_ver32++;
}

void vdp_reset(void)
{
    int i;
    memset(vdp_vram, 0, sizeof vdp_vram);
    vdp_tiles_all_dirty();
    memset(vdp_cram, 0, sizeof vdp_cram);
    memset(vdp_vsram, 0, sizeof vdp_vsram);
    memset(vdp_reg, 0, sizeof vdp_reg);
    memset(framebuffer, 0, sizeof framebuffer);
    for (i = 0; i < 64; i++) update_palette(i);
    write_pending = 0;
    code = addr = 0;
    fill_pending = 0;
    vblank_flag = vint_flag = 0;
    cur_line = 0;
    freeze_frames = 0;
    memset(overlay, 0, sizeof overlay);
    frame_visible = 1;
    frames_on = 2;
}

void vdp_refresh_palette(void)
{
    int i;
    for (i = 0; i < 64; i++) update_palette(i);
}

int vdp_width(void) { return (vdp_reg[12] & 0x01) ? 320 : 256; }
const uint32_t *vdp_framebuffer(void) { return framebuffer; }
int vdp_vint_enabled(void) { return (vdp_reg[1] & 0x20) != 0; }
int vdp_hint_enabled(void) { return (vdp_reg[0] & 0x10) != 0; }
int vdp_hint_reload(void) { return vdp_reg[10]; }
void vdp_set_line(int line) { cur_line = line; }
int vdp_current_line(void) { return cur_line; }
void vdp_set_vblank(int on)
{
    vblank_flag = on;
    if (on) {
        vint_flag = 1;
        if (freeze_frames > 0) freeze_frames--;    /* a frozen frame was shown */
    }
}
void vdp_ack_vint(void) { vint_flag = 0; }

static uint32_t increment(void) { return vdp_reg[15]; }

/* per-frame statistics (debugging transitions) */
static uint32_t st_writes[4], st_off_lines;

/* Clean transitions (port option). The original game shows a frame or two of
 * half-built screens when it changes scene:
 *  - the display is switched on part way down a frame (a torn frame), and the
 *    next frame can still show the old scene's sprites, because the sprite table
 *    is uploaded from a buffer the game rebuilds a frame later. So after the
 *    display has been off, a frame is only shown once the display was on at the
 *    top of this frame and the one before; until then it stays blank;
 *  - some scenes are rebuilt with the display on (the elevator ride): game code
 *    freezes the picture around that with vdp_freeze(). */
static int clean_transitions;

void vdp_set_clean_transitions(int on) { clean_transitions = on; }
void vdp_freeze(int frames) { freeze_frames = clean_transitions ? frames : 0; }

int vdp_frozen(void)
{
    return freeze_frames != 0;
}

int vdp_live_picture(void)
{
    return !freeze_frames && (vdp_reg[1] & 0x40) && (!clean_transitions || frame_visible);
}

uint32_t vdp_color_rgb(uint16_t c) { return genesis_rgb(c); }

uint32_t vdp_palette_rgb(int i)
{
    return palette_rgb[i & 0x3F];
}

uint8_t vdp_tile_dirty[2048];
uint8_t vdp_tile_dirty_gpu[2048];
uint32_t vdp_tile_ver[2048];
int vdp_stats_on;

static uint32_t vram_epoch;   /* (counts every write to VRAM: copies of the sprite table follow it) */
static uint32_t vram_epoch_nosat;   /* (VRAM changed as a whole: loaded, reset - every line drawn again) */
static uint32_t vram_writes_nosat;  /* (writes outside the sprite table: none, no line's cells or tiles changed) */

void vdp_tiles_all_dirty(void)
{
    vram_epoch++;
    vram_writes_nosat++;
    vram_epoch_nosat++;
    memset(vdp_tile_dirty, 1, sizeof vdp_tile_dirty);
    memset(vdp_tile_dirty_gpu, 1, sizeof vdp_tile_dirty_gpu);
}

void vdp_tile_written(uint32_t a)
{
    vram_epoch++;
    vram_writes_nosat++;
    vdp_tile_dirty[(a & 0xFFFF) >> 5] = 1;
    vdp_tile_dirty_gpu[(a & 0xFFFF) >> 5] = 1;
    vdp_tile_ver[(a & 0xFFFF) >> 5]++;
}

static void stat_write(uint32_t a)
{
    uint32_t pa = (uint32_t)(vdp_reg[2] & 0x38) << 10, pb = (uint32_t)(vdp_reg[4] & 7) << 13;
    uint32_t sat = (uint32_t)(vdp_reg[5] & 0x7F) << 9;
    a &= 0xFFFF;
    vram_epoch++;
    vdp_tile_dirty[a >> 5] = 1;   /* (decoded copies of this tile, e.g. gameview's, are stale) */
    vdp_tile_dirty_gpu[a >> 5] = 1;
    vdp_tile_ver[a >> 5]++;
    uint32_t hs = (uint32_t)(vdp_reg[13] & 0x3F) << 10;
    {
        /* (the table where the VDP reads it: in H40 on a 1K boundary) */
        uint32_t t = (vdp_reg[12] & 0x81) ? sat & 0xFC00u : sat;
        if (!(a >= t && a < t + 0x280)) vram_writes_nosat++;
    }
    if (a >= sat && a < sat + 0x280) vdp_sat_changes++;
    else if (!(a >= hs && a < hs + 0x380 && !(vdp_reg[11] & 3))) vdp_vram_changes++;
    /* (the scroll table in full-screen scroll mode: not counted, its values are in
     * vdp_lines) */
    if (!vdp_stats_on) return;
    if (a >= sat && a < sat + 0x280) st_writes[3]++;
    else if (a >= pa && a < pa + 0x2000) st_writes[1]++;
    else if (a >= pb && a < pb + 0x2000) st_writes[2]++;
    else st_writes[0]++;
}

void vdp_frame_stats(uint32_t out[5])
{
    int i;
    for (i = 0; i < 4; i++) { out[i] = st_writes[i]; st_writes[i] = 0; }
    out[4] = st_off_lines;
    st_off_lines = 0;
}

static void vram_write16(uint32_t a, uint32_t v)
{
    uint32_t w = a & 0xFFFE;
    if (a & 1) v = ((v & 0xFF) << 8) | (v >> 8);  /* odd address writes byte-swapped */
    v &= 0xFFFF;
    /* (the same bytes again - the game copies its sprite table every frame: nothing
     * changed, nothing to redo) */
    if (vdp_vram[w] == (uint8_t)(v >> 8) && vdp_vram[w + 1] == (uint8_t)v) {
#ifdef TJE_SAT_TRACE
        stat_write(a);
#endif
        return;
    }
    stat_write(a);
    a &= 0xFFFF;
    a &= 0xFFFE;
    vdp_vram[a] = (uint8_t)(v >> 8);
    vdp_vram[a + 1] = (uint8_t)v;
}

static void port_write(uint32_t v)
{
    switch (code & 0x0F) {
    case 1:
#ifdef TJE_SAT_TRACE
        {
            extern void sat_vram_write(uint32_t a, uint32_t v, int line, int vblank);
            if (addr >= ((uint32_t)(vdp_reg[5] & 0x7F) << 9) && addr < ((uint32_t)(vdp_reg[5] & 0x7F) << 9) + 640)
                sat_vram_write(addr, v, cur_line, vblank_flag);
        }
#endif
        vram_write16(addr, v); break;
    case 3: {
        int i = (addr >> 1) & 0x3F;
        vdp_cram[i] = (uint16_t)(v & 0x0EEE);
        update_palette(i);
        break;
    }
    case 5: {
        int i = (addr >> 1) & 0x3F;
        if (i < 40) vdp_vsram[i] = (uint16_t)(v & 0x07FF);
        break;
    }
    default: break;
    }
    addr = (addr + increment()) & 0xFFFF;
}

static uint32_t dma_length(void)
{
    uint32_t n = vdp_reg[19] | ((uint32_t)vdp_reg[20] << 8);
    return n ? n : 0x10000;
}

static void (*sat_dma_hook)(void);
void vdp_set_sat_dma_hook(void (*fn)(void)) { sat_dma_hook = fn; }

static void dma_68k(void)
{
    uint32_t len = dma_length();
    /* (the sprite table going to VRAM: let the port see the game's state as it
     * is handed to the VDP) */
    if (sat_dma_hook && (code & 0x0F) == 1 && addr == ((uint32_t)(vdp_reg[5] & 0x7F) << 9)) sat_dma_hook();
    /* The 68000 is frozen while the VDP copies from its memory. Bytes per scanline:
     * blanking (or display off) 205 in H40 / 167 in H32; active display 18 / 16. */
    {
        int blank = vblank_flag || !(vdp_reg[1] & 0x40);
        int h40 = (vdp_reg[12] & 0x01) != 0;
        uint32_t per_line = blank ? (h40 ? 205u : 167u) : (h40 ? 18u : 16u);
        R.cycles += len * 2u * GEN_CYCLES_PER_LINE / per_line;
    }
    uint32_t src = ((uint32_t)vdp_reg[21] << 1) | ((uint32_t)vdp_reg[22] << 9) | ((uint32_t)(vdp_reg[23] & 0x7F) << 17);
    while (len--) {
        port_write(rd16(src));
        src = (src & 0xFE0000u) | ((src + 2) & 0x1FFFFu);  /* source wraps within 128K */
    }
    vdp_reg[19] = vdp_reg[20] = 0;
}

static void dma_fill(uint32_t v)
{
    uint32_t len = dma_length();
    uint8_t b = (uint8_t)(v >> 8);
    vram_write16(addr, v);
    addr = (addr + increment()) & 0xFFFF;
    while (--len) {
        vdp_vram[addr ^ 1] = b;
        stat_write(addr);
        addr = (addr + increment()) & 0xFFFF;
    }
    vdp_reg[19] = vdp_reg[20] = 0;
}

static void dma_copy(void)
{
    uint32_t len = dma_length();
    uint32_t src = vdp_reg[21] | ((uint32_t)vdp_reg[22] << 8);
    while (len--) {
        vdp_vram[addr ^ 1] = vdp_vram[src ^ 1];
        stat_write(addr);
        src = (src + 1) & 0xFFFF;
        addr = (addr + increment()) & 0xFFFF;
    }
    vdp_reg[19] = vdp_reg[20] = 0;
}

void vdp_write_control(uint32_t v)
{
    v &= 0xFFFF;
    if (!write_pending) {
        if ((v & 0xC000) == 0x8000) {
            int r = (v >> 8) & 0x1F;
            if (r < 24) vdp_reg[r] = (uint8_t)v;
            code &= ~0x3u;  /* register writes clear the pending code (approximation) */
            return;
        }
        code = (code & 0x3C) | (v >> 14);
        addr = (addr & 0xC000) | (v & 0x3FFF);
        write_pending = 1;
        return;
    }
    write_pending = 0;
    code = (code & 0x03) | ((v >> 2) & 0x3C);
    addr = (addr & 0x3FFF) | ((v & 3) << 14);
    if ((code & 0x20) && (vdp_reg[1] & 0x10)) {
        switch (vdp_reg[23] >> 6) {
        case 0: case 1: dma_68k(); break;
        case 2: fill_pending = 1; break;
        case 3: dma_copy(); break;
        }
    }
}

void vdp_write_data(uint32_t v)
{
    write_pending = 0;
    if (fill_pending) {
        fill_pending = 0;
        dma_fill(v);
        return;
    }
    port_write(v);
}

uint32_t vdp_read_data(void)
{
    uint32_t v = 0;
    write_pending = 0;
    switch (code & 0x0F) {
    case 0: v = ((uint32_t)vdp_vram[addr & 0xFFFE] << 8) | vdp_vram[(addr & 0xFFFE) + 1]; break;
    case 4: v = vdp_vsram[((addr >> 1) & 0x3F) % 40]; break;
    case 8: v = vdp_cram[(addr >> 1) & 0x3F]; break;
    }
    addr = (addr + increment()) & 0xFFFF;
    return v;
}

uint32_t vdp_read_status(void)
{
    uint32_t s = 0x3400;          /* FIFO empty */
    write_pending = 0;
    if (vint_flag) s |= 0x80;
    if (vblank_flag || !(vdp_reg[1] & 0x40)) s |= 0x08;
    /* toggle HBlank bit so polling loops make progress */
    if (R.cycles % GEN_CYCLES_PER_LINE > 400) s |= 0x04;
    return s;
}

uint32_t vdp_read_hv(void)
{
    uint32_t v = (uint32_t)(cur_line > 0xEA ? cur_line - 6 : cur_line) & 0xFF;
    uint32_t h = (R.cycles % GEN_CYCLES_PER_LINE) * 0xB6 / GEN_CYCLES_PER_LINE;
    return (v << 8) | h;
}

/* ---- rendering ---------------------------------------------------------- */

/* Line buffer entries: bits 0-5 colour index (pal*16+idx), bit 6 priority, bit 7 opaque */
#define PIX_OPAQUE 0x80
#define PIX_PRIO   0x40

/* a tile row's 8 pixels as line-buffer entries, by colour number: one table for
 * each palette line and priority (entry bits 13-15). (Straight from VRAM: a
 * decoded copy of the tiles would be twice the size, and the PSP's data cache
 * is small.) */
static uint8_t tile_lut[8][16];
static int tile_lut_ready;

static void tile_lut_init(void)
{
    int k, c;
    for (k = 0; k < 8; k++)
        for (c = 0; c < 16; c++) {
            uint8_t prio = (k & 4) ? PIX_PRIO : 0, pal = (uint8_t)((k & 3) << 4);
            tile_lut[k][c] = (uint8_t)(c ? (PIX_OPAQUE | prio | pal | c) : prio);
        }
    tile_lut_ready = 1;
}

/* all 8 pixels of a tile row at o (flips as the entry says) */
/* What the line being drawn reads (the line cache, vdp_render_line): the name
 * table words of its cells and its sprites' tiles. */
#define REC_EA_MAX   192
#define REC_TILE_MAX 128
static uint16_t rec_ea[VDP_HEIGHT][REC_EA_MAX], rec_tile[VDP_HEIGHT][REC_TILE_MAX];
static uint16_t rec_n_ea[VDP_HEIGHT], rec_n_tile[VDP_HEIGHT];
static uint8_t rec_over[VDP_HEIGHT];
static uint64_t rec_cols[VDP_HEIGHT];   /* (the colours it shows) */
static int rec_line = -1;
#define REC_EA(ea) do { if (rec_line >= 0) { if (rec_n_ea[rec_line] < REC_EA_MAX) rec_ea[rec_line][rec_n_ea[rec_line]++] = (uint16_t)(ea); else rec_over[rec_line] = 1; } } while (0)
#define REC_TILE(t) do { if (rec_line >= 0) { if (rec_n_tile[rec_line] < REC_TILE_MAX) rec_tile[rec_line][rec_n_tile[rec_line]++] = (uint16_t)(t); else rec_over[rec_line] = 1; } } while (0)

static inline void tile_row8(uint8_t *o, uint32_t entry, int row)
{
    const uint8_t *lut = tile_lut[((entry >> 13) & 4) | ((entry >> 13) & 3)];
    const uint8_t *p;
    if (entry & 0x1000) row = 7 - row;
    p = &vdp_vram[((entry & 0x7FF) * 32 + (uint32_t)row * 4)];
    if (!(entry & 0x0800)) {
        o[0] = lut[p[0] >> 4]; o[1] = lut[p[0] & 15]; o[2] = lut[p[1] >> 4]; o[3] = lut[p[1] & 15];
        o[4] = lut[p[2] >> 4]; o[5] = lut[p[2] & 15]; o[6] = lut[p[3] >> 4]; o[7] = lut[p[3] & 15];
    } else {
        o[0] = lut[p[3] & 15]; o[1] = lut[p[3] >> 4]; o[2] = lut[p[2] & 15]; o[3] = lut[p[2] >> 4];
        o[4] = lut[p[1] & 15]; o[5] = lut[p[1] >> 4]; o[6] = lut[p[0] & 15]; o[7] = lut[p[0] >> 4];
    }
}

static void draw_tile_row(uint8_t *out, int x, uint32_t entry, int row, int width)
{
    uint8_t tmp[8];
    int i;
    if (x >= 0 && x + 8 <= width) { tile_row8(out + x, entry, row); return; }
    tile_row8(tmp, entry, row);
    for (i = 0; i < 8; i++)
        if (x + i >= 0 && x + i < width) out[x + i] = tmp[i];
}

static int plane_dims(int *w, int *h)
{
    static const int sz[4] = {32, 64, 32, 128};
    *w = sz[vdp_reg[16] & 3];
    *h = sz[(vdp_reg[16] >> 4) & 3];
    return 0;
}

/* (out: a line buffer with 8 entries to spare either side - the whole line's
 * tiles are drawn there unclipped) */
static void render_plane(uint8_t *out, int line, int width, uint32_t base, int hscroll, int plane_index,
                         int x_from, int x_to)
{
    int pw, ph, col, full = x_from <= 0 && x_to >= width;
    int vsmode = (vdp_reg[11] >> 2) & 1;
    int vs0 = vdp_vsram[plane_index];
    plane_dims(&pw, &ph);
    if (full && !vsmode) {
        /* (the whole line, one vertical scroll: along one row of the name table) */
        int y = (line + vs0) & (ph * 8 - 1), row = y & 7, tx = (-1 - (hscroll >> 3)) & (pw - 1);
        uint32_t rowbase = base + (uint32_t)((y >> 3) * pw) * 2;
        uint8_t *o = out - 8 + (hscroll & 7);
        for (col = -1; col <= width / 8; col++, o += 8, tx = (tx + 1) & (pw - 1)) {
            uint32_t ea = (rowbase + (uint32_t)tx * 2) & 0xFFFF;
            REC_EA(ea);
            tile_row8(o, ((uint32_t)vdp_vram[ea] << 8) | vdp_vram[ea + 1], row);
        }
        return;
    }
    for (col = -1; col <= width / 8; col++) {
        int sx = col * 8 + (hscroll & 7);
        int vscroll, y, tx, ty;
        uint32_t ea;
        uint32_t entry;
        if (sx + 8 <= x_from || sx >= x_to) continue;
        if (vsmode) {
            int vcol = (sx < 0 ? 0 : sx) / 16;
            if (vcol > 19) vcol = 19;
            vscroll = vdp_vsram[vcol * 2 + plane_index];
        } else vscroll = vs0;
        y = (line + vscroll) & (ph * 8 - 1);
        tx = (col - (hscroll >> 3)) & (pw - 1);
        ty = y >> 3;
        ea = (base + (uint32_t)(ty * pw + tx) * 2) & 0xFFFF;
        REC_EA(ea);
        entry = ((uint32_t)vdp_vram[ea] << 8) | vdp_vram[ea + 1];
        if (full) tile_row8(out + sx, entry, y & 7);
        else {
            uint8_t tmp[8];
            int i;
            tile_row8(tmp, entry, y & 7);
            for (i = 0; i < 8; i++) {
                int x = sx + i;
                if (x >= x_from && x < x_to && x >= 0 && x < width) out[x] = tmp[i];
            }
        }
    }
}

static void render_window(uint8_t *out, int line, int width, int x_from, int x_to)
{
    uint32_t base = (width == 320) ? ((uint32_t)(vdp_reg[3] & 0x3C) << 10) : ((uint32_t)(vdp_reg[3] & 0x3E) << 10);
    int pw = (width == 320) ? 64 : 32;
    int col;
    for (col = x_from / 8; col < x_to / 8; col++) {
        uint32_t ea = (base + (uint32_t)((line >> 3) * pw + col) * 2) & 0xFFFF;
        uint32_t entry = ((uint32_t)vdp_vram[ea] << 8) | vdp_vram[ea + 1];
        REC_EA(ea);
        draw_tile_row(out, col * 8, entry, line & 7, width);
    }
}

static int spr_x0, spr_x1;   /* (the span render_sprites wrote in) */

/* The sprite table in link order, decoded (kept while the table is unchanged:
 * every line walks it) */
typedef struct { int16_t sy, sx; uint8_t hs, vs; uint16_t attr; } SatSprite;
static SatSprite sat_list[80];
static int sat_n;
static uint32_t sat_key_epoch = 0xFFFFFFFFu, sat_key_base;
static int sat_key_width;

static void sat_decode(uint32_t base, int width)
{
    int maxspr = (width == 320) ? 80 : 64, link = 0, count = 0;
    if (sat_key_epoch == vram_epoch && sat_key_base == base && sat_key_width == width)
        return;
    sat_n = 0;
    do {
        const uint8_t *s = &vdp_vram[(base + link * 8) & 0xFFFF];
        SatSprite *o = &sat_list[sat_n++];
        o->sy = (int16_t)((((s[0] << 8) | s[1]) & 0x3FF) - 128);
        o->hs = (uint8_t)(((s[2] >> 2) & 3) + 1);
        o->vs = (uint8_t)((s[2] & 3) + 1);
        o->attr = (uint16_t)(((uint32_t)s[4] << 8) | s[5]);
        o->sx = (int16_t)((((s[6] << 8) | s[7]) & 0x1FF) - 128);
        link = s[3] & 0x7F;
        count++;
    } while (link != 0 && count < maxspr);
    sat_key_epoch = vram_epoch;
    sat_key_base = base;
    sat_key_width = width;
}

/* What the sprites on a line are (render_sprites draws from these): the entries
 * crossing it, in order, as far as render_sprites looks. */
static uint32_t line_sprites_sig(int line, int width)
{
    uint32_t base = (width == 320) ? ((uint32_t)(vdp_reg[5] & 0x7E) << 9) : ((uint32_t)(vdp_reg[5] & 0x7F) << 9);
    int perline = (width == 320) ? 20 : 16, k, onl = 0;
    uint32_t h = 2166136261u;
    sat_decode(base, width);
    for (k = 0; k < sat_n; k++) {
        const SatSprite *sp = &sat_list[k];
        if (line >= sp->sy && line < sp->sy + sp->vs * 8) {
            h = (h ^ (uint32_t)(uint16_t)sp->sy) * 16777619u;
            h = (h ^ ((uint32_t)(uint16_t)sp->sx | (uint32_t)sp->hs << 16 | (uint32_t)sp->vs << 24)) * 16777619u;
            h = (h ^ sp->attr) * 16777619u;
            if (++onl > perline) break;
        }
    }
    return h ^ (uint32_t)onl;
}

static void render_sprites(uint8_t *out, int line, int width)
{
    uint32_t base = (width == 320) ? ((uint32_t)(vdp_reg[5] & 0x7E) << 9) : ((uint32_t)(vdp_reg[5] & 0x7F) << 9);
    int perline = (width == 320) ? 20 : 16;
    int k, onl = 0, masked = 0;
    int dotbudget = width;
    sat_decode(base, width);
    for (k = 0; k < sat_n; k++) {
        const SatSprite *sp = &sat_list[k];
        int sy = sp->sy, hs = sp->hs, vs = sp->vs, sx = sp->sx;
        uint32_t attr = sp->attr;
        if (line >= sy && line < sy + vs * 8) {
#ifdef TJE_SAT_TRACE
            if (getenv("GVDBGLINE") && line == atoi(getenv("GVDBGLINE")))
                fprintf(stderr, "VDPline %d: entry %d at %d,%d %dx%d attr %04X onl %d masked %d budget %d\n", line, k, sx, sy, hs, vs, attr, onl, masked, dotbudget);
#endif
            if (sx == -128 && onl > 0) masked = 1;
            onl++;
            if (onl > perline) break;
            if (!masked) {
                int row = line - sy;
                int c;
                if (attr & 0x1000) row = vs * 8 - 1 - row;
                for (c = 0; c < hs; c++) {
                    int colx = (attr & 0x0800) ? (hs - 1 - c) : c;
                    uint32_t tile = (attr & 0x7FF) + (uint32_t)(colx * vs + (row >> 3));
                    uint32_t entry = (attr & 0xF800) | (tile & 0x7FF);
                    uint8_t tmp[8];
                    int i;
                    REC_TILE(tile & 0x7FF);
                    /* row already flipped at sprite level; draw unflipped vertically */
                    tile_row8(tmp, entry & ~0x1000u, row & 7);
                    for (i = 0; i < 8; i++) {
                        int x = sx + c * 8 + i;
                        if (x < 0 || x >= width) continue;
                        if ((tmp[i] & PIX_OPAQUE) && !(out[x] & PIX_OPAQUE)) {
                            out[x] = tmp[i];
                            if (x < spr_x0) spr_x0 = x;
                            if (x >= spr_x1) spr_x1 = x + 1;
                        }
                    }
                }
            }
            dotbudget -= hs * 8;
            if (dotbudget <= 0) break;
        }
    }
}



int (*vdp_line_wanted)(int line);
int vdp_lines_skipped;

/* The colours a line was drawn with, as they are now: its palette lines', and
 * the backdrop's */
static uint32_t line_colours(int line)
{
    uint32_t h = 2166136261u ^ palette_rgb[vdp_reg[7] & 0x3F];
    uint64_t m = rec_cols[line];
    while (m) {
        int i = __builtin_ctzll(m);
        h = (h ^ palette_rgb[i] ^ ((uint32_t)i << 24)) * 16777619u;
        m &= m - 1;
    }
    return h;
}

static int lines_alike_but_colours(const VdpLineState *a, const VdpLineState *b)
{
    return a->on == b->on && !memcmp(a->reg, b->reg, sizeof a->reg) && a->hsa == b->hsa && a->hsb == b->hsb &&
           a->vsa == b->vsa && a->vsb == b->vsb;
}

/* What a line was drawn from in VRAM, as it is now: the cells it read (their
 * entries and their tiles' versions), its sprites' tiles, its scrolling. */
static uint32_t line_deps(int line)
{
    uint32_t h = 2166136261u, hsaddr, hsbase = (uint32_t)(vdp_reg[13] & 0x3F) << 10;
    int i;
    switch (vdp_reg[11] & 3) {
    case 0: hsaddr = hsbase; break;
    case 2: hsaddr = hsbase + (uint32_t)(line & ~7) * 4; break;
    case 3: hsaddr = hsbase + (uint32_t)line * 4; break;
    default: hsaddr = hsbase + (uint32_t)(line & 7) * 4; break;
    }
    hsaddr &= 0xFFFF;
    h = (h ^ (((uint32_t)vdp_vram[hsaddr] << 24) | ((uint32_t)vdp_vram[hsaddr + 1] << 16) |
              ((uint32_t)vdp_vram[(hsaddr + 2) & 0xFFFF] << 8) | vdp_vram[(hsaddr + 3) & 0xFFFF])) * 16777619u;
    for (i = 0; i < rec_n_ea[line]; i++) {
        uint32_t ea = rec_ea[line][i], e = ((uint32_t)vdp_vram[ea] << 8) | vdp_vram[(ea + 1) & 0xFFFF];
        h = (h ^ e) * 16777619u;
        h = (h ^ vdp_tile_ver[e & 0x7FF]) * 16777619u;
    }
    for (i = 0; i < rec_n_tile[line]; i++) h = (h ^ vdp_tile_ver[rec_tile[line][i]] ^ ((uint32_t)i << 20)) * 16777619u;
    return h;
}

/* Each line as last drawn: what it was drawn with. A line whose registers,
 * scrolling, colours, VRAM and overlays are as they were is in the frame buffer
 * already (menus and screens held still, the present list's rows). */
static struct {
    VdpLineState st;
    uint32_t epoch, ovl, cram, spr, deps, colours, writes;
    uint16_t vs[40];
    int width;
    uint8_t valid;
} line_cache[VDP_HEIGHT];
int vdp_line_cache_hits;
#ifdef TJE_LINE_CACHE_VERIFY
#include <stdio.h>
static int line_verify;
static uint32_t verify_px[VDP_MAX_WIDTH];
#endif
uint32_t vdp_line_gen[VDP_HEIGHT];   /* (counts each line's changes in the frame buffer) */

int vdp_lines_alike(const VdpLineState *a, const VdpLineState *b)
{
    return a->on == b->on && !memcmp(a->reg, b->reg, sizeof a->reg) && a->hsa == b->hsa && a->hsb == b->hsb &&
           a->vsa == b->vsa && a->vsb == b->vsb && a->cram_ver == b->cram_ver;
}

void vdp_render_line(int line)
{
    /* (the planes' buffers as words: merged 4 entries at a time; 8 entries to spare
     * either side, render_plane) */
    uint32_t la_[(VDP_MAX_WIDTH + 32) / 4], lb_[(VDP_MAX_WIDTH + 32) / 4];
    uint8_t ls[VDP_MAX_WIDTH];
    uint8_t *la = (uint8_t *)la_ + 16, *lb = (uint8_t *)lb_ + 16;
    int width = vdp_width();
    uint32_t *fb = &framebuffer[line * VDP_FB_PITCH];
    uint32_t bg = palette_rgb[vdp_reg[7] & 0x3F];
    int x;
    int hsmode = vdp_reg[11] & 3;
    uint32_t hsbase = (uint32_t)(vdp_reg[13] & 0x3F) << 10;
    uint32_t hsaddr;
    int hsa, hsb;
    int win_from = 0, win_to = 0;

    if (line == 0) {
        if (vdp_reg[1] & 0x40) { if (frames_on < 2) frames_on++; }
        else frames_on = 0;
        frame_visible = frames_on >= 2;
    }
    if (line == 0) vdp_lines_skipped = 0;
    {
        /* what this line is drawn with (vdp_lines) */
        VdpLineState *st = &vdp_lines[line];
        uint32_t hsaddr = ((uint32_t)(vdp_reg[13] & 0x3F) << 10) & 0xFFFF;
        int ha = ((vdp_vram[hsaddr] << 8) | vdp_vram[hsaddr + 1]) & 0x3FF;
        int hb = ((vdp_vram[hsaddr + 2] << 8) | vdp_vram[hsaddr + 3]) & 0x3FF;
        st->on = (vdp_reg[1] & 0x40) && !(clean_transitions && !frame_visible) && !freeze_frames;
        memcpy(st->reg, vdp_reg, sizeof st->reg);
        st->hsa = (int16_t)(ha & 0x200 ? ha - 0x400 : ha);
        st->hsb = (int16_t)(hb & 0x200 ? hb - 0x400 : hb);
        st->vsa = vdp_vsram[0];
        st->vsb = vdp_vsram[1];
        st->cram_ver = vdp_cram_version;
        st->vram_chg = vdp_vram_changes;
        st->sat_chg = vdp_sat_changes;
    }
    if (freeze_frames)
        return;                                    /* keep showing the last picture */
    if (vdp_line_wanted && !vdp_line_wanted(line)) {
        vdp_lines_skipped = 1;                     /* (nobody shows this line: not drawn) */
        return;
    }
    if (!(vdp_reg[1] & 0x40) || (clean_transitions && !frame_visible)) {
        st_off_lines++;
        for (x = 0; x < VDP_MAX_WIDTH; x++) fb[x] = bg;
        line_cache[line].valid = 0;
        vdp_line_gen[line]++;
        return;
    }
    {
        /* (drawn already, from the same) */
        typeof(line_cache[0]) *c = &line_cache[line];
        uint32_t spr = line_sprites_sig(line, width);
        if (c->valid && c->epoch == vram_epoch_nosat && c->spr == spr && c->ovl == overlay_ver && c->width == width &&
            lines_alike_but_colours(&c->st, &vdp_lines[line]) && !memcmp(c->vs, vdp_vsram, sizeof c->vs) &&
            (c->cram == cram_ver32 || c->colours == line_colours(line)) &&
            (c->writes == vram_writes_nosat || c->deps == line_deps(line))) {
            vdp_line_cache_hits++;
            c->cram = cram_ver32;
            c->writes = vram_writes_nosat;
#ifdef TJE_LINE_CACHE_VERIFY
            line_verify = 1;   /* (tests: drawn anyway, and compared) */
#else
            return;
#endif
        }
        c->st = vdp_lines[line];
        c->epoch = vram_epoch_nosat;
        c->spr = spr;
        c->ovl = overlay_ver;
        c->cram = cram_ver32;
        c->width = width;
        memcpy(c->vs, vdp_vsram, sizeof c->vs);
        c->valid = 1;
#ifdef TJE_LINE_CACHE_VERIFY
        if (line_verify) memcpy(verify_px, fb, sizeof verify_px);
        else
#endif
        vdp_line_gen[line]++;
        rec_line = line;
        rec_n_ea[line] = rec_n_tile[line] = 0;
        rec_over[line] = 0;
        rec_cols[line] = 0;
    }
    switch (hsmode) {
    case 0: hsaddr = hsbase; break;
    case 2: hsaddr = hsbase + (uint32_t)(line & ~7) * 4; break;
    case 3: hsaddr = hsbase + (uint32_t)line * 4; break;
    default: hsaddr = hsbase + (uint32_t)(line & 7) * 4; break;
    }
    hsaddr &= 0xFFFF;
    hsa = ((vdp_vram[hsaddr] << 8) | vdp_vram[hsaddr + 1]) & 0x3FF;
    hsb = ((vdp_vram[hsaddr + 2] << 8) | vdp_vram[hsaddr + 3]) & 0x3FF;
    if (hsa & 0x200) hsa -= 0x400;
    if (hsb & 0x200) hsb -= 0x400;

    /* window region on this line */
    {
        int wv = vdp_reg[18] & 0x1F, down = vdp_reg[18] & 0x80;
        int wh = (vdp_reg[17] & 0x1F) * 16, right = vdp_reg[17] & 0x80;
        int in_v = down ? (line >= wv * 8) : (line < wv * 8);
        if (in_v) { win_from = 0; win_to = width; }
        else if (wh) {
            if (right) { win_from = wh; win_to = width; }
            else { win_from = 0; win_to = wh; }
            if (win_to > width) win_to = width;
        }
    }

    if (!tile_lut_ready) tile_lut_init();
    /* (planes A and B, with the window, cover the whole line: only the sprites' buffer starts empty) */
    memset(ls, 0, sizeof ls);
    if (win_from == 0 && win_to == width) {
        /* (the window across the whole line - a present list, a menu: drawn first;
         * plane B under it only if it can show - somewhere the window is clear, or
         * B with priority over a window without) */
        const uint32_t *w = (const uint32_t *)la;
        uint32_t all = 0xFFFFFFFFu;
        int i, need_b;
        render_window(la, line, width, 0, width);
        for (i = 0; i < width / 4; i++) all &= w[i];
        need_b = (all & 0x80808080u) != 0x80808080u;
        if (!need_b && (all & 0x40404040u) != 0x40404040u) {
            /* (opaque, not all with priority: B's cells on this line, any with it?) */
            int pw, ph, y, tx, c;
            uint32_t base = (uint32_t)(vdp_reg[4] & 7) << 13, rowbase;
            plane_dims(&pw, &ph);
            if ((vdp_reg[11] >> 2) & 1) need_b = 1;   /* (columns scrolled apart: drawn) */
            else {
                y = (line + vdp_vsram[1]) & (ph * 8 - 1);
                rowbase = base + (uint32_t)((y >> 3) * pw) * 2;
                tx = (-1 - (hsb >> 3)) & (pw - 1);
                for (c = -1; c <= width / 8 && !need_b; c++, tx = (tx + 1) & (pw - 1)) {
                    uint32_t ea = (rowbase + (uint32_t)tx * 2) & 0xFFFF;
                    REC_EA(ea);
                    if (vdp_vram[ea] & 0x80) need_b = 1;
                }
            }
        }
        if (need_b) render_plane(lb, line, width, (uint32_t)(vdp_reg[4] & 7) << 13, hsb, 1, 0, width);
        else memset(lb_, 0, sizeof lb_);
    } else {
    render_plane(lb, line, width, (uint32_t)(vdp_reg[4] & 7) << 13, hsb, 1, 0, width);
    if (win_to > win_from) {
        render_plane(la, line, width, (uint32_t)(vdp_reg[2] & 0x38) << 10, hsa, 0, 0, win_from);
        render_plane(la, line, width, (uint32_t)(vdp_reg[2] & 0x38) << 10, hsa, 0, win_to, width);
        render_window(la, line, width, win_from, win_to);
    } else {
        render_plane(la, line, width, (uint32_t)(vdp_reg[2] & 0x38) << 10, hsa, 0, 0, width);
    }
    }
    spr_x0 = width;
    spr_x1 = 0;
    render_sprites(ls, line, width);

    {
        /* which shows (highest priority first: a sprite, plane A, plane B with
         * priority, then without; else the backdrop): A or B first; then the
         * sprites where they are; then the colour of an entry (the backdrop for
         * one not opaque) */
        static uint32_t pal256[256];
        static uint32_t pal_bg = 1u << 31;
        static uint16_t pal_ver;
        if (pal_bg != bg || pal_ver != vdp_cram_version) {
            int i;
            for (i = 0; i < 256; i++) pal256[i] = (i & PIX_OPAQUE) ? palette_rgb[i & 0x3F] : bg;
            pal_bg = bg;
            pal_ver = vdp_cram_version;
        }
        {
            /* A shows where it is opaque, unless B has priority and A not: four
             * entries a word */
            uint32_t *wa = la_ + 4;
            const uint32_t *wb = lb_ + 4;
            int n = (width + 3) / 4, i;
            for (i = 0; i < n; i++) {
                uint32_t A = wa[i], B = wb[i];
                uint32_t aop = (A >> 7) & 0x01010101u, apr = (A >> 6) & 0x01010101u;
                uint32_t bhi = (B >> 7) & (B >> 6) & 0x01010101u;
                uint32_t win = aop & (apr | ~bhi) & 0x01010101u;
                uint32_t m = win * 0xFFu;
                wa[i] = (A & m) | (B & ~m);
            }
        }
        for (x = spr_x0; x < spr_x1; x++) {
            uint8_t s = ls[x], ab = la[x];
            if ((s & PIX_OPAQUE) && ((s & PIX_PRIO) || (ab & (PIX_OPAQUE | PIX_PRIO)) != (PIX_OPAQUE | PIX_PRIO))) la[x] = s;
        }
        if (rec_line == line) {
            /* (and which colours it shows: the line cache follows only those) */
            uint64_t used = 0;
            for (x = 0; x < width; x++) {
                uint8_t c = la[x];
                fb[x] = pal256[c];
                if (c & PIX_OPAQUE) used |= 1ull << (c & 0x3F);
            }
            rec_cols[line] = used;
        } else
            for (x = 0; x < width; x++) fb[x] = pal256[la[x]];
    }
    for (; x < VDP_MAX_WIDTH; x++) fb[x] = 0;
    draw_overlays(fb, line, width);
    if (rec_line == line) {
        /* (what it was drawn from, for the next time) */
        line_cache[line].deps = line_deps(line);
        line_cache[line].colours = line_colours(line);
        line_cache[line].writes = vram_writes_nosat;
        if (rec_over[line]) line_cache[line].valid = 0;
        rec_line = -1;
    }
#ifdef TJE_LINE_CACHE_VERIFY
    if (line_verify) {
        if (memcmp(verify_px, fb, sizeof verify_px)) {
            fprintf(stderr, "line cache: line %d kept but not the same\n", line);
            vdp_line_gen[line]++;
        }
        line_verify = 0;
    }
#endif
}

/* ---- snapshots ---------------------------------------------------------- */
void vdp_save(Ser *s)
{
    int i;
    ser_bytes(s, vdp_vram, sizeof vdp_vram);
    for (i = 0; i < 64; i++) ser_u16(s, vdp_cram[i]);
    for (i = 0; i < 40; i++) ser_u16(s, vdp_vsram[i]);
    ser_bytes(s, vdp_reg, sizeof vdp_reg);
    ser_u8(s, (uint32_t)write_pending);
    ser_u32(s, code);
    ser_u32(s, addr);
    ser_u8(s, (uint32_t)fill_pending);
    ser_u8(s, (uint32_t)vblank_flag);
    ser_u8(s, (uint32_t)vint_flag);
    ser_u16(s, (uint32_t)cur_line);
}

void vdp_load(Ser *s)
{
    int i;
    des_bytes(s, vdp_vram, sizeof vdp_vram);
    vdp_tiles_all_dirty();
    for (i = 0; i < 64; i++) vdp_cram[i] = (uint16_t)des_u16(s);
    for (i = 0; i < 40; i++) vdp_vsram[i] = (uint16_t)des_u16(s);
    des_bytes(s, vdp_reg, sizeof vdp_reg);
    write_pending = (int)des_u8(s);
    code = des_u32(s);
    addr = des_u32(s);
    fill_pending = (int)des_u8(s);
    vblank_flag = (int)des_u8(s);
    vint_flag = (int)des_u8(s);
    cur_line = (int)des_u16(s);
    vdp_refresh_palette();
}
