/** \file
 * M50 RAW video bring-up probe (unofficial nlantz79 fork, AI-assisted).
 *
 * Purely diagnostic. Everything here is triggered manually from
 * Debug -> "M50 RAW probe" and writes plain files to ML/LOGS/.
 *
 * Safety rules for this file:
 *  - only RAM is read (never MMIO: on DIGIC 8, touching EDMAC MMIO before
 *    its power domain is woken can hard-lock the camera);
 *  - nothing is written to camera ROM or Canon properties;
 *  - the only Canon calls are the debug eventprocs that upstream raw.c
 *    already uses on DIGIC 8 (lv_set_mm, lv_save_raw) and dumpf, and the
 *    LV-raw ones only run when the user explicitly enables them (default OFF,
 *    not saved across reboots).
 *
 * The RAM addresses sampled below are NOT verified. They come from a forum
 * report by another M50 developer (fw 1.1.0):
 *   https://www.magiclantern.fm/forum/index.php?topic=23296.350
 *   ("Raw state struct base 0xD1C4 = allocation size, 0xD1C8 = raw buffer
 *     pointer"; 0xD128/0xD130/0xD134/0xD180 seen changing per frame)
 * The probe's job is to confirm or refute that on a real camera.
 */
/*
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef CONFIG_HELLO_WORLD
#include <dryos.h>
#include <menu.h>
#include <bmp.h>
#include <propvalues.h>
#include <notify_box.h>
#include <fio-ml.h>
#include <version.h>
#include <raw.h>
#include <chdk-dng.h>
#include <config.h>
#include <property.h>
#include <tasks.h>
#include <tskmon.h>
#include <patch.h>
#include "patch_mmu.h"
#include <edmac.h>
#include "fps-engio_per_cam.h"     /* Bilal Fakhouri: FPS timer registers (850c229b5) */

#define RP_LOG          "ML/LOGS/RAWPRB.LOG"
#define RP_DUMP         "ML/LOGS/RAWBUF.BIN"

/* RAM window sampled (OS globals, forum-reported area) */
#define RP_WIN_START    0xD0C0
#define RP_WIN_END      0xD200      /* exclusive */
#define RP_WIN_WORDS    ((RP_WIN_END - RP_WIN_START) / 4)
#define RP_SAMPLES      60
#define RP_SAMPLE_MS    10

/* forum-reported raw state (unverified) */
#define RP_RAW_SIZE_ADDR 0xD1C4
#define RP_RAW_PTR_ADDR  0xD1C8

#define RP_RAM_SIZE      0x40000000  /* M50: 1 GB (qemu-eos model_list.c) */
#define RP_DUMP_MAX      (8 * 1024 * 1024)
#define RP_CHUNK         (256 * 1024)

static int rp_enable_lv_raw = 0;    /* NOT persisted, always OFF at boot */
static int rp_busy = 0;

/* v9: a probe action started from the ML menu runs while the menu is still
 * open. With "Canon menu"/"Play" backing (m50.menu.dlg = 1/2) Canon leaves
 * LiveView behind the ML menu, so lv == 0 and every LV test refused with
 * "enter LiveView first". Close the ML menu and wait for LV to come back. */
extern int m50_menu_dlg;
extern int m50_movie_detect;
static int rp_need_lv(void)
{
    if (lv) return 1;
    if (!gui_menu_shown()) return 0;
    gui_stop_menu();
    for (int i = 0; i < 40 && !lv; i++) msleep(100);    /* up to 4 s */
    if (lv) msleep(500);                                 /* let LV settle */
    return lv;
}
static int rp_lv_raw_on = 0;

/* v19: movie-mode detection. Nick's dial was on VIDEO in probe18/19 but
 * is_movie_mode() said 0 and shooting_mode (PROP_SHOOTING_MODE_2) said 3,
 * the same as photo M in probe17. Record the raw values of every candidate
 * property and the last changes, so the next log shows which one moves. */
static struct { uint32_t t, prop, v0, v1, v2; } rp_mp_log[24];
static int rp_mp_n;
static uint32_t rp_mp_val[6][3];
static void rp_mp_note(int idx, unsigned prop, void *buf, unsigned len)
{
    uint32_t *b = buf;
    uint32_t v0 = len >= 4 ? b[0] : (len ? *(uint8_t *)buf : 0);
    uint32_t v1 = len >= 8 ? b[1] : 0, v2 = len >= 12 ? b[2] : 0;
    rp_mp_val[idx][0] = v0; rp_mp_val[idx][1] = v1; rp_mp_val[idx][2] = v2;
    int i = rp_mp_n % 24;
    rp_mp_log[i].t = get_ms_clock(); rp_mp_log[i].prop = prop;
    rp_mp_log[i].v0 = v0; rp_mp_log[i].v1 = v1; rp_mp_log[i].v2 = v2;
    rp_mp_n++;
}
PROP_HANDLER(PROP_SHOOTING_MODE)   { rp_mp_note(0, property, buf, len); }
PROP_HANDLER(PROP_SHOOTING_MODE_2) { rp_mp_note(1, property, buf, len); }
PROP_HANDLER(PROP_SHOOTING_TYPE)   { rp_mp_note(2, property, buf, len); }
PROP_HANDLER(PROP_LV_MOVIE_SELECT) { rp_mp_note(3, property, buf, len); }
PROP_HANDLER(PROP_AE_MODE_MOVIE)   { rp_mp_note(4, property, buf, len); }
PROP_HANDLER(PROP_VIDEO_MODE)      { rp_mp_note(5, property, buf, len); }

static void rp_mp_dump(FILE *f)
{
    if (!f) return;
    my_fprintf(f, "mode props: SHOOTING_MODE %X, _2 %X, SHOOTING_TYPE %X, LV_MOVIE_SELECT %X, AE_MODE_MOVIE %X, VIDEO_MODE %X %X %X\n",
               rp_mp_val[0][0], rp_mp_val[1][0], rp_mp_val[2][0], rp_mp_val[3][0], rp_mp_val[4][0],
               rp_mp_val[5][0], rp_mp_val[5][1], rp_mp_val[5][2]);
    int n = MIN(rp_mp_n, 24);
    for (int j = rp_mp_n - n; j < rp_mp_n; j++)
    {
        int i = j % 24;
        my_fprintf(f, "mode prop change t=%d %08X = %X %X %X\n", rp_mp_log[i].t, rp_mp_log[i].prop,
                   rp_mp_log[i].v0, rp_mp_log[i].v1, rp_mp_log[i].v2);
    }
}

static FILE *rp_open_log(void)
{
    FILE *f = FIO_CreateFileOrAppend(RP_LOG);
    if (f)
    {
        my_fprintf(f, "\n===== %s, t=%d ms, lv=%d movie=%d shootmode=%X dispsize=%d rec=%d =====\n",
                   build_version, get_ms_clock(), lv, is_movie_mode(), shooting_mode,
                   lv_dispsize, RECORDING ? 1 : 0);
        rp_mp_dump(f);
    }
    return f;
}

static int rp_valid_ram_ptr(uint32_t p)
{
    uint32_t c = (uint32_t)CACHEABLE(p);
    return p != 0 && (p & 3) == 0 && c >= 0x100000 && c < RP_RAM_SIZE;
}

static void rp_lv_raw_start(FILE *f)
{
    if (!rp_enable_lv_raw || rp_lv_raw_on) return;
    /* same sequence as raw_lv_enable() in src/raw.c for CONFIG_DIGIC_VIII */
    int r1 = call("lv_set_mm", 1);
    int r2 = call("lv_save_raw", 1);
    rp_lv_raw_on = 1;
    if (f) my_fprintf(f, "LV raw requested: lv_set_mm(1)=%d lv_save_raw(1)=%d\n", r1, r2);
    msleep(500);
}

static void rp_lv_raw_stop(FILE *f)
{
    if (!rp_lv_raw_on) return;
    /* same as raw_lv_disable() in src/raw.c */
    int r = call("lv_save_raw", 0);
    rp_lv_raw_on = 0;
    if (f) my_fprintf(f, "LV raw released: lv_save_raw(0)=%d (power-cycle to fully reset)\n", r);
}

/* Sample the RAM window, log which words change and how. */
static void rp_sample_globals(void)
{
    if (rp_busy) return;
    rp_busy = 1;

    if (!rp_need_lv())
    {
        NotifyBox(3000, "RAW probe: enter LiveView first");
        rp_busy = 0;
        return;
    }

    FILE *f = rp_open_log();
    if (!f)
    {
        NotifyBox(3000, "RAW probe: cannot open " RP_LOG);
        rp_busy = 0;
        return;
    }

    uint32_t *s = malloc(RP_SAMPLES * RP_WIN_WORDS * 4);
    int *t = malloc(RP_SAMPLES * sizeof(int));
    if (!s || !t)
    {
        my_fprintf(f, "malloc failed\n");
        goto out;
    }

    rp_lv_raw_start(f);
    NotifyBox(2000, "RAW probe: sampling...");
    info_led_on();

    for (int i = 0; i < RP_SAMPLES; i++)
    {
        t[i] = get_ms_clock();
        for (int w = 0; w < RP_WIN_WORDS; w++)
        {
            /* uncached alias: plain RAM read, avoids stale cache lines */
            s[i * RP_WIN_WORDS + w] = MEM(UNCACHEABLE(RP_WIN_START + w * 4));
        }
        msleep(RP_SAMPLE_MS);
    }
    info_led_off();

    my_fprintf(f, "Sampled 0x%X..0x%X, %d samples over %d ms\n",
               RP_WIN_START, RP_WIN_END - 4, RP_SAMPLES, t[RP_SAMPLES - 1] - t[0]);
    my_fprintf(f, "addr     first    last     changes incr1 min      max\n");

    for (int w = 0; w < RP_WIN_WORDS; w++)
    {
        uint32_t first = s[w], prev = first, mn = first, mx = first;
        int changes = 0, incr1 = 0;
        for (int i = 1; i < RP_SAMPLES; i++)
        {
            uint32_t v = s[i * RP_WIN_WORDS + w];
            if (v != prev) changes++;
            if (v == prev + 1) incr1++;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
            prev = v;
        }
        my_fprintf(f, "%04X: %08X %08X %7d %5d %08X %08X%s\n",
                   RP_WIN_START + w * 4, first, prev, changes, incr1, mn, mx,
                   changes ? " *" : "");
    }

    /* full trace of the words the forum report singled out */
    static const uint32_t focus[] = { 0xD128, 0xD130, 0xD134, 0xD180, 0xD1C4, 0xD1C8, 0xD1D8 };
    for (int k = 0; k < COUNT(focus); k++)
    {
        int w = (focus[k] - RP_WIN_START) / 4;
        my_fprintf(f, "trace %04X:", focus[k]);
        for (int i = 0; i < RP_SAMPLES; i++)
            my_fprintf(f, " %X", s[i * RP_WIN_WORDS + w]);
        my_fprintf(f, "\n");
    }

    uint32_t ptr = MEM(UNCACHEABLE(RP_RAW_PTR_ADDR));
    uint32_t sz  = MEM(UNCACHEABLE(RP_RAW_SIZE_ADDR));
    my_fprintf(f, "candidate raw ptr @%X = %08X (%s), size @%X = %08X (%d)\n",
               RP_RAW_PTR_ADDR, ptr, rp_valid_ram_ptr(ptr) ? "looks like RAM" : "NOT a RAM pointer",
               RP_RAW_SIZE_ADDR, sz, sz);

    rp_lv_raw_stop(f);
    NotifyBox(3000, "RAW probe: done, see " RP_LOG);

out:
    if (s) free(s);
    if (t) free(t);
    FIO_CloseFile(f);
    rp_busy = 0;
}

/* Copy the candidate raw buffer (RAM only) to the card for offline analysis. */
static void rp_dump_buffer(void)
{
    if (rp_busy) return;
    rp_busy = 1;

    if (!rp_need_lv())
    {
        NotifyBox(3000, "RAW probe: enter LiveView first");
        rp_busy = 0;
        return;
    }

    FILE *f = rp_open_log();
    if (!f)
    {
        rp_busy = 0;
        return;
    }

    void *chunk = 0;
    FILE *d = 0;

    rp_lv_raw_start(f);

    uint32_t ptr = MEM(UNCACHEABLE(RP_RAW_PTR_ADDR));
    uint32_t sz  = MEM(UNCACHEABLE(RP_RAW_SIZE_ADDR));
    my_fprintf(f, "dump: ptr @%X = %08X, size @%X = %08X\n",
               RP_RAW_PTR_ADDR, ptr, RP_RAW_SIZE_ADDR, sz);

    if (!rp_valid_ram_ptr(ptr))
    {
        my_fprintf(f, "dump: pointer is not inside 1GB RAM, refusing to read it\n");
        NotifyBox(4000, "RAW probe: no valid buffer ptr (see log)");
        goto out;
    }

    uint32_t len = sz;
    if (len == 0 || len > RP_DUMP_MAX) len = RP_DUMP_MAX;
    if ((uint32_t)CACHEABLE(ptr) + len > RP_RAM_SIZE)
        len = RP_RAM_SIZE - (uint32_t)CACHEABLE(ptr);
    len &= ~(RP_CHUNK - 1);
    if (!len) len = RP_CHUNK;

    my_fprintf(f, "dump: first words:");
    for (int i = 0; i < 16; i++)
        my_fprintf(f, " %08X", MEM(UNCACHEABLE(ptr + i * 4)));
    my_fprintf(f, "\n");

    chunk = fio_malloc(RP_CHUNK);
    d = FIO_CreateFile(RP_DUMP);
    if (!chunk || !d)
    {
        my_fprintf(f, "dump: alloc/open failed (chunk=%p file=%p)\n", chunk, d);
        goto out;
    }

    NotifyBox(10000, "RAW probe: writing %d KB...", len / 1024);
    info_led_on();
    uint32_t done = 0;
    while (done < len)
    {
        /* copy from the uncached alias, so we see what is really in RAM */
        memcpy(chunk, UNCACHEABLE(ptr + done), RP_CHUNK);
        if (FIO_WriteFile(d, chunk, RP_CHUNK) != RP_CHUNK)
        {
            my_fprintf(f, "dump: write error at offset %X\n", done);
            break;
        }
        done += RP_CHUNK;
    }
    info_led_off();
    my_fprintf(f, "dump: wrote %d bytes from %08X to " RP_DUMP "\n", done, ptr);
    NotifyBox(4000, "RAW probe: wrote %d KB", done / 1024);

out:
    rp_lv_raw_stop(f);
    if (d) FIO_CloseFile(d);
    if (chunk) fio_free(chunk);
    FIO_CloseFile(f);
    rp_busy = 0;
}

/*
 * ---- probe v2 (after Nick's first run, commit df9431f) ----
 *
 * Findings from that run (photo-mode LiveView, 1x, lv_save_raw(1) active):
 *  - the RAM at the pointer in 0xD1C8 holds a real 14-bit packed Bayer frame
 *    (ML raw_pixblock packing, black level ~2047, optical black on the left);
 *  - row pitch measured offline: 4368 px = 7644 bytes; active image starts
 *    around column 264 / row 34;
 *  - 0xD1D8 increments once per LV frame (~40 ms), 0xD130 looks like a
 *    millisecond frame timestamp advancing by the value in 0xD128 (40/50).
 * All of this is from ONE mode; other modes (movie, zoom) may differ.
 * UPDATE (probe 2): in photo LV and 1080p movie the frame was 2096 px wide
 * (pitch 3668, OB 88 cols / 34 rows); v3 reads geometry from Canon (0x12748).
 */
#define RP_FRAME_CTR_ADDR   0xD1D8
#define RP_SNAP_MAX         (16 * 1024 * 1024)
#define RP_SNAP_CHUNK       (1024 * 1024)
#define RP_SNAP_MAXCHUNKS   (RP_SNAP_MAX / RP_SNAP_CHUNK)
#define RP_SNAP_FILE        "ML/LOGS/RAWFRM.BIN"

static uint32_t rp_ctr(void)
{
    return MEM(UNCACHEABLE(RP_FRAME_CTR_ADDR));
}

/* wait for the LV frame counter to change; returns 1 if it did */
static int rp_wait_frame(int timeout_ms)
{
    uint32_t c = rp_ctr();
    int t0 = get_ms_clock();
    while (get_ms_clock() - t0 < timeout_ms)
    {
        if (rp_ctr() != c) return 1;
        msleep(2);
    }
    return 0;
}

/* decode one 14-bit pixel from ML's raw_pixblock packing (8 px / 14 bytes) */
static int rp_px14(uint32_t buf, int pitch, int x, int y)
{
    volatile uint16_t *w = (volatile uint16_t *)UNCACHEABLE(buf + y * pitch + (x / 8) * 14);
    switch (x & 7)
    {
        case 0: return w[0] >> 2;
        case 1: return ((w[0] & 0x3) << 12) | (w[1] >> 4);
        case 2: return ((w[1] & 0xF) << 10) | (w[2] >> 6);
        case 3: return ((w[2] & 0x3F) << 8) | (w[3] >> 8);
        case 4: return ((w[3] & 0xFF) << 6) | (w[4] >> 10);
        case 5: return ((w[4] & 0x3FF) << 4) | (w[5] >> 12);
        case 6: return ((w[5] & 0xFFF) << 2) | (w[6] >> 14);
        default: return w[6] & 0x3FFF;
    }
}

/*
 * ---- v3: Canon's own LV raw state (found in Nick's ROM dump, fw 1.1.0) ----
 *
 * ROM facts (static analysis of ROM0, addresses in Canon fw 1.1.0):
 *  - eventproc table: lv_save_raw -> 0xE00DB9BC, lv_raw_dump -> 0xE00DBA60,
 *    lv_set_mm -> 0xE080CE5E, lv_set_raw -> 0xE080CD9C.
 *  - lv_raw_dump gets its address from 0xE080D4EC = MEM(0x12748 + 0x58)
 *    and its size from 0xE080D4DA = MEM(+0x10) * MEM(+0x14) * 7 / 4
 *    (=> +0x10 width px, +0x14 height lines, 14 bits per pixel, no padding).
 *  - per-frame setup at 0xE080D36E picks width/height from one of the
 *    (+0x18,+0x1C) (+0x20,+0x24) (+0x2C,+0x30) (+0x34,+0x38) pairs by mode,
 *    copies the destination buffer into +0x58, then programs EDMAC
 *    channel 3 (set size 0xE054A9BA, set address 0xE054A9AE, 0xE054A46E).
 *  - DMAC table at 0xE0DD7BA0: channel 3 MMIO base = 0xD0420200.
 *    (We do NOT touch that MMIO here.)
 * Runtime values must still be confirmed on the camera: that is what
 * "Log Canon raw state" is for.
 */
#define RP_CANON_RAW_STATE  0x12748
/* verified on Nick's probe-4 DNGs: clipped highlights pile up at exactly 16383
 * (1344 px, all four CFA sites); black measured 2046 from optical black */
#define RP_WHITE_LEVEL      16383
#define RP_DNG_FILE         "ML/LOGS/M50RAW.DNG"
#define RP_FRAME_FILE       "ML/LOGS/M50FRM.RAW"
#define RP_CHUNK_1M         (1024 * 1024)
#define RP_CS(off)          MEM(UNCACHEABLE(RP_CANON_RAW_STATE + (off)))

struct rp_geom
{
    uint32_t buf;
    int w, h, pitch;
    int x1, y1;         /* first active (non optical-black) column / row */
    int valid;
};

static void rp_get_geom(struct rp_geom *g)
{
    g->buf = RP_CS(0x58);
    g->w = RP_CS(0x10);
    g->h = RP_CS(0x14);
    g->pitch = g->w * 7 / 4;
    /* optical black, measured from Nick's dumps (not from ROM):
     * 2096-wide modes: 88 columns; 4368-wide: 264; top: 34 rows in all */
    g->x1 = (g->w == 2096) ? 88 : (g->w == 4368) ? 264 : 0;
    g->y1 = 34;
    g->valid = rp_valid_ram_ptr(g->buf) &&
               g->w >= 256 && g->w <= 8192 && (g->w % 8) == 0 &&
               g->h >= 64 && g->h <= 5000 &&
               (uint32_t)CACHEABLE(g->buf) + g->pitch * g->h <= RP_RAM_SIZE;
}

static void rp_log_state(FILE *f)
{
    if (!f) return;
    struct rp_geom g;
    rp_get_geom(&g);
    my_fprintf(f, "canon raw state @%X:", RP_CANON_RAW_STATE);
    for (int o = 0; o <= 0x68; o += 4)
        my_fprintf(f, "%s%02X=%X", (o % 32) ? " " : "\n  ", o, RP_CS(o));
    my_fprintf(f, "\nFPS timers (read only): A %d (A+4 %d) B %d\n", lv ? get_fps_register_a() : -1, lv ? get_fps_register_a_default() : -1, lv ? get_fps_register_b() : -1);
    my_fprintf(f, "geom: buf=%08X w=%d h=%d pitch=%d frame=%d valid=%d (D1C8=%08X D1C4=%08X)\n",
               g.buf, g.w, g.h, g.pitch, g.pitch * g.h, g.valid,
               MEM(UNCACHEABLE(RP_RAW_PTR_ADDR)), MEM(UNCACHEABLE(RP_RAW_SIZE_ADDR)));
}

static void rp_log_state_menu(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    FILE *f = rp_open_log();
    int was = rp_enable_lv_raw;
    rp_enable_lv_raw = 1;
    if (lv) rp_lv_raw_start(f);
    rp_enable_lv_raw = was;
    rp_log_state(f);
    struct rp_geom g;
    rp_get_geom(&g);
    NotifyBox(5000, "raw state: %dx%d buf %08X %s", g.w, g.h, g.buf, g.valid ? "OK" : "INVALID");
    rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    rp_busy = 0;
}

/* mean of optical black (left columns), 14-bit */
static int rp_black(uint32_t buf, int pitch, int x1, int y0, int y1)
{
    int xe = (x1 > 24) ? x1 - 8 : 64;
    int sum = 0, n = 0;
    for (int y = y0; y < y1; y += 4)
        for (int x = 8; x < xe; x += 4)
        {
            sum += rp_px14(buf, pitch, x, y);
            n++;
        }
    return n ? sum / n : 0;
}

/* One LiveView raw frame -> ML/LOGS/M50RAW.DNG (uses ML's chdk-dng writer). */
static void rp_save_dng(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    if (!rp_need_lv())
    {
        NotifyBox(3000, "RAW probe: enter LiveView first");
        rp_busy = 0;
        return;
    }
    FILE *f = rp_open_log();
    void *copy = 0;

    int was = rp_enable_lv_raw;
    rp_enable_lv_raw = 1;
    rp_lv_raw_start(f);
    rp_enable_lv_raw = was;

    rp_log_state(f);
    struct rp_geom g;
    rp_get_geom(&g);
    if (!g.valid)
    {
        NotifyBox(5000, "DNG: raw geometry invalid (%dx%d), see log", g.w, g.h);
        goto out;
    }
    int size = g.pitch * g.h;
    copy = fio_malloc(size);
    if (!copy)
    {
        my_fprintf(f, "dng: fio_malloc(%d) failed\n", size);
        NotifyBox(4000, "DNG: out of memory");
        goto out;
    }
    rp_wait_frame(200);
    int t0 = get_ms_clock();
    uint32_t c0 = rp_ctr();
    memcpy(copy, UNCACHEABLE(g.buf), size);
    uint32_t c1 = rp_ctr();
    int t1 = get_ms_clock();

    int black = rp_black((uint32_t)copy, g.pitch, g.x1, g.y1, g.h);

    /* borrow ML's global raw_info (unused on this cam: no CONFIG_RAW_LIVEVIEW),
     * so the DNG thumbnail code (raw_get_pixel) reads our copy; restore after. */
    struct raw_info saved = raw_info;
    raw_info.buffer = copy;
    raw_info.width = g.w;
    raw_info.height = g.h;
    raw_info.pitch = g.pitch;
    raw_info.frame_size = size;
    raw_info.bits_per_pixel = 14;
    raw_info.black_level = black;
    raw_info.white_level = RP_WHITE_LEVEL;
    /* CFA verified on Nick's DNGs (probe 4): R at even row / even column,
     * i.e. RGGB starting at (34, 88). */
    raw_info.active_area.y1 = g.y1;
    raw_info.active_area.x1 = g.x1;
    raw_info.active_area.y2 = g.h - ((g.h - g.y1) & 1);
    raw_info.active_area.x2 = g.w - ((g.w - g.x1) & 1);
    raw_info.jpeg.x = 0;
    raw_info.jpeg.y = 0;
    raw_info.jpeg.width = raw_info.active_area.x2 - raw_info.active_area.x1;
    raw_info.jpeg.height = raw_info.active_area.y2 - raw_info.active_area.y1;
    raw_info.exposure_bias[0] = 0;
    raw_info.exposure_bias[1] = 1;
    raw_info.cfa_pattern = 0x02010100;

    NotifyBox(10000, "DNG: writing %dx%d...", g.w, g.h);
    /* v4: save next to the other probe files (ML/LOGS is known writable) */
    int ok = save_dng(RP_DNG_FILE, &raw_info);
    raw_info = saved;

    my_fprintf(f, "dng: %dx%d pitch %d copy %d ms frames %X->%X black=%d white=%d ok=%d err=%d ret=%d pos=%d -> %s\n",
               g.w, g.h, g.pitch, t1 - t0, c0, c1, black, RP_WHITE_LEVEL, ok,
               dng_last_error, dng_last_ret, dng_last_pos, RP_DNG_FILE);
    if (ok)
    {
        NotifyBox(5000, "DNG saved: ML/LOGS/M50RAW.DNG (%dx%d)", g.w, g.h);
    }
    else
    {
        /* fallback: plain frame dump in 1 MB writes (the path the snapshot
         * already proved), so the run isn't wasted; converted on the PC.
         * if err=5 the data is already byte-reversed (DNG order). */
        int fw = 0;
        FILE *d = FIO_CreateFile(RP_FRAME_FILE);
        if (d)
        {
            for (int pos = 0; pos < size; pos += RP_CHUNK_1M)
            {
                int n = MIN(RP_CHUNK_1M, size - pos);
                int r = FIO_WriteFile(d, copy + pos, n);
                if (r != n)
                {
                    my_fprintf(f, "frame: write at %d returned %d\n", pos, r);
                    break;
                }
                fw += n;
            }
            FIO_CloseFile(d);
        }
        my_fprintf(f, "frame fallback: %s %d/%d bytes, %dx%d pitch %d swapped=%d\n",
                   d ? RP_FRAME_FILE : "CREATE FAILED", fw, size, g.w, g.h, g.pitch,
                   dng_last_error == 5);
        NotifyBox(6000, "DNG FAILED err=%d ret=%d; frame %s", dng_last_error, dng_last_ret,
                  fw == size ? "saved as M50FRM.RAW" : "not saved");
    }

out:
    rp_lv_raw_stop(f);
    if (copy) fio_free(copy);
    if (f) FIO_CloseFile(f);
    rp_busy = 0;
}

/* Grab one whole raw frame into RAM as fast as possible, then save it. */
static void rp_snapshot(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    if (!rp_need_lv())
    {
        NotifyBox(3000, "RAW probe: enter LiveView first");
        rp_busy = 0;
        return;
    }
    FILE *f = rp_open_log();
    if (!f) { rp_busy = 0; return; }

    void *chunks[RP_SNAP_MAXCHUNKS] = {0};
    int nchunks = 0;
    FILE *d = 0;

    /* this item needs the raw stream, so it turns it on itself
     * (same calls as the toggle; tested without problems in run B) */
    int was = rp_enable_lv_raw;
    rp_enable_lv_raw = 1;
    rp_lv_raw_start(f);
    rp_enable_lv_raw = was;

    uint32_t ptr = MEM(UNCACHEABLE(RP_RAW_PTR_ADDR));
    uint32_t sz  = MEM(UNCACHEABLE(RP_RAW_SIZE_ADDR));
    if (!rp_valid_ram_ptr(ptr))
    {
        my_fprintf(f, "snap: ptr %08X not RAM, abort\n", ptr);
        NotifyBox(4000, "RAW probe: no valid buffer ptr");
        goto out;
    }
    rp_log_state(f);
    struct rp_geom g;
    rp_get_geom(&g);
    uint32_t len = (sz && sz <= RP_SNAP_MAX) ? sz : RP_SNAP_MAX;
    if (g.valid && g.buf == ptr) len = g.pitch * g.h;  /* just the frame */
    if ((uint32_t)CACHEABLE(ptr) + len > RP_RAM_SIZE)
        len = RP_RAM_SIZE - (uint32_t)CACHEABLE(ptr);

    for (nchunks = 0; (uint32_t)nchunks * RP_SNAP_CHUNK < len && nchunks < RP_SNAP_MAXCHUNKS; nchunks++)
    {
        chunks[nchunks] = fio_malloc(RP_SNAP_CHUNK);
        if (!chunks[nchunks]) break;
    }
    if ((uint32_t)nchunks * RP_SNAP_CHUNK < len)
    {
        my_fprintf(f, "snap: only got %d x 1MB, saving %d bytes of %d\n",
                   nchunks, nchunks * RP_SNAP_CHUNK, len);
        len = nchunks * RP_SNAP_CHUNK;
    }
    if (!len) goto out;

    int synced = rp_wait_frame(200);
    uint32_t c0 = rp_ctr();
    int t0 = get_ms_clock();
    for (int i = 0; i < nchunks; i++)
    {
        uint32_t off = i * RP_SNAP_CHUNK;
        uint32_t n = MIN(RP_SNAP_CHUNK, len - off);
        memcpy(chunks[i], UNCACHEABLE(ptr + off), n);
    }
    int t1 = get_ms_clock();
    uint32_t c1 = rp_ctr();

    my_fprintf(f, "snap: ptr=%08X len=%d (D1C4=%08X) synced=%d copy=%d ms frames %X->%X D128=%X D130=%X\n",
               ptr, len, sz, synced, t1 - t0, c0, c1,
               MEM(UNCACHEABLE(0xD128)), MEM(UNCACHEABLE(0xD130)));

    d = FIO_CreateFile(RP_SNAP_FILE);
    if (!d) { my_fprintf(f, "snap: cannot create file\n"); goto out; }
    NotifyBox(10000, "RAW probe: saving %d KB...", len / 1024);
    info_led_on();
    uint32_t done = 0;
    for (int i = 0; i < nchunks && done < len; i++)
    {
        uint32_t n = MIN(RP_SNAP_CHUNK, len - done);
        if (FIO_WriteFile(d, chunks[i], n) != (int)n)
        {
            my_fprintf(f, "snap: write error at %X\n", done);
            break;
        }
        done += n;
    }
    info_led_off();
    my_fprintf(f, "snap: wrote %d bytes to " RP_SNAP_FILE "\n", done);
    NotifyBox(4000, "RAW probe: frame saved (%d KB)", done / 1024);

out:
    rp_lv_raw_stop(f);
    if (d) FIO_CloseFile(d);
    for (int i = 0; i < RP_SNAP_MAXCHUNKS; i++)
        if (chunks[i]) fio_free(chunks[i]);
    FIO_CloseFile(f);
    rp_busy = 0;
}

/* First live use of the raw stream: read raw levels from the live buffer. */
static void rp_spotmeter(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    if (!rp_need_lv())
    {
        NotifyBox(3000, "RAW probe: enter LiveView first");
        rp_busy = 0;
        return;
    }
    FILE *f = rp_open_log();

    int was = rp_enable_lv_raw;
    rp_enable_lv_raw = 1;
    rp_lv_raw_start(f);
    rp_enable_lv_raw = was;

    rp_log_state(f);
    struct rp_geom g;
    rp_get_geom(&g);
    if (!g.valid)
    {
        NotifyBox(4000, "RAW probe: raw geometry invalid (%dx%d)", g.w, g.h);
        goto out;
    }
    /* v2 used a fixed 7644-byte pitch, which was wrong in Nick's modes
     * (real pitch there: 3668), so v2 read stale memory. Use Canon's values. */
    const uint32_t ptr = g.buf;
    const int pitch = g.pitch;
    /* centre of the region we know is valid (rows 34..~1090 seen so far) */
    const int cx = (g.x1 + g.w) / 2;
    const int cy = (g.y1 + g.h) / 2;

    for (int it = 0; it < 40; it++)
    {
        /* black: optical black columns 16..239 */
        int black = rp_black(ptr, pitch, g.x1, cy - 16, cy + 16);

        /* 32x32 box at centre, all four Bayer channels */
        int sum = 0, n = 0, mx = 0;
        for (int y = cy - 16; y < cy + 16; y++)
            for (int x = cx - 16; x < cx + 16; x++)
            {
                int v = rp_px14(ptr, pitch, x, y);
                sum += v; n++;
                if (v > mx) mx = v;
            }
        int avg = n ? sum / n : 0;
        NotifyBox(400, "RAW centre: avg %d max %d black %d (sig %d)",
                  avg, mx, black, avg - black);
        if (f && (it % 5) == 0)
            my_fprintf(f, "spot: ctr=%X avg=%d max=%d black=%d\n", rp_ctr(), avg, mx, black);
        rp_wait_frame(100);
        msleep(150);
    }

out:
    rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    rp_busy = 0;
}

static void rp_dumpf(void)
{
    /* Canon's own debug-log dump to card; recommended on the ML forum
     * for diagnosing ERR70 (topic=23296.350, names_are_hard). */
    NotifyBox(2000, "RAW probe: dumpf...");
    call("dumpf");
    NotifyBox(3000, "RAW probe: dumpf done (check card root)");
}

/*
 * ---- v5: raw recording prototype (MLV) ----
 * Grabs LiveView raw frames from Canon's buffer (0x12748+0x58) into a RAM
 * ring, a writer task streams them to ML/LOGS/M50TEST.MLV in 1 MB writes.
 * Measures what fps the camera can sustain; logs drops. No EDMAC, no MMIO,
 * no Canon settings changed. Stops on frame count, half-shutter, or error.
 * Known limits: Canon has ONE raw buffer, so a frame may be torn if a copy
 * takes longer than a frame; no audio; no proper fps metadata yet.
 */
#include "../../modules/raw_video/mlv_rec/mlv.h"

#define RP_REC_TESTFILE "ML/LOGS/M50TEST.MLV"
static char rp_rec_path[96] = RP_REC_TESTFILE;  /* v13: per-clip names for the RAW video recorder */
#define RP_REC_FILE     rp_rec_path
static int rp_rec_is_clip = 0;                  /* 1: started from the RAW video menu / SET */
/* v5 allocated up to 24 slots "until fio_malloc fails" (~87 MB): that drains
 * the shoot memory / system heap Canon needs in LiveView and is the prime
 * suspect for the freeze + reboot on Nick's camera. Keep the ring small. */
/* v9: 3 x 1.6 MB (5 MB) ran clean on Nick's camera. Allow up to 8 slots but
 * keep the whole ring under a 16 MB budget (far below the ~87 MB that
 * crashed v5). 720p -> 8 slots (12.9 MB), 1080p -> 4 slots (14.5 MB). */
#define RP_REC_SLOTS    32      /* v10: small/10-bit frames may use more, still bounded by budget */
#define RP_REC_BUDGET   (rp_rec_budget_tab[rp_rec_budget] * 1024 * 1024)
#define RP_ALIGN        512     /* card sector: every write starts and ends aligned */
#define RP_TRAIL        "ML/LOGS/RECTRAIL.LOG"

/* v10 presets: w x h (0 = full buffer / active area). x multiple of 8, y even */
static const int rp_res_w[] = { 0, 0, 1920, 1920, 1600, 1280, 1280, 1152, 640 };
static const int rp_res_h[] = { 0, 0, 1080,  800,  900,  720,  540,  648, 360 };
#define RP_RES_1280x720 5
static int rp_rec_res = RP_RES_1280x720;
static int rp_rec_bits = 0;     /* 0: 14-bit, 1: 12-bit, 2: 10-bit */
static const int rp_bits_tab[] = { 14, 12, 10 };
static int rp_rec_div = 0;      /* keep every (div+1)-th LV frame: paced, regular drops */
static int rp_rec_budget = 0;   /* ring memory: 16 MB proven (v9); 24/32 untested */
static const int rp_rec_budget_tab[] = { 16, 24, 32 };
static int rp_rec_ovf_stop = 0; /* 0: drop frames when the ring is full, 1: stop recording */
/* last measured card write speed (KB/s) from a REC run, for fps estimates */
CONFIG_INT("m50.rec.kbs", rp_rec_kbs, 16000);
static int rp_lv_fps1000 = 23976;  /* v9 MLV timestamps: 41.70 ms / frame in movie LV */
static int rp_rec_frames = 0;   /* index into rp_rec_frames_tab */
static int rp_rec_to_card = 0;  /* 0: RAM only (no file), 1: also write MLV */
static int rp_rec_cached = 1;   /* 0 uncached memcpy, 1 cached (v8: 29-38 ms/frame at 720p, stable) */
/* 0 = until half-shutter (10 min / 3.9 GB safety caps) */
static const int rp_rec_frames_tab[] = { 10, 30, 60, 100, 240, 0 };

static volatile int rp_rec_head, rp_rec_tail;   /* ring: producer head, writer tail */
static volatile int rp_rec_stop, rp_rec_wr_done, rp_rec_wr_err;
static volatile uint32_t rp_rec_written_bytes;
static volatile int rp_rec_write_ms;
static void *rp_rec_slot[RP_REC_SLOTS];
static int rp_rec_nslots = 1;
static uint32_t rp_rec_hdr_buf[(sizeof(mlv_file_hdr_t) + 3) / 4];
static int rp_rec_hdr_valid = 0;
static int rp_rec_slot_bytes;
static FILE *rp_rec_file;

/* v12: stopping. HALFSHUTTER_PRESSED is 0 on M50 (no RAM flag found), so
 * get_halfshutter_pressed() never fired and "until half-press" ran forever
 * (probe11). Now: GUI events seen in gui-common.c (half-shutter 0x5B as
 * defined in gui.h - unverified, SET, M.Fn/trash 0x1A - both verified in
 * MENUEVT) and PROP_HALF_SHUTTER request a stop; card door event too. */
static volatile int rp_rec_active = 0;
static volatile int rp_rec_stop_req = 0;    /* event code that stopped it (+0x10000 for prop) */
static volatile int rp_keylog[24];
static volatile int rp_keylog_n = 0;
static volatile int rp_halfprop_n = 0;

static int rv_try_start_from_key(int p);

int m50_rec_key(struct event * event)
{
    if (!event) return 1;
    if (!rp_rec_active) return rv_try_start_from_key(event->param);
    int p = event->param;
    if (rp_keylog_n < (int)COUNT(rp_keylog)) rp_keylog[rp_keylog_n++] = p;
    if (p == GMT_GUICMD_OPEN_SLOT_COVER || p == GMT_GUICMD_START_AS_CHECK || p == GMT_GUICMD_LOCK_OFF)
    {
        rp_rec_stop_req = p;        /* card door / power: stop now, let Canon go on */
        return 1;
    }
    if (p == BGMT_PRESS_HALFSHUTTER || p == BGMT_PRESS_SET || p == BGMT_TRASH)
    {
        if (!rp_rec_stop_req) rp_rec_stop_req = p;
        return 0;                   /* swallow: don't open menus while recording */
    }
    return 1;
}

PROP_HANDLER(PROP_HALF_SHUTTER)
{
    if (len >= 1 && ((uint8_t *)buf)[0])
    {
        rp_halfprop_n++;
        if (rp_rec_active && !rp_rec_stop_req) rp_rec_stop_req = (int)(0x10000 | PROP_HALF_SHUTTER);
    }
}

/* per-frame timing, dumped to ML/LOGS/RECFRM.CSV after a run (tearing study) */
// v32: 1936 (was 2000) frees 1 KB of bss so the trace build still fits before the MMU space
#define RP_FT_MAX 2000
// v33: moved to the heap (allocated once) to free ~31 KB of bss for the new test
static struct { uint32_t ctr, t_us, copy_us, ctr_after; } *rp_ft;

static int rp_res_dims(struct rp_geom *g, int res, int *cw, int *ch)
{
    int aw = (g->w - g->x1) & ~7, ah = (g->h - g->y1) & ~1;
    if (res == 0) { *cw = g->w; *ch = g->h; return 0; }
    *cw = res == 1 ? aw : MIN(rp_res_w[res], aw);
    *ch = res == 1 ? ah : MIN(rp_res_h[res], ah);
    return 1;
}

/* 14-bit Canon/ML packing (MSB-first bit stream in little-endian 16-bit words)
 * -> 12 or 10 bit, same packing (what mlv_lite writes). 8 pixels per step. */
static void rp_pack_row(uint16_t *o, const uint16_t *in, int w, int bits)
{
    for (int x = 0; x < w; x += 8, in += 7)
    {
        uint32_t w0 = in[0], w1 = in[1], w2 = in[2], w3 = in[3], w4 = in[4], w5 = in[5], w6 = in[6];
        uint32_t p0 = w0 >> 2;
        uint32_t p1 = ((w0 & 3) << 12)    | (w1 >> 4);
        uint32_t p2 = ((w1 & 15) << 10)   | (w2 >> 6);
        uint32_t p3 = ((w2 & 63) << 8)    | (w3 >> 8);
        uint32_t p4 = ((w3 & 255) << 6)   | (w4 >> 10);
        uint32_t p5 = ((w4 & 1023) << 4)  | (w5 >> 12);
        uint32_t p6 = ((w5 & 4095) << 2)  | (w6 >> 14);
        uint32_t p7 = w6 & 16383;
        if (bits == 12)
        {
            p0 >>= 2; p1 >>= 2; p2 >>= 2; p3 >>= 2; p4 >>= 2; p5 >>= 2; p6 >>= 2; p7 >>= 2;
            o[0] = (p0 << 4) | (p1 >> 8);
            o[1] = ((p1 & 0xFF) << 8) | (p2 >> 4);
            o[2] = ((p2 & 0xF) << 12) | p3;
            o[3] = (p4 << 4) | (p5 >> 8);
            o[4] = ((p5 & 0xFF) << 8) | (p6 >> 4);
            o[5] = ((p6 & 0xF) << 12) | p7;
            o += 6;
        }
        else
        {
            p0 >>= 4; p1 >>= 4; p2 >>= 4; p3 >>= 4; p4 >>= 4; p5 >>= 4; p6 >>= 4; p7 >>= 4;
            o[0] = (p0 << 6) | (p1 >> 4);
            o[1] = ((p1 & 0xF) << 12) | (p2 << 2) | (p3 >> 8);
            o[2] = ((p3 & 0xFF) << 8) | (p4 >> 2);
            o[3] = ((p4 & 3) << 14) | (p5 << 4) | (p6 >> 6);
            o[4] = ((p6 & 0x3F) << 10) | p7;
            o += 5;
        }
    }
}

/* sustained fps estimate: min(LV rate / skip, card speed / frame size) */
static int rp_est_fps100(int fbytes)
{
    int lv100 = rp_lv_fps1000 / 10 / (rp_rec_div + 1);
    int card100 = fbytes ? (int)((int64_t)rp_rec_kbs * 1024 * 100 / fbytes) : lv100;
    return MIN(lv100, card100);
}

/* clean+invalidate D-cache lines (Cortex-A9, 32 B lines) for a buffer we only
 * read through its cacheable alias; clean+inv never loses data */
static void rp_dcache_clean_inv(uint32_t start, uint32_t len)
{
    uint32_t a = start & ~31u, end = start + len;
    for (; a < end; a += 32)
        asm volatile("mcr p15, 0, %0, c7, c14, 1" : : "r"(a) : "memory");
    asm volatile("dsb" : : : "memory");
}

/* one line per step, file closed every time so it survives a crash */
static void rp_trail(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    FILE *t = FIO_CreateFileOrAppend(RP_TRAIL);
    if (!t) return;
    char ts[24];
    int m = snprintf(ts, sizeof(ts), "%d ", get_ms_clock());
    FIO_WriteFile(t, ts, m);
    FIO_WriteFile(t, buf, n);
    FIO_CloseFile(t);
}

/* v20: card write size per FIO_WriteFile call. Every recorder write was cut
 * into 1 MB pieces (a leftover from the DNG dump), so "bigger frames" never
 * meant bigger card writes: probe17-19 got 46-55 MB/s for 0.9 MB and 4 MB
 * frames alike. 0 = 1 MB (proven), 1 = 4 MB, 2 = 16 MB. */
CONFIG_INT("m50.raw.wsize", rp_wsize, 0);
static int rp_wchunk(void) { return rp_wsize == 2 ? 16 * RP_CHUNK_1M : rp_wsize == 1 ? 4 * RP_CHUNK_1M : RP_CHUNK_1M; }
static int rp_write_chunked(FILE *f, void *buf, int size)
{
    int ck = rp_wchunk();
    for (int pos = 0; pos < size; pos += ck)
    {
        int n = MIN(ck, size - pos);
        if (FIO_WriteFile(f, buf + pos, n) != n) return pos;
    }
    return size;
}

static uint32_t rp_stack_free_self(void);
#define RP_ZC_HDR 512
#define RP_RD_MAXBUF 6
static uint32_t rp_rd_buf[RP_RD_MAXBUF];    /* (defined with the redirect code below) */
static int rp_rd_n;
static int rp_rec_zc_run;               /* v17: zero-copy active in this run */
static void *rp_ring_block;             /* v20: one block holding all slots (contiguous), or 0 */
static volatile uint8_t rp_zc_q[8];     /* v18: redirect buffer index per queued frame (by slot) */
static uint32_t rp_zc_off;              /* byte offset of the first written row */
static int rp_rec_batches;
static void rp_rec_writer(void *unused)
{
    while (1)
    {
        if (rp_rec_tail == rp_rec_head)
        {
            if (rp_rec_stop) break;
            msleep(5);
            continue;
        }
        int i = rp_rec_tail % rp_rec_nslots;
        mlv_vidf_hdr_t *v = rp_rec_slot[i];
        int t0 = get_ms_clock();
        int n;
        if (rp_rec_zc_run)
        {
            /* v17 zero-copy: header + rows straight from the redirect buffer
             * Canon has finished with. v18: one write instead of two - probe17
             * wrote 40 MB/s with a separate 512 B header write per frame vs
             * 46-50 MB/s for the copy path. The header goes into the 512 B
             * just before the first row (row cy-1, outside the crop, or the
             * spare in front of the buffer); Canon rewrites it next pass. */
            void *d = (void *)(rp_rd_buf[rp_zc_q[i]] + rp_zc_off - RP_ZC_HDR);
            memcpy(d, v, RP_ZC_HDR);
            n = rp_write_chunked(rp_rec_file, d, v->blockSize);
        }
        else
        {
            /* v20: with a contiguous ring, write as many queued frames as fit in
             * one write-size chunk (not across the ring end) in one call */
            int k = 1;
            if (rp_ring_block)
            {
                int avail = rp_rec_head - rp_rec_tail;
                int room = rp_rec_nslots - i;
                int fit = MAX(1, rp_wchunk() / (int)v->blockSize);
                k = MIN(MIN(avail, room), fit);
                if (k < 1) k = 1;
            }
            int bytes = k * (int)v->blockSize;
            n = rp_write_chunked(rp_rec_file, v, bytes);
            if (n == bytes && k > 1)
            {
                rp_rec_write_ms += get_ms_clock() - t0;
                rp_rec_written_bytes += n;
                rp_rec_tail += k;
                rp_rec_batches++;
                continue;
            }
        }
        rp_rec_write_ms += get_ms_clock() - t0;
        if (n != (int)v->blockSize)
        {
            rp_trail("writer: short write %d/%d", n, (int)v->blockSize);
            rp_rec_wr_err = 1;
            rp_rec_written_bytes += n;
            break;
        }
        rp_rec_written_bytes += n;
        rp_rec_tail++;
    }
    rp_trail("writer stack: free %d of %d", rp_stack_free_self(), current_task->stackSize);
    rp_rec_wr_done = 1;
}

static MENU_UPDATE_FUNC(rp_rec_est_update)
{
    /* movie-mode LV geometry verified on Nick's camera: 2096x1164, OB 88/34 */
    struct rp_geom g = { .w = 2096, .h = 1164, .x1 = 88, .y1 = 34 };
    int cw, ch;
    rp_res_dims(&g, rp_rec_res, &cw, &ch);
    int bits = rp_rec_res == 0 ? 14 : rp_bits_tab[rp_rec_bits];
    if (bits != 14) cw &= ~7;
    int fb = (32 + cw * bits / 8 * ch + RP_ALIGN - 1) & ~(RP_ALIGN - 1);
    int e = rp_est_fps100(fb);
    MENU_SET_RINFO("~%d.%d fps", e / 100, (e % 100) / 10);
}

/* ---------------- v13: RAW video recorder (usable front end) ----------------
 * Uses the same engine as the REC test, with its own persistent settings,
 * per-clip file names and SET start/stop in LiveView. */
CONFIG_INT("m50.raw.enabled", rv_enabled, 0);
CONFIG_INT("m50.raw.res", rv_res, RP_RES_1280x720);
CONFIG_INT("m50.raw.bits", rv_bits, 2);          /* 10-bit */
CONFIG_INT("m50.raw.pace", rv_pace, 4);          /* 0..3: every 1..4th frame, 4: auto (match card) */
CONFIG_INT("m50.raw.setkey", rv_setkey, 1);      /* SET in LiveView starts/stops */
CONFIG_INT("m50.raw.ovf", rv_ovf_stop, 0);
CONFIG_INT("m50.raw.num", rp_clip_num, 0);
CONFIG_INT("m50.raw.redirect", rp_redirect, 0);
/* v17: zero-copy full width. With redirect on, Canon's full 14-bit frames
 * land in our buffers; full-width rows are contiguous there, so the writer
 * can send rows y0..y1 straight to the card: no CPU copy/pack at all.
 * Width is Canon's 2096 (88 left columns are optical black, marked in RAWI
 * active_area), 14-bit; height comes from the Resolution preset. */
CONFIG_INT("m50.raw.zc", rv_zc, 0);
static int rp_rec_zc;                   /* engine copy of rv_zc for this run */
/* v22: hardware 10/12-bit packing with zero-copy (see rp_hw_enable) */
CONFIG_INT("m50.raw.hw", rv_hw, 0);
static int rp_rec_hw;                   /* engine copy for this run */
#define RP_ZC_HDR 512                   /* VIDF header block, data starts at +512 */

static int rp_frame_bytes(int res, int bits_idx)
{
    struct rp_geom g = { .w = 2096, .h = 1164, .x1 = 88, .y1 = 34 };
    int cw, ch;
    rp_res_dims(&g, res, &cw, &ch);
    if (rv_zc && rp_redirect)
    {
        int zb = (rv_hw && rp_bits_tab[bits_idx] != 14) ? rp_bits_tab[bits_idx] : 14;   /* v22 */
        return RP_ZC_HDR + ((g.w * zb / 8 * ch + RP_ALIGN - 1) & ~(RP_ALIGN - 1));
    }
    int bits = res == 0 ? 14 : rp_bits_tab[bits_idx];
    if (bits != 14) cw &= ~7;
    return (32 + cw * bits / 8 * ch + RP_ALIGN - 1) & ~(RP_ALIGN - 1);
}

/* auto pacing: smallest "every Nth frame" whose data rate the card can take
 * (90% of the last measured sustained speed) */
static int rv_auto_div(void)
{
    int fb = rp_frame_bytes(rv_res, rv_bits);
    int64_t card100 = (int64_t)rp_rec_kbs * 1024 * 90 / fb;    /* fps x100 at 90% */
    int lv100 = rp_lv_fps1000 / 10;
    for (int n = 1; n <= 4; n++)
        if (lv100 / n <= card100) return n - 1;
    return 3;
}

static void rp_rec_test(void);

static void rv_record(void)
{
    if (rp_busy || rp_rec_active) return;
    /* pick a free clip name: DCIM dir like mlv_lite, M50_nnnn.MLV */
    const char *dir = get_dcim_dir();         /* "B:/DCIM/100CANON", no trailing slash */
    if (!dir || strstr(dir, "/000")) dir = "ML/LOGS";   /* folder number not known yet */
    uint32_t sz;
    for (int tries = 0; tries < 10000; tries++)
    {
        rp_clip_num = (rp_clip_num + 1) % 10000;
        snprintf(rp_rec_path, sizeof(rp_rec_path), "%s/M50_%04d.MLV", dir, rp_clip_num);
        if (FIO_GetFileSize(rp_rec_path, &sz) != 0) break;     /* does not exist */
    }
    /* settings for the engine */
    int s_res = rp_rec_res, s_bits = rp_rec_bits, s_div = rp_rec_div, s_frames = rp_rec_frames,
        s_card = rp_rec_to_card, s_cached = rp_rec_cached, s_budget = rp_rec_budget, s_ovf = rp_rec_ovf_stop;
    rp_rec_res = rv_res; rp_rec_bits = rv_bits;
    rp_rec_div = rv_pace >= 4 ? rv_auto_div() : rv_pace;
    rp_rec_frames = 5;          /* until stopped */
    rp_rec_to_card = 1; rp_rec_cached = 1; rp_rec_budget = 0; rp_rec_ovf_stop = rv_ovf_stop;
    rp_rec_is_clip = 1;
    rp_rec_zc = rv_zc && rp_redirect;
    rp_rec_hw = rv_hw && rp_rec_zc;
    rp_rec_test();
    rp_rec_zc = 0;
    rp_rec_hw = 0;
    rp_rec_is_clip = 0;
    snprintf(rp_rec_path, sizeof(rp_rec_path), RP_REC_TESTFILE);
    rp_rec_res = s_res; rp_rec_bits = s_bits; rp_rec_div = s_div; rp_rec_frames = s_frames;
    rp_rec_to_card = s_card; rp_rec_cached = s_cached; rp_rec_budget = s_budget; rp_rec_ovf_stop = s_ovf;
}

static void rv_record_task(void *unused) { rv_record(); }

/* called from m50_rec_key (GUI task): SET in LiveView, ML menu closed */
static int rv_try_start_from_key(int p)
{
    if (!rv_enabled || !rv_setkey || p != BGMT_PRESS_SET) return 1;
    if (!lv || gui_menu_shown()) return 1;
    if (rp_busy || rp_rec_active) return 0;     /* starting up / finishing: don't let Canon have it */
    task_create("rv_rec", 0x1a, 0x8000, rv_record_task, 0);     /* v15: 16 -> 32 KB, same as run_test */
    return 0;
}

static MENU_UPDATE_FUNC(rv_est_update)
{
    int div = rv_pace >= 4 ? rv_auto_div() : rv_pace;
    int fb = rp_frame_bytes(rv_res, rv_bits);
    int lv100 = rp_lv_fps1000 / 10 / (div + 1);
    int card100 = (int)((int64_t)rp_rec_kbs * 1024 * 100 / fb);
    int e = MIN(lv100, card100);
    MENU_SET_RINFO("~%d.%d fps", e / 100, (e % 100) / 10);
}

/* ---------------- v14: raw buffer redirect (experimental, opt-in) ----------------
 * ROM (fw 1.1.0, static): per-frame LV raw setup 0xE080D36C(r5) does
 *   if (S.running && S.enabled && MEM(r5+0x8C)) { S+0x58 = MEM(r5+0x8C);
 *   edmac ch3 set_size / set_addr(S+0x58) / start }      (S = 0x12748)
 * reached by tail calls from 0xE075B37C(r0), called with r0 = 0xA3670+0xC
 * (0xE00DD2C6) or 0xA3850 (0xE07F3EC8). So Canon's raw destination probably
 * comes from MEM(0xA3708) or MEM(0xA38DC) - NOT confirmed on the camera.
 * Canon's buffer pointer itself comes from an allocation stored at 0xD1C8
 * (0xE00864D4).
 * Method (no MMIO): find RAM words equal to Canon's buffer, write our buffer
 * into a candidate and accept it only if Canon's own S+0x58 follows within
 * 300 ms; otherwise restore and try the next. Then flip between two of our
 * full-size buffers: once Canon has moved to buffer X, buffer Y holds a
 * complete frame nobody writes -> copy from Y without tearing. */
extern uint32_t _bss_end[];
#define RP_RD_MAXC 24
static uint32_t rp_rd_cand[RP_RD_MAXC];
static int rp_rd_ncand;
static uint32_t rp_rd_addr, rp_rd_orig;     /* confirmed pointer location + Canon's value */
#define RP_RD_NBUF 3                        /* v15: triple buffer (probe14: 2 buffers lost every other frame) */
#define RP_ZC_NBUF 5                        /* v17 zero-copy: 5 full frames (~21 MB, same total as before) */
#define RP_RD_MAXBUF 6
static int rp_rd_n = RP_RD_NBUF;            /* buffers in use this run */
static void *rp_rd_mem[RP_RD_MAXBUF];       /* fio_malloc'ed (to free) */
static uint32_t rp_rd_buf[RP_RD_MAXBUF];             /* 64-byte aligned, uncacheable alias */
static int rp_rd_active;

/* read-only scan of low RAM for words holding Canon's raw buffer address */
static int rp_rd_scan(FILE *f, uint32_t buf)
{
    uint32_t alt = buf ^ 0x40000000;
    uint32_t ml0 = RESTARTSTART, ml1 = ((uint32_t)_bss_end + 3) & ~3u;
    uint32_t stk = (uint32_t)&alt;
    rp_rd_ncand = 0;
    int t0 = get_ms_clock();
    for (uint32_t a = 0x4000; a < 0x400000; a += 4)
    {
        if (a >= ml0 && a < ml1) { a = ml1 - 4; continue; }
        if (a + 0x4000 > stk && a < stk + 0x4000) continue;
        uint32_t v = MEM(a);
        if (v == buf || v == alt)
        {
            if (f) my_fprintf(f, "redirect scan: MEM(%08X) = %08X%s\n", a, v,
                              a == 0x127A0 ? " (S+0x58, Canon's copy)" :
                              a == RP_RAW_PTR_ADDR ? " (0xD1C8 alloc)" :
                              a == 0xA3708 ? " (0xA367C+0x8C, ROM candidate)" :
                              a == 0xA38DC ? " (0xA3850+0x8C, ROM candidate)" : "");
            if (rp_rd_ncand < RP_RD_MAXC) rp_rd_cand[rp_rd_ncand++] = a;
        }
    }
    if (f) my_fprintf(f, "redirect scan: %d hits in %d ms (0x4000-0x400000, ML image + own stack skipped)\n",
                      rp_rd_ncand, get_ms_clock() - t0);
    return rp_rd_ncand;
}

static int rp_rd_wait_dest(uint32_t want, int ms)
{
    int t0 = get_ms_clock();
    while (get_ms_clock() - t0 < ms)
    {
        if (RP_CS(0x58) == want) return 1;
        msleep(1);
    }
    return RP_CS(0x58) == want;
}

static void rp_rd_free(void)
{
    for (int i = 0; i < RP_RD_MAXBUF; i++) { if (rp_rd_mem[i]) fio_free(rp_rd_mem[i]); rp_rd_mem[i] = 0; rp_rd_buf[i] = 0; }
}

static uint32_t rp_rd_val(int i)
{
    /* same alias style as Canon's own value */
    return (rp_rd_orig & 0x40000000) ? rp_rd_buf[i] : (uint32_t)CACHEABLE(rp_rd_buf[i]);
}

/* try candidates in priority order; returns 1 with rp_rd_addr set if confirmed */
static int rp_rd_start(FILE *f, struct rp_geom *g)
{
    rp_rd_active = 0; rp_rd_addr = 0;
    uint32_t bytes = g->pitch * g->h + 4096;
    /* v20: Canon's 4K movie mode may hand us a much larger raw frame; 3-5
     * full copies of it could exhaust memory (87 MB crashed before). Log the
     * geometry and refuse instead of trying. */
    if (bytes * rp_rd_n > 28u * 1024 * 1024)
    {
        rp_trail("redirect: frame %dx%d pitch %d = %d KB x %d buffers too big, skipped", g->w, g->h, g->pitch, bytes / 1024, rp_rd_n);
        if (f) my_fprintf(f, "redirect: skipped, frame %dx%d (%d KB) x %d buffers > 28 MB\n", g->w, g->h, bytes / 1024, rp_rd_n);
        return 0;
    }
    for (int i = 0; i < rp_rd_n; i++)
    {
        rp_rd_mem[i] = fio_malloc(bytes + 64 + RP_ZC_HDR);
        if (!rp_rd_mem[i]) { rp_trail("redirect: alloc %d failed", i); rp_rd_free(); return 0; }
        /* v18: 512 B spare in front, so zero-copy can put the VIDF header
         * right before the first row and write header+rows in one go */
        rp_rd_buf[i] = (uint32_t)UNCACHEABLE((((uint32_t)rp_rd_mem[i] + 63) & ~63u) + RP_ZC_HDR);
    }
    /* drop any stale dirty cache lines once, before Canon's DMA writes here;
     * afterwards we only read these buffers, so per-frame clean+inv is safe */
    for (int i = 0; i < rp_rd_n; i++) rp_dcache_clean_inv((uint32_t)CACHEABLE(rp_rd_buf[i]), bytes);
    rp_trail("redirect: %d bufs %08X %08X %08X .. %08X (%d B each)", rp_rd_n, rp_rd_buf[0], rp_rd_buf[1], rp_rd_buf[2], rp_rd_buf[rp_rd_n - 1], bytes);
    if (f) my_fprintf(f, "redirect: %d buffers %08X %08X %08X .. %08X, %d B each\n", rp_rd_n, rp_rd_buf[0], rp_rd_buf[1], rp_rd_buf[2], rp_rd_buf[rp_rd_n - 1], bytes);
    if (!rp_rd_scan(f, g->buf)) { rp_rd_free(); return 0; }

    /* v15: probe14 confirmed 0xD1C8 (Canon followed in ~33 ms); 0xA3708,
     * 0x127A4, 0xA365C, 0x209B60, 0x2CDB00 had no effect. Try 0xD1C8 first,
     * the rest only if it fails. Never S+0x58. */
    uint32_t order[RP_RD_MAXC]; int n = 0;
    for (int j = 0; j < rp_rd_ncand; j++) if (rp_rd_cand[j] == RP_RAW_PTR_ADDR) order[n++] = RP_RAW_PTR_ADDR;
    static const uint32_t pri[] = { 0xA3708, 0xA38DC };
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < rp_rd_ncand; j++) if (rp_rd_cand[j] == pri[k]) order[n++] = pri[k];
    for (int j = 0; j < rp_rd_ncand; j++)
    {
        uint32_t a = rp_rd_cand[j];
        if (a == 0xA3708 || a == 0xA38DC || a == 0x127A0 || a == RP_RAW_PTR_ADDR) continue;
        order[n++] = a;
    }
    if (n > 6) n = 6;   /* bounded number of write trials */

    for (int k = 0; k < n; k++)
    {
        uint32_t a = order[k];
        uint32_t orig = MEM(a);
        if (orig != g->buf && orig != (g->buf ^ 0x40000000)) continue;
        rp_rd_orig = orig;
        uint32_t newv = rp_rd_val(0);
        rp_trail("redirect: try %08X (%08X -> %08X)", a, orig, newv);
        MEM(a) = newv;
        if (rp_rd_wait_dest(newv, 300))
        {
            rp_rd_addr = a; rp_rd_active = 1;
            rp_trail("redirect: CONFIRMED at %08X, Canon dest now %08X", a, RP_CS(0x58));
            if (f) my_fprintf(f, "redirect: CONFIRMED - pointer at %08X; Canon dest S+0x58 = %08X\n", a, RP_CS(0x58));
            return 1;
        }
        MEM(a) = orig;
        rp_trail("redirect: %08X no effect (dest %08X), restored", a, RP_CS(0x58));
        if (f) my_fprintf(f, "redirect: %08X no effect in 300 ms (dest stayed %08X), restored\n", a, RP_CS(0x58));
    }
    rp_rd_free();
    return 0;
}

/* point Canon at buffer i and wait until it uses it */
static int rp_rd_switch(int i)
{
    MEM(rp_rd_addr) = rp_rd_val(i);
    return rp_rd_wait_dest(rp_rd_val(i), 250);
}

/* restore Canon's pointer; our buffers are freed only once Canon is back on its own */
static void rp_rd_stop(FILE *f)
{
    if (!rp_rd_active) { rp_rd_free(); return; }
    MEM(rp_rd_addr) = rp_rd_orig;
    int ok = rp_rd_wait_dest(rp_rd_orig, 500);
    rp_trail("redirect: restored %08X = %08X, Canon dest %08X (%s)", rp_rd_addr, rp_rd_orig, RP_CS(0x58), ok ? "ok" : "NOT back");
    if (f) my_fprintf(f, "redirect: restored, Canon dest %08X %s\n", RP_CS(0x58),
                      ok ? "(back on its own buffer)" : "(NOT back - buffers kept, not freed)");
    rp_rd_active = 0;
    if (ok && rp_rec_zc_run && !rp_rec_wr_done)
    {
        /* v17: writer still reading these buffers: leak them */
        rp_trail("redirect: zero-copy writer not done, buffers kept");
        ok = 0;
    }
    if (ok) rp_rd_free();
    else { for (int i = 0; i < RP_RD_MAXBUF; i++) rp_rd_mem[i] = 0; }   /* leak rather than free memory DMA may still hit (v17: all of them, v15 missed [2]) */
}

/* v15: probe14 showed a tskmon "stack warning" (free < 256 B in some task,
 * name not captured). Log every task tskmon has measured with < 1 KB free,
 * plus our own task's peak use (DryOS fills stacks with 0x19980218). */
static uint32_t rp_stack_free_self(void)
{
    uint32_t *p = (uint32_t *)current_task->stackStartAddr, n = 0;
    while (n < current_task->stackSize && p[n / 4] == 0x19980218) n += 4;
    return n;
}

static void rp_log_stacks(const char *when)
{
    rp_trail("stacks %s: this task %s free %d of %d", when, current_task->name,
             rp_stack_free_self(), current_task->stackSize);
    for (int id = 0; id < TSKMON_MAX_TASKS; id++)
    {
        uint32_t used = 0, fr = 0;
        tskmon_stack_get_max(id, &used, &fr);
        if (used && fr < 1024)
            rp_trail("stacks %s: [%d] %s free %d used %d", when, id, get_task_name_from_id(id), fr, used);
    }
}

/* menu action: read-only scan, writes nothing to Canon RAM */
static void rp_rd_find(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    if (!rp_need_lv()) { NotifyBox(3000, "Enter LiveView first"); rp_busy = 0; return; }
    FILE *f = rp_open_log();
    int was = rp_enable_lv_raw; rp_enable_lv_raw = 1; rp_lv_raw_start(f); rp_enable_lv_raw = was;
    struct rp_geom g; rp_get_geom(&g);
    if (f) my_fprintf(f, "redirect find (read-only): Canon dest %08X %dx%d valid %d, MEM(A3708)=%08X MEM(A38DC)=%08X MEM(D1C8)=%08X\n",
                      g.buf, g.w, g.h, g.valid, MEM(0xA3708), MEM(0xA38DC), MEM(RP_RAW_PTR_ADDR));
    int n = g.valid ? rp_rd_scan(f, g.buf) : 0;
    rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    NotifyBox(4000, "Raw pointer scan: %d hits (RAWPRB.LOG)", n);
    rp_busy = 0;
}

/* v18: a redirect buffer that is not Canon's current one, not excluded and
 * not waiting for the writer; -1 if none */
static int rp_zc_pick_free(int cur, int excl)
{
    for (int d = 1; d <= rp_rd_n; d++)
    {
        int b = (cur + d) % rp_rd_n;
        if (b == cur || b == excl) continue;
        int busy = 0;
        for (int t = rp_rec_tail; t != rp_rec_head; t++)
            if (rp_zc_q[t % rp_rec_nslots] == b) { busy = 1; break; }
        if (!busy) return b;
    }
    return -1;
}


/* ==================================================================================
 * v22: hardware 10/12-bit packing for zero-copy (OFF by default)
 *
 * Method and addresses are Bilal Fakhouri's (M50_rawvideo, commits a76353071 and
 * ce6429b86, forum topic 27436): Canon's raw EDMAC channel 3 packs the sensor
 * data itself, and its mode lives in a word of Canon's raw state (0x127B4:
 * 2 = 14 bit, 1 = 12 bit, 0 = 10 bit). Writing the word alone gives repeated
 * frames, because Canon still programs the channel with the 14-bit row size,
 * so edmac_set_size (E054A9BA) is hooked and the row size (xb) is rescaled.
 * What is different here:
 *   - used together with the redirect + zero-copy writer: the card gets Canon's
 *     already packed rows, no CPU time at all, 10-bit frames are 71% of 14-bit;
 *   - the hook only touches channel 3, only while we record, and calls our
 *     function through a literal (his raw.c version had a missing return value
 *     in the installer and compared the register ADDRESS with the mode value);
 *   - before anything is recorded the packed optical-black area is decoded and
 *     compared with the 14-bit black level measured just before; on a mismatch
 *     everything is undone and the clip is recorded as normal 14-bit zero-copy.
 * ================================================================================== */
#define RP_PACK_FIELD       0x127B4
#define RP_EDMAC_SETSIZE    0xE054A9BA
#define RP_EDMAC_RAWCH      3
static volatile int rp_hw_bits = 14;        /* read by the hook, 14 = pass through */
static int rp_hw_on, rp_hw_orig;
static struct patch rp_hw_patch;
static uint8_t rp_hw_code[8];
_Static_assert(__builtin_offsetof(struct edmac_info, xb) == 0x24, "edmac_info.xb must be at +0x24 (ROM reads it there)");

void rp_hw_adjust(uint32_t channel, struct edmac_info *e)
{
    int b = rp_hw_bits;
    if (b == 14 || channel != RP_EDMAC_RAWCH || !e->xb || !e->yb) return;
    uint32_t w = e->xb * 8 / 14;            /* Canon passes the 14-bit row size in bytes */
    e->xb = w * b / 8;
}

/* entry from the patched start of edmac_set_size(r0 = channel, r1 = struct edmac_info *):
 * runs the adjuster with all registers saved, then the two original instructions
 * that were overwritten and jumps back (E054A9C2 | thumb) */
void __attribute__((noinline, naked, aligned(4))) rp_hw_setsize_hook(void)
{
    asm volatile(
        "push {r0-r11, lr}\n"
        "sub  sp, #4\n"
        "ldr  r3, =rp_hw_adjust\n"
        "blx  r3\n"
        "add  sp, #4\n"
        "pop  {r0-r11, lr}\n"
        "push {r4,r5,r6,r7,r8,r9,r10,r11,lr}\n"
        "mov  r5, r0\n"
        "movw r0, #0x7BA0\n"
        "movt r0, #0xE0DD\n"
        "movw r3, #0xA9C3\n"
        "movt r3, #0xE054\n"
        "bx   r3\n"
        ".ltorg\n");
}

static int rp_hw_install(void)
{
    struct function_hook_patch fp = {
        .patch_addr = RP_EDMAC_SETSIZE,
        .orig_content = { 0x2d, 0xE9, 0xF0, 0x4F, 0x05, 0x46, 0x83, 0x48 },
        .target_function_addr = (uint32_t)rp_hw_setsize_hook,
        .description = "M50 raw EDMAC row size",
    };
    memset(&rp_hw_patch, 0, sizeof(rp_hw_patch));
    if (convert_f_patch_to_patch(&fp, &rp_hw_patch, rp_hw_code)) return -1;
    return apply_patches(&rp_hw_patch, 1) == E_PATCH_OK ? 0 : -2;
}

/* pixel x of a packed row: MSB-first bit stream in little-endian 16-bit words
 * (the same packing rp_pack_row writes and mlv_lite files use) */
static uint32_t rp_px_packed(const uint16_t *row, int x, int bits)
{
    int bp = x * bits;
    const uint16_t *p = row + bp / 16;
    uint32_t v = ((uint32_t)p[0] << 16) | p[1];
    return (v >> (32 - (bp % 16) - bits)) & ((1u << bits) - 1);
}

/* Switch Canon to `bits` and verify against the 14-bit black level measured
 * before. Returns 0 if the packed frames decode to the expected black, else
 * undoes everything and returns non-zero. */
static void rp_hw_disable(void);
static int rp_hw_enable(FILE *f, int bits, int black14, int pitch14)
{
    int orig = MEM(UNCACHEABLE(RP_PACK_FIELD));
    rp_trail("hw pack: field %X = %d (expect 2 = 14 bit)", RP_PACK_FIELD, orig);
    if (orig != 2) return -3;                   /* not what we mapped: touch nothing */
    int r = rp_hw_install();
    if (r) { rp_trail("hw pack: hook install failed (%d)", r); return r; }
    rp_hw_orig = orig;
    rp_hw_on = 1;
    rp_hw_bits = bits;
    MEM(RP_PACK_FIELD) = bits == 12 ? 1 : 0;
    /* let a few frames through the new setting, then look at the black rows */
    uint32_t c0 = rp_ctr(); int t0 = get_ms_clock();
    while (rp_ctr() - c0 < 6 && get_ms_clock() - t0 < 1500) msleep(5);
    uint32_t frames = rp_ctr() - c0;
    uint32_t buf = RP_CS(0x58);
    int pitch = 2096 * bits / 8;
    int exp = black14 >> (14 - bits);
    int n = 0, sum = 0;
    for (int y = 8; y < 32; y += 2)
        for (int x = 8; x < 80; x += 4)
        {
            sum += rp_px_packed((const uint16_t *)UNCACHEABLE(buf + y * pitch), x, bits);
            n++;
        }
    int mean = n ? sum / n : -1, dev = 0;
    for (int y = 8; y < 32; y += 2)
        for (int x = 8; x < 80; x += 4)
        {
            int d = (int)rp_px_packed((const uint16_t *)UNCACHEABLE(buf + y * pitch), x, bits) - mean;
            dev += d < 0 ? -d : d;
        }
    dev = n ? dev / n : -1;
    int tol = MAX(4, exp / 16), dtol = MAX(8, exp / 8);
    int ok = frames >= 3 && mean >= 0 && ABS(mean - exp) <= tol && dev <= dtol;
    rp_trail("hw pack: %d bit, %d frames passed, OB mean %d (expect %d +-%d), dev %d (max %d), dest %08X, pitch14 %d -> %s",
             bits, (int)frames, mean, exp, tol, dev, dtol, buf, pitch14, ok ? "OK" : "MISMATCH");
    if (f) my_fprintf(f, "hw pack: %d bit, frames %d, OB mean %d expect %d+-%d, dev %d, %s\n", bits, (int)frames, mean, exp, tol, dev,
                      ok ? "OK" : "MISMATCH");
    if (!ok)
    {
        const uint16_t *w = (const uint16_t *)UNCACHEABLE(buf + 8 * pitch);
        rp_trail("hw pack: first words row 8: %04X %04X %04X %04X %04X %04X %04X %04X", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        rp_hw_disable();
        return -4;
    }
    return 0;
}

static void rp_hw_disable(void)
{
    if (!rp_hw_on) return;
    rp_hw_bits = 14;                            /* hook becomes a pass-through first */
    MEM(RP_PACK_FIELD) = rp_hw_orig;
    msleep(250);                                /* a few frames at 14 bit before the hook goes */
    int r = unpatch_memory(RP_EDMAC_SETSIZE);
    rp_trail("hw pack: back to 14 bit, field %d, unpatch %X", MEM(UNCACHEABLE(RP_PACK_FIELD)), r);
    rp_hw_on = 0;
}

static void rp_rec_test(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    if (!rp_need_lv())
    {
        NotifyBox(3000, "REC test: enter LiveView first");
        rp_busy = 0;
        return;
    }
    if (!rp_rec_is_clip) snprintf(rp_rec_path, sizeof(rp_rec_path), RP_REC_TESTFILE);
    rp_trail("=== %s start: res %d bits %d skip %d budget %d ovf-stop %d frames %d copy %s card %d",
             rp_rec_is_clip ? rp_rec_path : "REC test", rp_rec_res, rp_bits_tab[rp_rec_bits], rp_rec_div + 1, rp_rec_budget_tab[rp_rec_budget], rp_rec_ovf_stop,
             rp_rec_frames_tab[rp_rec_frames], rp_rec_cached ? "cached" : "uncached", rp_rec_to_card);
    FILE *f = rp_open_log();
    int nslots = 0;
    rp_rec_file = 0;
    rp_rec_hdr_valid = 0;
    rp_rec_active = 0;
    rp_rec_stop = 1;
    rp_rec_wr_done = 1;     /* no writer yet */

    int was = rp_enable_lv_raw;
    rp_enable_lv_raw = 1;
    rp_lv_raw_start(f);
    rp_enable_lv_raw = was;

    struct rp_geom g;
    rp_get_geom(&g);
    rp_trail("raw on, geom %dx%d buf %08X valid %d", g.w, g.h, g.buf, g.valid);
    if (!g.valid)
    {
        NotifyBox(5000, "REC test: raw geometry invalid");
        goto out;
    }

    /* crop: offsets keep the RGGB phase (x multiple of 8, y even) */
    int aw = (g.w - g.x1) & ~7, ah = (g.h - g.y1) & ~1;
    int cx = 0, cy = 0, cw = g.w, ch = g.h;
    if (rp_res_dims(&g, rp_rec_res, &cw, &ch))
    {
        cx = g.x1 + (((aw - cw) / 2) & ~7);
        cy = g.y1 + (((ah - ch) / 2) & ~1);
    }
    int bits = rp_bits_tab[rp_rec_bits];
    if (rp_rec_res == 0) bits = 14;             /* full buffer: width may not be a multiple of 8 */
    if (bits != 14) cw &= ~7;
    int cpitch = cw * bits / 8;
    int skip = rp_rec_div + 1;
    /* v17 zero-copy: whole rows of Canon's buffer, 14-bit, first row a
     * multiple of 8 (8 x 3668 B = 32 B aligned for the card DMA) */
    int zc = rp_rec_zc && rp_redirect && rp_rec_to_card && g.pitch == g.w * 14 / 8;
    rp_rec_zc_run = 0;
    if (rp_rec_zc && !zc) rp_trail("zero-copy requested but not possible (redirect %d, card %d, pitch %d)", rp_redirect, rp_rec_to_card, g.pitch);
    if (zc)
    {
        cx = 0; cw = g.w; bits = 14; cpitch = g.pitch;
        cy &= ~7;
        if (cy + ch > g.h) ch = g.h - cy;
        /* v18: pacing honoured (frames not kept go into a free buffer that is reused) */
    }

    /* v22: hardware packing (zero-copy only). The black level is measured
     * while Canon still writes 14 bit; header and the check need it. */
    int black14 = rp_black(g.buf, g.pitch, g.x1, g.y1, g.h);
    int hw = 0;
    if (zc && rp_rec_hw && rp_bits_tab[rp_rec_bits] != 14)
    {
        int hb = rp_bits_tab[rp_rec_bits];
        if (rp_hw_enable(f, hb, black14, g.pitch) == 0) { hw = 1; bits = hb; cpitch = g.w * hb / 8; }
        else rp_trail("hw pack: not used, zero-copy stays 14 bit");
    }

    /* measure the real LV frame rate (v9 MLV: 23.98 fps in movie mode;
     * D128 guesses of 20/25 were wrong) */
    {
        uint32_t c0 = rp_ctr(); int t0 = get_ms_clock();
        while (rp_ctr() == c0 && get_ms_clock() - t0 < 300) msleep(1);
        uint32_t c1 = rp_ctr(); uint64_t u1 = get_us_clock();
        while (rp_ctr() - c1 < 6 && get_ms_clock() - t0 < 1000) msleep(1);
        uint32_t c2 = rp_ctr(); uint64_t u2 = get_us_clock();
        if (c2 - c1 >= 3 && u2 > u1)
            rp_lv_fps1000 = (int)((uint64_t)(c2 - c1) * 1000000000ull / (u2 - u1));
        rp_trail("LV rate: %d ticks in %d us = %d mfps", c2 - c1, (int)(u2 - u1), rp_lv_fps1000);
    }
    /* v22: sensor frame-timer registers (addresses from Bilal Fakhouri's M50 fps
     * commit), READ ONLY: per movie mode values for later crop/fps work */
    rp_trail("FPS timers: A %d (A+4 %d) B %d, LV %d mfps", get_fps_register_a(), get_fps_register_a_default(),
             get_fps_register_b(), rp_lv_fps1000);
    int fbytes = cpitch * ch;
    int nframes = rp_rec_frames_tab[rp_rec_frames];
    int until_half = (nframes == 0);
    if (until_half) nframes = 0x7FFFFFFF;

    /* v9: VIDF block padded to a 512 B multiple (pad bytes after the image,
     * inside blockSize, as mlv_lite does) so every card write is sector
     * aligned; v8 wrote 1612832 B blocks after a 232 B header -> every write
     * straddled sectors and the card ran at 4.9 MB/s instead of 13.5 MB/s */
    rp_rec_slot_bytes = (sizeof(mlv_vidf_hdr_t) + fbytes + RP_ALIGN - 1) & ~(RP_ALIGN - 1);
    int zc_dlen = (fbytes + RP_ALIGN - 1) & ~(RP_ALIGN - 1);
    if (zc) rp_rec_slot_bytes = RP_ZC_HDR;      /* slots only hold the VIDF header */
    /* v14: with redirect on, 2 full frames (~8.5 MB) are added; shrink the
     * ring by 4 MB so the total stays near 21 MB (16 MB proven, 87 MB crashed) */
    /* v15: 3 full frames (~12.8 MB) with redirect -> ring 8 MB, total ~21 MB */
    int budget = RP_REC_BUDGET - (rp_redirect ? 8 * 1024 * 1024 : 0);
    int want = COERCE(budget / rp_rec_slot_bytes, 2, RP_REC_SLOTS);
    if (zc) want = RP_ZC_NBUF;                  /* one header slot per redirect buffer */
    rp_trail("crop %dx%d at %d,%d, %d bit, skip %d, %d B/frame, budget %d MB, alloc %d x %d B",
             cw, ch, cx, cy, bits, skip, fbytes, rp_rec_budget_tab[rp_rec_budget], want, rp_rec_slot_bytes);
    rp_ring_block = 0;
    rp_rec_batches = 0;
    if (!zc && rp_wsize > 0)
    {
        rp_ring_block = fio_malloc(want * rp_rec_slot_bytes);
        rp_trail("contiguous ring %d x %d B -> %08X", want, rp_rec_slot_bytes, rp_ring_block);
    }
    for (nslots = 0; nslots < want; nslots++)
    {
        rp_rec_slot[nslots] = rp_ring_block ? rp_ring_block + nslots * rp_rec_slot_bytes : fio_malloc(rp_rec_slot_bytes);
        rp_trail("slot %d -> %08X", nslots, rp_rec_slot[nslots]);
        if (!rp_rec_slot[nslots]) break;
        if (zc) memset(rp_rec_slot[nslots], 0, RP_ZC_HDR);
        else
        memset(rp_rec_slot[nslots] + sizeof(mlv_vidf_hdr_t) + fbytes, 0,
               rp_rec_slot_bytes - sizeof(mlv_vidf_hdr_t) - fbytes);
    }
    rp_rec_nslots = nslots;
    int est_bytes = zc ? RP_ZC_HDR + zc_dlen : rp_rec_slot_bytes;
    my_fprintf(f, "rec: crop %dx%d at (%d,%d) of %dx%d, %d bit, keep 1/%d, %d B/frame, %d slots, %d frames, %s, est %d.%02d fps\n",
               cw, ch, cx, cy, g.w, g.h, bits, skip, fbytes, nslots, nframes,
               zc ? (hw ? "ZERO-COPY + HARDWARE PACK (Canon packs the rows)" : "ZERO-COPY (rows written from redirect buffers)") : rp_rec_cached ? "cached copy" : "uncached copy",
               rp_est_fps100(est_bytes) / 100, rp_est_fps100(est_bytes) % 100);
    if (nslots < 2)
    {
        NotifyBox(5000, "REC test: not enough memory (%d slots)", nslots);
        goto out;
    }

    if (rp_rec_to_card)
    {
        rp_trail("create %s", RP_REC_FILE);
        rp_rec_file = FIO_CreateFile(RP_REC_FILE);
        if (!rp_rec_file && rp_rec_is_clip)
        {
            /* fallback: ML/LOGS is proven writable on this camera */
            rp_trail("create failed, falling back to ML/LOGS");
            snprintf(rp_rec_path, sizeof(rp_rec_path), "ML/LOGS/M50_%04d.MLV", rp_clip_num);
            rp_rec_file = FIO_CreateFile(RP_REC_FILE);
        }
        if (!rp_rec_file)
        {
            rp_trail("create failed");
            NotifyBox(5000, "REC: cannot create %s", RP_REC_FILE);
            goto out;
        }
    }

    /* frame period: 0xD128 looked like ms per frame (30/40/50) - unverified */
    int period = MEM(UNCACHEABLE(0xD128));
    int fps1000 = rp_lv_fps1000 / skip;

    /* MLV headers, use the first slot as scratch (it is fio_malloc'ed) */
    {
        mlv_file_hdr_t *fh = rp_rec_slot[0];
        memset(fh, 0, sizeof(*fh));
        memcpy(fh->fileMagic, "MLVI", 4);
        fh->blockSize = sizeof(*fh);
        memcpy(fh->versionString, MLV_VERSION_STRING, sizeof(MLV_VERSION_STRING));
        fh->fileGuid = ((uint64_t)get_us_clock() << 16) ^ rp_ctr();
        fh->fileCount = 1;
        fh->videoClass = MLV_VIDEO_CLASS_RAW;
        fh->videoFrameCount = until_half ? 0 : nframes;  /* planned; true count is in the log */
        fh->sourceFpsNom = fps1000;
        fh->sourceFpsDenom = 1000;

        mlv_rawi_hdr_t *ri = (void *)fh + sizeof(*fh);
        memset(ri, 0, sizeof(*ri));
        memcpy(ri->blockType, "RAWI", 4);
        ri->blockSize = sizeof(*ri);
        ri->xRes = cw;
        ri->yRes = ch;
        ri->raw_info = raw_info;            /* M50 colour matrix etc. from raw.c */
        ri->raw_info.buffer = 0;
        ri->raw_info.width = cw;
        ri->raw_info.height = ch;
        ri->raw_info.pitch = cpitch;
        ri->raw_info.frame_size = fbytes;
        ri->raw_info.bits_per_pixel = bits;
        ri->raw_info.black_level = black14 >> (14 - bits);
        ri->raw_info.white_level = RP_WHITE_LEVEL >> (14 - bits);
        ri->raw_info.cfa_pattern = 0x02010100;
        ri->raw_info.exposure_bias[0] = 0;
        ri->raw_info.exposure_bias[1] = 1;
        if (zc)
        {
            ri->raw_info.active_area.y1 = cy < g.y1 ? g.y1 - cy : 0;
            ri->raw_info.active_area.x1 = g.x1;     /* 88 OB columns on the left */
        }
        else if (rp_rec_res == 0)
        {
            ri->raw_info.active_area.y1 = g.y1;
            ri->raw_info.active_area.x1 = g.x1;
        }
        else
        {
            ri->raw_info.active_area.y1 = 0;
            ri->raw_info.active_area.x1 = 0;
        }
        ri->raw_info.active_area.y2 = ch;
        ri->raw_info.active_area.x2 = cw;
        ri->raw_info.jpeg.x = 0;
        ri->raw_info.jpeg.y = 0;
        ri->raw_info.jpeg.width = cw - ri->raw_info.active_area.x1;
        ri->raw_info.jpeg.height = ch - ri->raw_info.active_area.y1;
        memcpy((void *)rp_rec_hdr_buf, fh, sizeof(*fh));
        rp_rec_hdr_valid = 1;
        int hb = sizeof(*fh) + sizeof(*ri);
        /* pad the file header to 512 B with a NULL block (MLV skips it) */
        int pad = (RP_ALIGN - hb % RP_ALIGN) % RP_ALIGN;
        if (pad && pad < (int)sizeof(mlv_hdr_t)) pad += RP_ALIGN;
        if (pad)
        {
            mlv_hdr_t *nb = (void *)fh + hb;
            memset(nb, 0, pad);
            memcpy(nb->blockType, "NULL", 4);
            nb->blockSize = pad;
            hb += pad;
        }
        if (rp_rec_file && FIO_WriteFile(rp_rec_file, fh, hb) != hb)
        {
            NotifyBox(5000, "REC test: header write failed");
            goto out;
        }
        my_fprintf(f, "rec: fps guess %d.%03d (D128=%d), black %d white %d\n",
                   fps1000 / 1000, fps1000 % 1000, period, ri->raw_info.black_level, ri->raw_info.white_level);
    }

    rp_rec_head = rp_rec_tail = 0;
    rp_rec_stop = rp_rec_wr_err = 0;
    /* v6 bug (803a66d60): wr_done was cleared here even in RAM-only mode, where
     * no writer task exists, so the end-of-test wait spun for 60 s and the ring
     * was never freed -> looked like ML died. Only clear it when a writer runs. */
    rp_rec_wr_done = 1;
    rp_rec_written_bytes = rp_rec_write_ms = 0;
    if (rp_rec_file)
    {
        rp_rec_wr_done = 0;
        rp_trail("start writer task");
        task_create("rp_rec_wr", 0x19, 0x4000, rp_rec_writer, 0);   /* v15: 8 -> 16 KB (FIO on exFAT) */
    }
    int est = rp_est_fps100(est_bytes);
    /* stop before the card is full (free space read once, 64 MB margin) */
    uint32_t free_kb = 0xFFFFFFFF;
    if (rp_rec_file)
    {
        int f32 = get_free_space_32k(get_shooting_card());
        if (f32 > 0) free_kb = (uint32_t)f32 * 32;
    }
    int rd_w = 0;       /* buffer Canon writes into while redirected */
    int zc_fail = 0;
    rp_rd_n = zc ? RP_ZC_NBUF : RP_RD_NBUF;
    if (zc && nslots != RP_ZC_NBUF) { zc_fail = 1; rp_trail("zero-copy: only %d header slots", nslots); }
    if (rp_redirect && !zc_fail)
    {
        if (rp_rd_start(f, &g))
        {
            rd_w = 0;                                   /* Canon is on buffer 0 now */
            MEM(rp_rd_addr) = rp_rd_val(1);             /* next frame -> buffer 1 */
        }
        else
        {
            rp_trail("redirect: NOT confirmed, using the normal copy path");
            if (f) my_fprintf(f, "redirect: NOT confirmed - normal copy path\n");
            NotifyBox(2000, "Redirect not confirmed - normal copy");
            if (zc) zc_fail = 1;                /* header-only slots: cannot fall back */
        }
    }
    if (zc && !zc_fail)
    {
        rp_zc_off = cy * cpitch;   /* v22: cpitch = Canon row size (3668 B at 14 bit, less with hw packing) */
        rp_rec_zc_run = 1;
        if (f) my_fprintf(f, "zero-copy: rows %d..%d, %d B data + %d B header per frame, %d buffers\n",
                          cy, cy + ch - 1, zc_dlen, RP_ZC_HDR, rp_rd_n);
    }
    rp_trail("capture loop: %s, %d bit, keep 1/%d, %d slots, ovf %s, est %d.%02d fps, card free %d MB",
             until_half ? "until half-press/SET/M.Fn" : "fixed count", bits, skip, nslots,
             rp_rec_ovf_stop ? "stop" : "drop", est / 100, est % 100,
             free_kb == 0xFFFFFFFF ? -1 : (int)(free_kb / 1024));
    rp_rec_stop_req = 0;
    rp_keylog_n = 0;
    rp_rec_active = 1;

    if (until_half)
        NotifyBox(2000, "REC test: recording until half-shutter");
    else
        NotifyBox(2000, "REC test: recording %d frames (half-shutter stops)", nframes);
    uint32_t file_bytes = 0;
    int captured = 0, missed = 0, ring_full = 0, copy_ms = 0, max_copy = 0, torn = 0, ovf_stop = 0;
    if (!rp_ft) rp_ft = fio_malloc(RP_FT_MAX * sizeof(*rp_ft));
    const char *stop_why = 0;
    int last_note = 0;
    uint32_t last = rp_ctr(), first_ctr = 0, last_k = 0;
    int t_start = get_ms_clock();
    uint64_t us0 = get_us_clock();
    if (zc_fail) { stop_why = "zero-copy: redirect not confirmed"; NotifyBox(4000, "Zero-copy needs redirect - not confirmed"); }
    /* v18 zero-copy loop with pacing. Canon writes buffer zc_cur; the
     * pointer holds zc_ptr (a free buffer != zc_cur). When Canon's dest
     * reaches zc_ptr, zc_cur holds a complete frame: if it is a kept frame
     * (every skip-th), queue its buffer for the writer, otherwise it is free
     * again at once. "Free" = not Canon's current buffer, not the pointer
     * target, not queued. If nothing is free the pointer stays on zc_cur
     * and Canon rewrites it (frames dropped, counted from the counter). */
    int zc_cur = 0, zc_ptr = 1, zc_stalled = 0;
    while (zc && !zc_fail && captured < nframes)
    {
        if (rp_rec_stop_req || get_halfshutter_pressed() || rp_rec_wr_err || !lv || !rp_rd_active) break;
        if (file_bytes / 1024 + 65536 > free_kb) { stop_why = "card full"; break; }
        if (get_ms_clock() - t_start > 600000) break;
        if (file_bytes > 4000u * 1024 * 1024 - 2 * (uint32_t)(RP_ZC_HDR + zc_dlen)) break;
        if (zc_ptr < 0)
        {
            /* stalled: wait for the writer to free a buffer */
            int b = rp_zc_pick_free(zc_cur, -1);
            if (b < 0) { msleep(2); continue; }
            zc_ptr = b;
            MEM(rp_rd_addr) = rp_rd_val(zc_ptr);
        }
        if (!rp_rd_wait_dest(rp_rd_val(zc_ptr), 250)) { stop_why = "redirect lost"; break; }
        uint32_t c = rp_ctr();
        if (first_ctr && c == last) c = last + 1;
        uint64_t u_seen = get_us_clock();
        last = c;
        int done = zc_cur;
        zc_cur = zc_ptr;
        if (!captured && !first_ctr) first_ctr = c;
        int keep = ((c - first_ctr) % skip) == 0;
        if (keep)
        {
            uint32_t k = (c - first_ctr) / skip;
            if (captured) missed += (int)(k - last_k) - 1;
            last_k = k;
            int i = rp_rec_head % rp_rec_nslots;
            mlv_vidf_hdr_t *v = rp_rec_slot[i];
            memset(v, 0, sizeof(*v));
            memcpy(v->blockType, "VIDF", 4);
            v->blockSize = RP_ZC_HDR + zc_dlen;
            v->timestamp = u_seen - us0;
            v->frameNumber = k;
            v->cropPosX = 0;
            v->cropPosY = cy;
            v->panPosX = 0;
            v->panPosY = cy;
            v->frameSpace = RP_ZC_HDR - sizeof(*v);
            rp_zc_q[i] = done;
            if (rp_ft && captured < RP_FT_MAX)
            {
                rp_ft[captured].ctr = c;
                rp_ft[captured].t_us = (uint32_t)(u_seen - us0);
                rp_ft[captured].copy_us = 0;
                rp_ft[captured].ctr_after = rp_ctr();
            }
            file_bytes += RP_ZC_HDR + zc_dlen;
            rp_rec_head++;          /* publish after rp_zc_q[i] is set */
            captured++;
        }
        int b = rp_zc_pick_free(zc_cur, -1);
        if (b >= 0)
        {
            zc_ptr = b;
            MEM(rp_rd_addr) = rp_rd_val(zc_ptr);
            zc_stalled = 0;
        }
        else
        {
            zc_ptr = -1;
            MEM(rp_rd_addr) = rp_rd_val(zc_cur);    /* Canon keeps rewriting zc_cur */
            if (!zc_stalled) ring_full++;
            zc_stalled = 1;
            if (rp_rec_ovf_stop) { ovf_stop = 1; break; }
        }
        if (get_ms_clock() - last_note > 1000)
        {
            last_note = get_ms_clock();
            NotifyBox(1500, "REC %d fr %ds drop %d - half-press/SET stops", captured, (last_note - t_start) / 1000,
                      missed);
        }
    }
    while (!zc && captured < nframes)
    {
        if (rp_rec_stop_req || get_halfshutter_pressed() || rp_rec_wr_err || !lv) break;
        if (rp_rec_file && file_bytes / 1024 + 65536 > free_kb) { stop_why = "card full"; break; }
        if (get_ms_clock() - t_start > 600000) break;   /* 10 min safety */
        if (rp_rec_file && file_bytes > 4000u * 1024 * 1024 - 2 * rp_rec_slot_bytes) break;  /* FAT32 4 GB */
        /* v15 redirect, triple buffer: Canon writes rd_w, the pointer is
         * already set to rd_w+1. When Canon's dest moves to rd_w+1 (a frame
         * start), rd_w holds a complete frame. Point the next frame at the
         * third buffer and copy rd_w at leisure: Canon only gets it back
         * after the next pass, i.e. after this copy has finished. */
        uint32_t c;
        uint32_t rd_done_buf = 0;
        if (rp_rd_active)
        {
            int nx = (rd_w + 1) % rp_rd_n;
            if (!rp_rd_wait_dest(rp_rd_val(nx), 250)) { stop_why = "redirect lost"; break; }
            int done = rd_w;
            rd_w = nx;
            MEM(rp_rd_addr) = rp_rd_val((rd_w + 1) % rp_rd_n);
            rd_done_buf = rp_rd_buf[done];
            c = rp_ctr();
            if (first_ctr && c == last) c = last + 1;   /* counter lag: keep numbers increasing */
        }
        else
        {
            c = rp_ctr();
            if (c == last)
            {
                msleep(1);
                continue;
            }
        }
        uint64_t u_seen = get_us_clock();
        last = c;
        if (!captured && !first_ctr) first_ctr = c;
        /* v10 pacing: only every skip-th LV frame is wanted, so drops are
         * regular (e.g. exactly 12 fps) instead of random */
        uint32_t k = (c - first_ctr) / skip;
        if ((c - first_ctr) % skip) continue;
        if (captured) missed += (int)(k - last_k) - 1;
        last_k = k;
        if (rp_rec_file && rp_rec_head - rp_rec_tail >= nslots)
        {
            ring_full++;
            if (rp_rec_ovf_stop) { ovf_stop = 1; break; }
            continue;
        }
        int i = rp_rec_head % rp_rec_nslots;
        mlv_vidf_hdr_t *v = rp_rec_slot[i];
        memset(v, 0, sizeof(*v));
        memcpy(v->blockType, "VIDF", 4);
        v->blockSize = rp_rec_slot_bytes;
        v->timestamp = u_seen - us0;
        v->frameNumber = (c - first_ctr) / skip;    /* gaps = dropped frames */
        v->cropPosX = cx & ~7;
        v->cropPosY = cy & ~1;
        v->panPosX = cx;
        v->panPosY = cy;
        void *dst = (void *)v + sizeof(*v);
        uint32_t fbuf = rd_done_buf ? rd_done_buf : g.buf;
        uint32_t src = fbuf + cy * g.pitch + cx * 7 / 4;
        int t0 = get_ms_clock();
        uint64_t uc0 = get_us_clock();
        if (rp_rec_cached)
        {
            uint32_t s = (uint32_t)CACHEABLE(src);
            rp_dcache_clean_inv(s, (ch - 1) * g.pitch + cw * 7 / 4);
            /* no yields here: the copy should finish within one LV frame */
            if (bits == 14)
                for (int y = 0; y < ch; y++)
                    memcpy(dst + y * cpitch, (void *)(s + y * g.pitch), cpitch);
            else
                for (int y = 0; y < ch; y++)
                    rp_pack_row(dst + y * cpitch, (void *)(s + y * g.pitch), cw, bits);
        }
        else
        {
            for (int y = 0; y < ch; y++)
            {
                if (bits == 14)
                    memcpy(dst + y * cpitch, UNCACHEABLE(src + y * g.pitch), cpitch);
                else
                    rp_pack_row(dst + y * cpitch, UNCACHEABLE(src + y * g.pitch), cw, bits);
                if ((y & 127) == 127) msleep(1);    /* let Canon tasks run */
            }
        }
        uint64_t uc1 = get_us_clock();
        int dt = get_ms_clock() - t0;
        uint32_t c_after = rp_ctr();
        if (c_after != c && !rp_rd_active) torn++;  /* a new frame started during the copy (redirect: harmless) */
        if (rp_ft && captured < RP_FT_MAX)
        {
            rp_ft[captured].ctr = c;
            rp_ft[captured].t_us = (uint32_t)(u_seen - us0);
            rp_ft[captured].copy_us = (uint32_t)(uc1 - uc0);
            rp_ft[captured].ctr_after = c_after;
        }
        copy_ms += dt;
        max_copy = MAX(max_copy, dt);
        /* the slot is fio_malloc'ed = uncacheable alias, nothing to flush;
         * only flush if we ever get a cacheable slot */
        if (rp_rec_cached && !((uint32_t)dst & 0x40000000)) sync_caches();
        if (rp_rec_file) file_bytes += rp_rec_slot_bytes;
        rp_rec_head++;
        if (!rp_rec_file) rp_rec_tail = rp_rec_head;   /* RAM only: nothing to write */
        captured++;
        /* v11: no card I/O in this loop. v10 wrote a RECTRAIL line every 10
         * frames: each open/append/close took 270-560 ms while the writer
         * held the card, i.e. 6-13 LV frames lost every 10 (RECFRM.CSV),
         * and the frames right after a stall were the torn ones. Progress
         * now lives in rp_ft[] and goes to RECFRM.CSV after the run. */
        /* on-screen progress about once a second (NotifyBox only sets text,
         * its own task draws) */
        if (get_ms_clock() - last_note > 1000)
        {
            last_note = get_ms_clock();
            NotifyBox(1500, "REC %d fr %ds drop %d - half-press/SET stops", captured, (last_note - t_start) / 1000,
                      missed + ring_full);
        }
        msleep(1);
    }
    rp_rec_active = 0;
    int t_cap = get_ms_clock() - t_start;
    if (!stop_why)
    {
        int r = rp_rec_stop_req;
        stop_why = captured >= nframes ? "frame count" :
                   r == BGMT_PRESS_HALFSHUTTER ? "half-press (0x5B)" :
                   r == (int)(0x10000 | PROP_HALF_SHUTTER) ? "half-press (prop)" :
                   r == BGMT_PRESS_SET ? "SET" : r == BGMT_TRASH ? "M.Fn" :
                   r == GMT_GUICMD_OPEN_SLOT_COVER ? "card door opened" :
                   r ? "power/other event" :
                   ovf_stop ? "ring full" : rp_rec_wr_err ? "write error" : !lv ? "LV left" : "time/size cap";
    }
    uint32_t canon_frames = last - first_ctr + 1;

    rp_trail("capture done: %d frames, %d missed, %d ring-full, %d ms, stop: %s (req %X, half-prop %d)",
             captured, missed, ring_full, t_cap, stop_why, rp_rec_stop_req, rp_halfprop_n);
    {
        char kl[24 * 5 + 4]; int n = 0;
        for (int j = 0; j < rp_keylog_n && n < (int)sizeof(kl) - 6; j++)
            n += snprintf(kl + n, sizeof(kl) - n, "%X ", rp_keylog[j]);
        kl[n] = 0;
        rp_trail("events during REC: %s", n ? kl : "(none)");
    }
    rp_rec_stop = 1;
    for (int t = 0; t < 300 && !rp_rec_wr_done; t++)
    {
        if ((t % 20) == 19) rp_trail("waiting for writer: %d/%d written", rp_rec_tail, rp_rec_head);
        msleep(100);
    }
    rp_trail("writer %s, %d frames written", rp_rec_wr_done ? "done" : "STUCK", rp_rec_tail);
    int t_total = get_ms_clock() - t_start;

    int wkbs = rp_rec_write_ms ? (int)((uint64_t)rp_rec_written_bytes / rp_rec_write_ms) : 0;
    /* remember the sustained card speed for the menu fps estimates (only if
     * the run was long enough to mean something) */
    if (rp_rec_written_bytes > 32 * 1024 * 1024 && wkbs > 1000) rp_rec_kbs = wkbs;
    {
        FILE *cf = FIO_CreateFile("ML/LOGS/RECFRM.CSV");
        if (cf)
        {
            static char cb[4096];
            int n = snprintf(cb, sizeof(cb), "idx,ctr,t_us,copy_us,ctr_after\n");
            for (int j = 0; rp_ft && j < MIN(captured, RP_FT_MAX); j++)
            {
                n += snprintf(cb + n, sizeof(cb) - n, "%d,%d,%d,%d,%d\n", j, rp_ft[j].ctr - first_ctr,
                              rp_ft[j].t_us, rp_ft[j].copy_us, rp_ft[j].ctr_after - first_ctr);
                if (n > (int)sizeof(cb) - 80) { FIO_WriteFile(cf, cb, n); n = 0; }
            }
            if (n) FIO_WriteFile(cf, cb, n);
            FIO_CloseFile(cf);
        }
    }
    int fps100 = t_cap ? (int)((int64_t)captured * 100000 / t_cap) : 0;
    if (until_half) nframes = captured;
    my_fprintf(f, "rec: captured %d/%d in %d ms, canon frames %d, missed %d, ring-full %d, torn %d\n",
               captured, nframes, t_cap, canon_frames, missed, ring_full, torn);
    my_fprintf(f, "rec: canon fps x100 %d, captured fps x100 %d, copy avg %d ms max %d ms\n",
               t_cap ? (int)canon_frames * 100000 / t_cap : 0,
               t_cap ? captured * 100000 / t_cap : 0,
               captured ? copy_ms / captured : 0, max_copy);
    my_fprintf(f, "rec: wrote %d frames (%d B) in %d ms of writing = %d KB/s, total %d ms, writer %s%s\n",
               rp_rec_tail, rp_rec_written_bytes, rp_rec_write_ms, wkbs, t_total,
               rp_rec_wr_done ? "done" : "STUCK", rp_rec_wr_err ? " WRITE ERROR" : "");
    my_fprintf(f, "rec: write size %d KB per call, ring %s, %d multi-frame writes\n",
               rp_wchunk() / 1024, rp_ring_block ? "contiguous" : "separate slots", rp_rec_batches);
    NotifyBox(10000, "REC: %d/%d frames, %d missed, %d.%02d fps, card %d KB/s%s%s",
              captured, nframes, missed,
              fps100 / 100, fps100 % 100,
              wkbs, rp_rec_wr_err ? " ERR" : "", ovf_stop ? " (ring full)" : "");

out:
    rp_trail("cleanup");
    rp_rd_stop(f);      /* v14: Canon back on its own buffer before anything is freed */
    rp_hw_disable();    /* v22: packing back to Canon's 14 bit once the redirect is gone */
    rp_rec_zc_run = 0;
    rp_rec_stop = 1;
    if (rp_rec_file)
    {
        if (!rp_rec_wr_done) msleep(2000);
        FIO_CloseFile(rp_rec_file);
        rp_rec_file = 0;
        /* v12: finalise: rewrite the MLVI header with the real frame count.
         * O_RDWR open does not truncate and starts at 0 (same path as
         * FIO_CreateFileOrAppend, which works on this camera). */
        if (rp_rec_wr_done && rp_rec_hdr_valid)
        {
            FILE *hf = FIO_OpenFile(RP_REC_FILE, O_RDWR | O_SYNC);
            if (hf)
            {
                mlv_file_hdr_t *fh = (void *)rp_rec_hdr_buf;
                fh->videoFrameCount = rp_rec_tail;
                int w = FIO_WriteFile(hf, fh, sizeof(*fh));
                FIO_CloseFile(hf);
                rp_trail("header finalised: %d frames (%d)", rp_rec_tail, w);
            }
            else rp_trail("header finalise: open failed");
        }
    }
    rp_lv_raw_stop(f);
    /* only free the ring once the writer is surely gone */
    if (rp_rec_wr_done)
    {
        if (rp_ring_block) { fio_free(rp_ring_block); rp_ring_block = 0; for (int i = 0; i < nslots; i++) rp_rec_slot[i] = 0; }
        else for (int i = 0; i < nslots; i++) if (rp_rec_slot[i]) { fio_free(rp_rec_slot[i]); rp_rec_slot[i] = 0; }
    }
    if (f) FIO_CloseFile(f);
    rp_log_stacks("end");
    rp_trail("=== REC test end");
    rp_busy = 0;
}

/* card write benchmark (v20): 32 MB each with 1, 4 and 16 MB per write call,
 * from one fio_malloc buffer (16 MB, or 4 MB if that fails), then delete */
static void rp_card_speed(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    rp_trail("=== card speed test");
    int bsz = 16 * RP_CHUNK_1M;
    void *b = fio_malloc(bsz);
    if (!b) { bsz = 4 * RP_CHUNK_1M; b = fio_malloc(bsz); }
    char res[96]; int rn = 0; res[0] = 0;
    if (!b) { rp_trail("no memory"); goto out; }
    memset(b, 0x5A, bsz);
    static const int sizes[] = { 1, 4, 16 };
    for (int si = 0; si < 3; si++)
    {
        int ck = sizes[si] * RP_CHUNK_1M;
        if (ck > bsz) { rp_trail("card write %d MB calls: skipped (buffer %d MB)", sizes[si], bsz >> 20); continue; }
        FILE *t = FIO_CreateFile("ML/LOGS/SPEED.TMP");
        if (!t) { rp_trail("create failed"); break; }
        int done = 0, t0 = get_ms_clock();
        while (done < 32 * RP_CHUNK_1M)
        {
            if (FIO_WriteFile(t, b, ck) != ck) break;
            done += ck;
        }
        FIO_CloseFile(t);
        int t1 = get_ms_clock();
        FIO_RemoveFile("ML/LOGS/SPEED.TMP");
        int kbs = (t1 > t0) ? (int)((int64_t)done / 1024 * 1000 / (t1 - t0)) : 0;
        rp_trail("card write: %d MB in %d MB calls, %d ms = %d KB/s", done >> 20, sizes[si], t1 - t0, kbs);
        FILE *f = FIO_CreateFileOrAppend(RP_LOG);
        if (f) { my_fprintf(f, "card speed: %d MB in %d MB calls, %d ms = %d KB/s\n", done >> 20, sizes[si], t1 - t0, kbs); FIO_CloseFile(f); }
        rn += snprintf(res + rn, sizeof(res) - rn, "%dM:%d ", sizes[si], kbs / 1024);
    }
    NotifyBox(8000, "Card MB/s by write size: %s", res);
out:
    if (b) fio_free(b);
    rp_busy = 0;
}

/* which Canon dialog backs the ML menu in LiveView (see consts.h);
 * persisted so it can be set once even if the menu keeps closing */
/* v13: probe12 (Nick) - 0x66 keeps the ML menu up. MENUEVT 'X' samples: with
 * 0x63/0x64/0x65/0x68 Canon repaints our layer (40/40 sampled pixels changed
 * every ~2 s), with 0x66 zero changes. So 0x66 is now index 0 / default, new
 * config key so old saved values (0 = 0x63) don't carry over. */
/* v16: probe15 - Nick's saved m50.menu.dlg2 was 1 (= 0x63) and MENUEVT shows
 * 0x63 requested in every session, with Canon repainting our layer (X: 40/40
 * samples changed every ~2 s) = the "flashing Canon screens". Reset to 0x66
 * with a new key; the other backings are now marked as flashing tests. */
CONFIG_INT("m50.menu.dlg3", m50_menu_dlg, 0);
/* v11: MENUEVT (probe10) shows Canon drops the 0x63 dialog to mode 0 exactly
 * ~6.0 s after the last key event in 3 of 3 sessions, despite the 2 s
 * SetGUIRequestMode pokes. Every real key press is preceded by event 0x61,
 * which ML passes on to Canon. Keep-alive sends a fake 0x61 every 3 s while
 * the ML menu is open in LV (menu.c). */
CONFIG_INT("m50.menu.keepalive", m50_menu_keepalive, 1);

static const int m50_menu_modes[] = { 0x66, 0x63, GUIMODE_MENU, GUIMODE_PLAY, 0x64, 0x65, 0x68 };
static int m50_menu_latched = 0;
int m50_menu_dlg_mode(void)
{
    /* v10: latched while the ML menu is open. v9 compared the live setting, so
     * changing the backing option in the open menu made Canon's mode "wrong"
     * and ML closed its own menu at once (MENUEVT: close reason 0x20063). */
    /* v12 fix: v10/v11 latched only while !gui_menu_shown(), but menu_open()
     * sets menu_shown before asking for the mode, so the latch never updated
     * and 0x63 was always used (probe11 MENUEVT: want = 63 in every session).
     * menu.c now calls m50_menu_dlg_latch() before menu_shown = 1. */
    return m50_menu_modes[m50_menu_latched];
}

void m50_menu_dlg_latch(void)
{
    m50_menu_latched = COERCE(m50_menu_dlg, 0, (int)COUNT(m50_menu_modes) - 1);
}

static MENU_SELECT_FUNC(rv_record_select)
{
    if (rp_busy) return;
    gui_stop_menu();
    task_create("rv_rec", 0x1a, 0x8000, rv_record_task, 0);     /* v15: 16 -> 32 KB, same as run_test */
}

static MENU_UPDATE_FUNC(rv_record_update)
{
    if (rp_rec_active) MENU_SET_VALUE("RECORDING");
    else MENU_SET_VALUE("M50_%04d.MLV next", (rp_clip_num + 1) % 10000);
}

static struct menu_entry rv_menu[] = {
    {
        .name   = "RAW video (M50)",
        .priv   = &rv_enabled,
        .max    = 1,
        .update = rv_est_update,
        .select = menu_open_submenu,
        .help   = "Experimental MLV raw recorder for the M50 (unofficial fork).",
        .help2  = "ON: SET in LiveView starts/stops. Half-press also stops.",
        .submenu_width = 710,
        .children = (struct menu_entry[]) {
            {
                .name   = "Enable",
                .priv   = &rv_enabled,
                .max    = 1,
                .help   = "Turns on the SET-key start in LiveView.",
            },
            {
                .name   = "Resolution",
                .priv   = &rv_res,
                .min    = 2,
                .max    = 8,
                .update = rv_est_update,
                /* v14 fix: ML shows choices[value - min]; 25b956464 listed
                 * "Full buffer" first, so "1920x1080" was really 1600x900 */
                .choices = CHOICES("1920x1080", "1920x800", "1600x900",
                                   "1280x720", "1280x540", "1152x648", "640x360"),
                .help   = "Centre crop of Canon's 2096x1164 movie LiveView raw (~1:1 pixels).",
                .help2  = "Right: estimated sustained fps for your card.",
            },
            {
                .name   = "Bit depth",
                .priv   = &rv_bits,
                .max    = 2,
                .update = rv_est_update,
                .choices = CHOICES("14-bit", "12-bit", "10-bit"),
                .help   = "Fewer bits = smaller frames = higher fps on a slow card.",
            },
            {
                .name   = "Frame rate",
                .priv   = &rv_pace,
                .max    = 4,
                .update = rv_est_update,
                .choices = CHOICES("Full (every frame)", "1/2 (every 2nd)", "1/3 (every 3rd)", "1/4 (every 4th)", "Auto: match card"),
                .help   = "Keep every Nth LiveView frame: steady motion instead of random drops.",
                .help2  = "Auto uses the card speed measured on the last long clip.",
            },
            {
                .name   = "When buffer full",
                .priv   = &rv_ovf_stop,
                .max    = 1,
                .choices = CHOICES("Drop frames", "Stop recording"),
                .help   = "Card too slow: skip frames (default) or stop the clip.",
            },
            {
                .name   = "Raw buffer redirect (exp.)",
                .priv   = &rp_redirect,
                .max    = 1,
                .help   = "Experimental: Canon writes frames into ML buffers -> no tearing.",
                .help2  = "Checked at REC start; falls back to normal copy if unconfirmed.",
            },
            {
                .name   = "Zero-copy full width (exp.)",
                .priv   = &rv_zc,
                .max    = 1,
                .update = rv_est_update,
                .help   = "Needs redirect ON. 2096 wide (88 black cols), 14-bit, no CPU copy.",
                .help2  = "Height from Resolution. Frame rate setting applies (Full = max).",
            },
            {
                .name   = "Zero-copy HW 10/12-bit (exp.)",
                .priv   = &rv_hw,
                .max    = 1,
                .update = rv_est_update,
                .help   = "With zero-copy + Bit depth 12/10: Canon packs the rows (Bilal's method).",
                .help2  = "Checked on the black rows first; on mismatch it records 14-bit.",
            },
            {
                .name   = "Card write size (exp.)",
                .priv   = &rp_wsize,
                .max    = 2,
                .choices = CHOICES("1 MB (proven)", "4 MB", "16 MB"),
                .help   = "Bytes per card write call. Bigger may be faster; test with",
                .help2  = "Debug > M50 RAW probe > card speed test. Normal path batches frames.",
            },
            {
                .name   = "SET starts recording",
                .priv   = &rv_setkey,
                .max    = 1,
                .help   = "In LiveView with the ML menu closed, SET starts a clip.",
                .help2  = "SET, half-press or M.Fn stops it.",
            },
            {
                .name   = "Record now",
                .select = rv_record_select,
                .update = rv_record_update,
                .help   = "Closes the menu and records until half-press / SET / M.Fn.",
                .help2  = "Clips: DCIM/100CANON/M50_nnnn.MLV (fallback ML/LOGS).",
            },
            MENU_EOL,
        },
    },
};

#ifdef M50_WITH_CRX
/* ==================================================================================
 * v21: Canon CRX (CR3 lossless) encoder probe, DIGIC 8 / M50 fw 1.1.0
 *
 * Canon's own raw encoder lives in "algsmgr" (AlgsMgr.c). The EOS R port records
 * lossless raw with the same public API. Addresses below were mapped on the M50
 * ROM by structure (same call graph, argument layout and string names as the R
 * port); see platform/M50.110/CRX_NOTES.md. Nothing is copied from ROM.
 *
 *   ALGSMGR_StartEncode(desc, 1, cb, ctx)          E0795850
 *   ALGSMGR_GetRingList(h, &n, &addrs, &sizes)     E0795CA8
 *   ALGSMGR_GetMainHeader(h, &addr, &size)         E0795CF0
 *   ALGSMGR_FreeEncBuffer(h, 0, 0)                 E0795D2E
 *   ALGSMGR_FreeAllEncBuffer()                     E0795D9E (never called here)
 *   manager object: pointer at RAM 0x5A20 (pAlgsMgrData), encoder-id configured flag
 *   at mgr+0x108+4*id (id 0 = descriptor type 0 = Canon's lossless CR3 profile)
 *
 * Two menu actions (both OFF/inert until used, "allow" switch is NOT saved):
 *   - CRX candidates (read-only): checks the ROM names/prologues and the manager
 *     object, calls nothing in Canon code.
 *   - CRX encode ONE frame: needs the allow switch. Redirects Canon's raw buffer
 *     into our buffers, parks Canon on a second buffer, so the first one holds a
 *     frozen frame nobody writes; encodes THAT frame once, saves the compressed
 *     data and the raw frame to ML/LOGS, frees the encoder buffers.
 * Log: ML/LOGS/CRXPRB.LOG (one open/append/close per line, survives a hang).
 * Risk: if Canon's resource manager never grants the encoder's output memory,
 * algsmgr's task waits forever. We time out after 8 s, log it and say restart.
 * ================================================================================== */
#define CX_LOG        "ML/LOGS/CRXPRB.LOG"
#define CX_ENC_FILE   "ML/LOGS/CRXENC.BIN"
#define CX_RAW_FILE   "ML/LOGS/CRXRAW.BIN"
#define CX_MGR_PTR    0x5A20u
#define CX_A_INIT     0xE07956A8u
#define CX_A_START    0xE0795850u
#define CX_A_RING     0xE0795CA8u
#define CX_A_HDR      0xE0795CF0u
#define CX_A_FREE     0xE0795D2Eu
#define CX_A_FREEALL  0xE0795D9Eu
#define CX_F_INIT     0x108         /* mgr+0x108+4*id: encoder id already configured */
#define CX_F_CNT0     0xEC          /* mgr+0xEC/0xF0: buffer counters (R port: +0x108/+0x10C) */
#define CX_F_CNT1     0xF0

typedef int (*cx_start_t)(uint32_t *desc, uint32_t n, void (*cb)(void *, uint32_t, uint32_t), void *ctx);
typedef int (*cx_ring_t)(uint32_t h, uint32_t *n, uint32_t **addrs, uint32_t **sizes);
typedef int (*cx_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
typedef int (*cx_free_t)(uint32_t h, int a, int b);
#define CX_START ((cx_start_t)(CX_A_START | 1))
#define CX_RING  ((cx_ring_t) (CX_A_RING  | 1))
#define CX_HDR   ((cx_hdr_t)  (CX_A_HDR   | 1))
#define CX_FREE  ((cx_free_t) (CX_A_FREE  | 1))

static int cx_allow = 0;                 /* NOT persisted: must be switched on after every boot */
static struct semaphore *cx_sem;
static volatile uint32_t cx_cb_ctx, cx_cb_a1, cx_cb_a2;
static volatile uint64_t cx_cb_us;
static volatile int cx_cb_n;

static void cx_log(const char *fmt, ...)
{
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "%7d ", get_ms_clock());
    va_list ap; va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    FILE *f = FIO_CreateFileOrAppend(CX_LOG);
    if (f) { FIO_WriteFile(f, buf, n); FIO_CloseFile(f); }
}

/* CPU view of an encoder-side address: low 30 bits through the uncached RAM alias */
static inline uint32_t cx_cpu(uint32_t a) { return (a & 0x3FFFFFFF) | 0x40000000; }


/* ---- v22: why v21 timed out, and how the output memory is supplied -------------------
 * Found by reading the M50 ROM (addresses only, nothing copied):
 *   algsmgr's task (algsmgrStartEncode E024BBA4) needs encoder output memory. If the manager holds
 *   no buffers (mgr+0xEC + mgr+0xF0 == 0) it asks Canon's shoot-resource manager (RscMgr, message
 *   0x47, E0571970) and sleeps until the answer arrives through its CBR _algsmgrAllocateResourceComplete
 *   (E024B756). The answer is a 0x248-byte table: lower[36] +0x00, upper[36] +0x90, size[36] +0x120,
 *   flags[36] +0x1B0, count +0x240, count +0x244; the CBR copies it to mgr+0x154 (so count lands at
 *   mgr+0x394/+0x398 = the "EncBufNum" the probe logged as 0/0). Canon's handler (E051F08E) fills the
 *   table from fixed shoot-memory areas depending on the camera state (mgr RscMgr +0x150); in
 *   LiveView movie mode it sends count 0, algsmgr has no buffers and the encode waits forever.
 *   Each entry is two uncached-alias RAM regions of equal size (lower, upper; Canon's own: ~42.7 MB each).
 * Fix: while the test runs, hook the CBR (first 8 bytes, same patch method as the hw pack hook) and,
 * only if the table arrives empty, put two buffers of ours into it. Descriptor 'line': the R port and
 * Canon's own M50 caller pass the width in PIXELS (2096), not bytes (3668): kept. */
#define CX_A_CBR        0xE024B756u
#define CX_A_RSC_CALL   0xE024BCC8u             /* inside algsmgrStartEncode: ldr r2,=E024B791; ldr r0,=E024B757; bl E0571970 */
#define CX_OUT_BYTES    (4 * 1024 * 1024)       /* per region; one 2096x1164 14-bit frame compresses to ~1.5 MB per plane */
static volatile uint32_t cx_inj_lo, cx_inj_hi, cx_inj_size;
static volatile int cx_inj_armed, cx_inj_hit, cx_inj_calls;

/* v29: intercept algsmgrStartEncode right before it posts a Wait AlgsBUF request to Canon's RscMgr (E0571970).
 * In LV movie mode RscMgr never answers that request, and a 2nd StartEncode while the 1st is still pending
 * makes RscMgr ASSERT at SrmActionMemory.c:3324 (probe32). When armed, skip RscMgr completely and call
 * _algsmgrAllocateResourceCompleteCBR(mgr, tab) immediately with our two 4 MB regions (~0 ms wait, RscMgr untouched). */
void cx_rsc_bypass(uint32_t mgr)
{
    cx_inj_calls++;
    if (cx_inj_armed && cx_inj_lo && cx_inj_hi)
    {
        static uint32_t tab[0x248 / 4];
        memset(tab, 0, sizeof(tab));
        tab[0x000 / 4] = cx_inj_lo;
        tab[0x090 / 4] = cx_inj_hi;
        tab[0x120 / 4] = cx_inj_size;
        tab[0x240 / 4] = 1;
        tab[0x244 / 4] = 1;
        cx_inj_hit++;
        ((void (*)(uint32_t, uint32_t *))(CX_A_CBR | 1))(mgr, tab);
    }
    else
    {
        ((void (*)(uint32_t, uint32_t, uint32_t))(0xE0571971))(0xE024B757, mgr, 0xE024B791);
    }
}

void __attribute__((noinline, naked, aligned(4))) cx_rsc_hook(void)
{
    asm volatile(
        "mov  r0, r4\n"
        "ldr  r3, =cx_rsc_bypass\n"
        "blx  r3\n"
        "ldr  pc, =0xE024BCD1\n"
        ".ltorg\n");
}

#define CX_NHOOKS 1
static struct patch cx_hook_patch[CX_NHOOKS];
static uint8_t cx_hook_code[CX_NHOOKS][8];
static int cx_hook_on;

static int cx_hook_install(void)
{
    struct function_hook_patch fp[CX_NHOOKS] = {
        { .patch_addr = CX_A_RSC_CALL, .orig_content = { 0xB3, 0x4A, 0xB4, 0x48, 0x25, 0xF3, 0x50, 0xFE },
          .target_function_addr = (uint32_t)cx_rsc_hook, .description = "algsmgrStartEncode RscMgr bypass" },
    };
    memset(cx_hook_patch, 0, sizeof(cx_hook_patch));
    for (int i = 0; i < CX_NHOOKS; i++)
        if (convert_f_patch_to_patch(&fp[i], &cx_hook_patch[i], cx_hook_code[i])) return -1;
    cx_log("MMU remap pool: %d pages, %d L2 tables, backing RAM %08X, L1 %08X",
           global_mmu_conf.max_64k_pages_remapped, global_mmu_conf.max_L2_tables, (uint32_t)global_mmu_conf.phys_mem_pages,
           (uint32_t)global_mmu_conf.L1_table);
    for (int i = 0; i < CX_NHOOKS; i++)
    {
        cx_log("  applying hook %d at %08X (%s)...", i, fp[i].patch_addr, fp[i].description);
        int r = apply_patches(&cx_hook_patch[i], 1);
        cx_log("  hook %d result %d", i, r);
        if (r != E_PATCH_OK)
        {
            while (--i >= 0) unpatch_memory(fp[i].patch_addr);
            cx_hook_on = 0;
            return r ? r : -2;
        }
        cx_hook_on = 1;
    }
    return 0;
}

static void cx_hook_remove(void)
{
    if (!cx_hook_on) return;
    cx_inj_armed = 0;
    unpatch_memory(CX_A_RSC_CALL);
    cx_hook_on = 0;
}

/* what the manager holds: encoder buffer table as copied by the CBR (mgr+0x154...) */
static void cx_tab_dump(uint32_t mgr, const char *when)
{
    if (!mgr) return;
    uint32_t cnt = MEM(mgr + 0x394);
    cx_log("  %s: mgr state: +0x150 %d, sem(+0x1C) %08X, cnt@ec/f0 %d/%d, table count %d/%d", when, MEM(mgr + 0x150), MEM(mgr + 0x1C),
           MEM(mgr + 0xEC), MEM(mgr + 0xF0), cnt, MEM(mgr + 0x398));
    for (uint32_t i = 0; i < cnt && i < 4; i++)
        cx_log("    table[%d]: lower %08X upper %08X size %08X flags %08X", i, MEM(mgr + 0x154 + 4 * i), MEM(mgr + 0x1E4 + 4 * i),
               MEM(mgr + 0x274 + 4 * i), MEM(mgr + 0x304 + 4 * i));
}

static int cx_opcode_ok(uint32_t a)      /* function starts with a Thumb push (generic shape check) */
{
    uint16_t hw = *(volatile uint16_t *)a;
    return (hw & 0xFE00) == 0xB400 || hw == 0xE92D;
}

static int cx_name_ok(uint32_t a, const char *name)
{
    return strncmp((const char *)a, name, strlen(name)) == 0;
}

/* returns 1 when every static check passes; logs each one */
static int cx_check(uint32_t *mgr_out)
{
    static const struct { uint32_t fn, str; const char *name; } t[] = {
        { CX_A_INIT,    0xE0795A5C, "ALGSMGR_Initialize" },
        { CX_A_START,   0xE0795B08, "ALGSMGR_StartEncode" },
        { CX_A_RING,    0xE0796010, "algsGetRingList" },
        { CX_A_HDR,     0xE0796010, "algsGetRingList" },
        { CX_A_FREE,    0xE079602C, "ALGSMGR_FreeEncBuffer" },
        { CX_A_FREEALL, 0xE0796070, "ALGSMGR_FreeAllEncBuffer" },
    };
    static const char *fnname[] = { "ALGSMGR_Initialize", "ALGSMGR_StartEncode", "ALGSMGR_GetRingList",
                                    "ALGSMGR_GetMainHeader", "ALGSMGR_FreeEncBuffer", "ALGSMGR_FreeAllEncBuffer" };
    int ok = 1;
    for (int i = 0; i < 6; i++)
    {
        int n = cx_name_ok(t[i].str, t[i].name), o = cx_opcode_ok(t[i].fn);
        cx_log("  %-24s %08X  push-prologue %s, name string @%08X %s", fnname[i], t[i].fn,
               o ? "yes" : "NO", t[i].str, n ? "matches" : "MISMATCH");
        if (!n || !o) ok = 0;
    }
    uint32_t mgr = MEM(CX_MGR_PTR);
    cx_log("  manager pointer @%X = %08X", CX_MGR_PTR, mgr);
    if (!rp_valid_ram_ptr(mgr)) { cx_log("  manager pointer not a RAM pointer: algsmgr not initialised?"); ok = 0; mgr = 0; }
    else
    {
        uint32_t sig = MEM(mgr);
        cx_log("  mgr: sig %08X q %08X +c %08X log-id %02X flags@a8 %02X cnt@ec/f0 %d/%d init-flags@108 %d %d %d %d EncBufNum@394/398 %d/%d",
               sig, MEM(mgr + 4), MEM(mgr + 0xC), MEM(mgr + 0x14) & 0xFF, MEM(mgr + 0xA8) & 0xFF,
               MEM(mgr + CX_F_CNT0), MEM(mgr + CX_F_CNT1),
               MEM(mgr + CX_F_INIT), MEM(mgr + CX_F_INIT + 4), MEM(mgr + CX_F_INIT + 8), MEM(mgr + CX_F_INIT + 12),
               MEM(mgr + 0x394), MEM(mgr + 0x398));
        cx_tab_dump(mgr, "check");
        if (sig == 0) { cx_log("  signature is 0"); ok = 0; }
        if (MEM(mgr + CX_F_INIT) > 1) { cx_log("  init flag %08X is not 0/1: layout differs", MEM(mgr + CX_F_INIT)); ok = 0; }
    }
    if (mgr_out) *mgr_out = mgr;
    return ok;
}

static void cx_candidates(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    cx_log("==== v21 CRX candidates (read-only), build %s, lv=%d movie=%d", build_version, lv, is_movie_mode());
    uint32_t mgr = 0;
    int ok = cx_check(&mgr);
    for (int id = 0; id < TSKMON_MAX_TASKS; id++)
    {
        const char *nm = get_task_name_from_id(id);
        if (nm && (strstr(nm, "lgs") || strstr(nm, "Algs") || strstr(nm, "Enc") || strstr(nm, "Crx") || strstr(nm, "CRX")))
            cx_log("  task [%d] %s", id, nm);
    }
    cx_log("verdict: %s", ok ? "all static checks pass (encoder call would be allowed with the allow switch)"
                              : "NOT confirmed: encoder will not be called");
    NotifyBox(5000, "CRX candidates: %s (CRXPRB.LOG)", ok ? "OK" : "NOT confirmed");
    rp_busy = 0;
}

/* algsmgr task calls this when the encode is done: cb(ctx, handle-or-array, size/err) */
static void cx_cb(void *ctx, uint32_t a1, uint32_t a2)
{
    cx_cb_ctx = (uint32_t)ctx; cx_cb_a1 = a1; cx_cb_a2 = a2;
    cx_cb_us = get_us_clock();
    cx_cb_n++;
    if (cx_sem) give_semaphore(cx_sem);
}

/* the callback argument is either the handle or an array holding it: accept whichever carries
 * the manager's signature in its first word (the same check GetRingList does) */
static uint32_t cx_handle_from(uint32_t a, uint32_t sig)
{
    if (a < 0x1000 || !rp_valid_ram_ptr(a)) return 0;
    if (MEM(a) == sig) return a;
    uint32_t p = MEM(a);
    if (rp_valid_ram_ptr(p) && MEM(p) == sig) return p;
    return 0;
}

static uint32_t cx_sum(uint32_t base, uint32_t pitch, uint32_t h)
{
    uint32_t s = 0;
    for (int k = 1; k <= 3; k++)
    {
        uint32_t row = base + (h * k / 4) * pitch;
        for (int i = 0; i < 256; i++) s = s * 31 + MEM(row + i * 4);
    }
    return s;
}

struct cx_fhdr      /* same layout as the EOS R port's CRXTEST.BIN header, pack[] unused here */
{
    char magic[4];                          /* "CRX1" */
    uint32_t hdr_size, w, h, bpp, pitch, pack[5], addr, frozen, enc_ms, main_hdr_size, n_entries;
    uint32_t entry_size[64];
};

/* v29: one StartEncode (RscMgr bypass hook answers immediately). Returns 0 = callback came, 1 = timeout, 2 = StartEncode failed */
static int cx_quiet;      /* multi-frame loop: no region scan, no file, no per-entry log */
static int cx_run(uint32_t mgr, uint32_t *desc, const char *tag, uint32_t *ms)
{
    if (!cx_sem) cx_sem = create_named_semaphore("crx_probe", 0);
    else while (take_semaphore(cx_sem, 1) == 0) {}
    cx_cb_n = 0; cx_cb_a1 = cx_cb_a2 = 0;
    int hit0 = cx_inj_hit;
    if (!cx_quiet) cx_log("[%s] StartEncode desc: type %d %dx%d bpp %d addr %08X line %d", tag, desc[0], desc[1], desc[2], desc[5], desc[6], desc[7]);
    uint32_t te = get_ms_clock();
    int rc = CX_START(desc, 1, cx_cb, (void *)0x4D35);
    if (!cx_quiet || (rc & 1)) cx_log("[%s] StartEncode returned %d", tag, rc);
    if (rc & 1) return 2;
    int to = take_semaphore(cx_sem, 5500);
    *ms = get_ms_clock() - te;
    if (!cx_quiet || to)
        cx_log("[%s] cb count %d ctx %X a1 %08X a2 %08X, counters %d/%d, bypass +%d, %d ms%s", tag, cx_cb_n, cx_cb_ctx, cx_cb_a1, cx_cb_a2,
               MEM(mgr + CX_F_CNT0), MEM(mgr + CX_F_CNT1), cx_inj_hit - hit0, *ms, to ? " TIMEOUT" : "");
    return to ? 1 : 0;
}

/* read the result of one encode, save it, free it. Returns the compressed total in *total (0 if nothing usable).
 * Always saves what the encoder wrote when it is sane (<= 2 x region size), even if it is bigger than the raw frame. */
static int cx_collect(uint32_t mgr, const char *tag, const char *encfile, const char *lofile, const char *hifile,
                      uint32_t w, uint32_t h, uint32_t pitch, uint32_t addr, uint32_t frozen, uint32_t enc_ms, uint32_t *total_out, char *why, int whyn)
{
    *total_out = 0;
    uint32_t sig = MEM(mgr);
    uint32_t hd = cx_handle_from(cx_cb_a1, sig);
    if (!hd) { snprintf(why, whyn, "callback gave no handle (a1 %08X)", cx_cb_a1); return -1; }
    if (!cx_quiet) cx_log("[%s] handle %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X", tag, hd, MEM(hd), MEM(hd + 4), MEM(hd + 8),
           MEM(hd + 12), MEM(hd + 16), MEM(hd + 20), MEM(hd + 24), MEM(hd + 28), MEM(hd + 32));
    uint32_t ha = 0, hs = 0, n = 0, *ea = 0, *es = 0;
    int r1 = CX_HDR(hd, &ha, &hs);
    int r2 = CX_RING(hd, &n, &ea, &es);
    if (!cx_quiet) cx_log("[%s] GetMainHeader %d: addr %08X size %d | GetRingList %d: %d entries, tables %08X %08X", tag, r1, ha, hs, r2, n, (uint32_t)ea, (uint32_t)es);
    int sane = !r1 && !r2 && n && n <= 64 && hs && hs <= 4096 && rp_valid_ram_ptr((uint32_t)ea) && rp_valid_ram_ptr((uint32_t)es);
    if (!sane) snprintf(why, whyn, "no usable data (hdr %d ring %d n %d)", r1, r2, n);
    uint32_t total = 0;
    int wr_ok = 1;
    if (sane)
    {
        for (int k = 0; k < 2 && !cx_quiet; k++)
        {   /* where did the compressed bytes land? last non-zero 4 KB block in each of our regions */
            const uint8_t *r = (const uint8_t *)(k ? cx_inj_hi : cx_inj_lo);
            int last = -1;
            for (int b = CX_OUT_BYTES / 4096 - 1; b >= 0 && last < 0; b--)
                for (int i = 0; i < 4096; i += 4) if (*(const uint32_t *)(r + b * 4096 + i)) { last = b; break; }
            cx_log("[%s] output region %s: data up to ~%d KB, first words %08X %08X", tag, k ? "upper" : "lower", (last + 1) * 4,
                   *(const uint32_t *)r, *(const uint32_t *)(r + 4));
            if (last >= 0)
            {
                FILE *rf = FIO_CreateFile(k ? hifile : lofile);
                if (rf) { FIO_WriteFile(rf, (void *)r, (last + 1) * 4096); FIO_CloseFile(rf); }
            }
        }
        int bad = 0;
        for (uint32_t i = 0; i < n; i++)
        {
            if (!cx_quiet) cx_log("[%s]   entry %d: addr %08X size %d%s", tag, i, ea[i], es[i], es[i] ? "" : " (empty)");
            if (es[i] > CX_OUT_BYTES) bad = 1;
            total += es[i];
        }
        if (!cx_quiet) cx_log("[%s] main header via CPU alias %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", tag, cx_cpu(ha),
               MEM(cx_cpu(ha)), MEM(cx_cpu(ha) + 4), MEM(cx_cpu(ha) + 8), MEM(cx_cpu(ha) + 12), MEM(cx_cpu(ha) + 16), MEM(cx_cpu(ha) + 20),
               MEM(cx_cpu(ha) + 24), MEM(cx_cpu(ha) + 28), MEM(cx_cpu(ha) + 32), MEM(cx_cpu(ha) + 36), MEM(cx_cpu(ha) + 40),
               MEM(cx_cpu(ha) + 44), MEM(cx_cpu(ha) + 48));
        if (bad || total > 2 * CX_OUT_BYTES) { snprintf(why, whyn, "sizes implausible (total %d): not saved", total); sane = 0; }
        else if (!cx_quiet)
        {
            static struct cx_fhdr H;
            memset(&H, 0, sizeof(H));
            memcpy(H.magic, "CRX1", 4);
            H.hdr_size = sizeof(H); H.w = w; H.h = h; H.bpp = 14; H.pitch = pitch; H.addr = addr;
            H.frozen = frozen; H.enc_ms = enc_ms; H.main_hdr_size = hs; H.n_entries = n;
            for (uint32_t i = 0; i < n; i++) H.entry_size[i] = es[i];
            FILE *o = FIO_CreateFile(encfile);
            if (o)
            {
                FIO_WriteFile(o, &H, sizeof(H));
                FIO_WriteFile(o, (void *)cx_cpu(ha), hs);
                for (uint32_t i = 0; i < n && wr_ok; i++) if (es[i])
                {
                    uint32_t ec = cx_cpu(ea[i]);
                    int ours = (ec >= cx_inj_lo && ec + es[i] <= cx_inj_lo + CX_OUT_BYTES) || (ec >= cx_inj_hi && ec + es[i] <= cx_inj_hi + CX_OUT_BYTES);
                    int wr = FIO_WriteFile(o, ours ? (void *)ec : (void *)ea[i], es[i]);
                    if (!ours) cx_log("[%s]   entry %d is not inside our regions (%08X): written by raw address", tag, i, ea[i]);
                    if (wr != (int)es[i]) { wr_ok = 0; cx_log("[%s]   entry %d short write %d of %d", tag, i, wr, es[i]); }
                }
                FIO_CloseFile(o);
                cx_log("[%s] saved %s (%s)", tag, encfile, wr_ok ? "complete" : "SHORT");
            }
            else { cx_log("[%s] cannot create %s", tag, encfile); wr_ok = 0; }
        }
    }
    {
        int rf = CX_FREE(hd, 0, 0);
        if (!cx_quiet || rf) cx_log("[%s] FreeEncBuffer %d", tag, rf);
        uint64_t tf = get_us_clock();
        while ((MEM(mgr + CX_F_CNT0) || MEM(mgr + CX_F_CNT1)) && get_us_clock() - tf < 500000) msleep(2);
        if (!cx_quiet) cx_log("[%s] counters after free %d/%d (%d us)", tag, MEM(mgr + CX_F_CNT0), MEM(mgr + CX_F_CNT1), (int)(get_us_clock() - tf));
        if (!cx_quiet) msleep(300);
    }
    if (!sane) return -2;
    *total_out = total + hs;
    if (!wr_ok) snprintf(why, whyn, "saved SHORT");
    return 0;
}

/* packed 14-bit (Canon LiveView raw block layout) -> one 16-bit word per pixel, value unchanged (0..16383) */
static void cx_unpack16(uint32_t src, uint32_t pitch, uint32_t w, uint32_t h, uint16_t *dst)
{
    for (uint32_t y = 0; y < h; y++)
    {
        const struct raw_pixblock *p = (const struct raw_pixblock *)(src + y * pitch);
        uint16_t *d = dst + y * w;
        for (uint32_t x = 0; x < w; x += 8, p++, d += 8)
        {
            d[0] = p->a;
            d[1] = p->b_lo | (p->b_hi << 12);
            d[2] = p->c_lo | (p->c_hi << 10);
            d[3] = p->d_lo | (p->d_hi << 8);
            d[4] = p->e_lo | (p->e_hi << 6);
            d[5] = p->f_lo | (p->f_hi << 4);
            d[6] = p->g_lo | (p->g_hi << 2);
            d[7] = p->h;
        }
    }
}

/* v26: probe29 decoded the encoder output offline (LibRaw CRX decoder): it is bit-exact lossless, but the encoder reads its
 * input as a plain little-endian, LSB-first 14-bit bitstream (row stride = pitch). Canon's LiveView buffer uses the old
 * raw_pixblock layout (MSB-first inside 16-bit words), so the encoder saw scrambled pixels and could not compress them.
 * Repack one frame in place (same size, same pitch) into the encoder's layout. */
static void cx_repack_lsb14(uint32_t base, uint32_t pitch, uint32_t w, uint32_t h)
{   /* 8 pixels = 112 bits = 14 bytes in both layouts, so each block is rewritten in its own place */
    for (uint32_t y = 0; y < h; y++)
    {
        struct raw_pixblock *p = (struct raw_pixblock *)(base + y * pitch);
        for (uint32_t x = 0; x < w; x += 8, p++)
        {
            uint64_t v[8];
            v[0] = p->a;
            v[1] = p->b_lo | (p->b_hi << 12);
            v[2] = p->c_lo | (p->c_hi << 10);
            v[3] = p->d_lo | (p->d_hi << 8);
            v[4] = p->e_lo | (p->e_hi << 6);
            v[5] = p->f_lo | (p->f_hi << 4);
            v[6] = p->g_lo | (p->g_hi << 2);
            v[7] = p->h;
            uint64_t lo = v[0] | (v[1] << 14) | (v[2] << 28) | (v[3] << 42) | (v[4] << 56);          /* bits 0..63 */
            uint64_t hi = (v[4] >> 8) | (v[5] << 6) | (v[6] << 20) | (v[7] << 34);                  /* bits 64..111 */
            uint16_t *o = (uint16_t *)p;
            o[0] = lo; o[1] = lo >> 16; o[2] = lo >> 32; o[3] = lo >> 48;
            o[4] = hi; o[5] = hi >> 16; o[6] = hi >> 32;
        }
    }
}

static void cx_repack_to(uint32_t dst, uint32_t src, uint32_t pitch, uint32_t w, uint32_t h)
{   /* same as cx_repack_lsb14 but source and destination are different buffers (source normally in cached RAM) */
    for (uint32_t y = 0; y < h; y++)
    {
        const struct raw_pixblock *p = (const struct raw_pixblock *)(src + y * pitch);
        uint16_t *o = (uint16_t *)(dst + y * pitch);
        for (uint32_t x = 0; x < w; x += 8, p++, o += 7)
        {
            uint64_t v0 = p->a, v1 = p->b_lo | (p->b_hi << 12), v2 = p->c_lo | (p->c_hi << 10), v3 = p->d_lo | (p->d_hi << 8);
            uint64_t v4 = p->e_lo | (p->e_hi << 6), v5 = p->f_lo | (p->f_hi << 4), v6 = p->g_lo | (p->g_hi << 2), v7 = p->h;
            uint64_t lo = v0 | (v1 << 14) | (v2 << 28) | (v3 << 42) | (v4 << 56);
            uint64_t hi = (v4 >> 8) | (v5 << 6) | (v6 << 20) | (v7 << 34);
            o[0] = lo; o[1] = lo >> 16; o[2] = lo >> 32; o[3] = lo >> 48;
            o[4] = hi; o[5] = hi >> 16; o[6] = hi >> 32;
        }
    }
}


/* v30: same transform as cx_repack_to, but 32-bit loads/stores and meant to run on the cacheable alias.
 * Verified bit-exact against cx_repack_to on probe33 CRXRAW.BIN (0 differing bytes). */
static inline uint32_t cx_ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void cx_st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void cx_repack_fast(uint8_t *dst, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++)
    {
        const uint8_t *s = src + y * pitch;
        uint8_t *d = dst + y * pitch;
        for (uint32_t x = 0; x < w; x += 8, s += 14, d += 14)
        {
            uint32_t w0 = cx_ld32(s), w1 = cx_ld32(s + 4), w2 = cx_ld32(s + 8), w3 = cx_ld32(s + 12);
            uint32_t a  = (w0 >> 2) & 0x3FFF;
            uint32_t b  = ((w0 >> 20) & 0xFFF) | ((w0 & 0x3) << 12);
            uint32_t c  = ((w1 >> 6) & 0x3FF) | (((w0 >> 16) & 0xF) << 10);
            uint32_t dd = ((w1 >> 24) & 0xFF) | ((w1 & 0x3F) << 8);
            uint32_t e  = ((w2 >> 10) & 0x3F) | (((w1 >> 16) & 0xFF) << 6);
            uint32_t f  = ((w2 >> 28) & 0xF) | ((w2 & 0x3FF) << 4);
            uint32_t g  = ((w3 >> 14) & 0x3) | (((w2 >> 16) & 0xFFF) << 2);
            uint32_t hh = w3 & 0x3FFF;
            uint64_t lo = (uint64_t)a | ((uint64_t)b << 14) | ((uint64_t)c << 28) | ((uint64_t)dd << 42) | ((uint64_t)e << 56);
            uint64_t hi = (e >> 8) | ((uint64_t)f << 6) | ((uint64_t)g << 20) | ((uint64_t)hh << 34);
            cx_st32(d, (uint32_t)lo);
            cx_st32(d + 4, (uint32_t)(lo >> 32));
            cx_st32(d + 8, (uint32_t)hi);
            uint16_t t = (uint16_t)(hi >> 32);
            memcpy(d + 12, &t, 2);
        }
    }
}

static void cx_encode_one(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    uint32_t t0 = get_ms_clock();
    cx_log("==== v31 CRX encode (repack straight from live frame), build %s, lv=%d movie=%d allow=%d", build_version, lv, is_movie_mode(), cx_allow);
    FILE *f = 0;
    int raw_started = 0, rd_started = 0, leak = 0, flag_touched = 0;
    uint32_t mgr = 0;
    void *ob_lo = 0, *ob_hi = 0;            /* v22: our own encoder output regions (never freed once algsmgr has seen them) */
    int ob_used = 0;
    char res[140] = "BUG: exited without a reason (see CRXPRB.LOG)";

    if (!cx_allow) { snprintf(res, sizeof(res), "switch 'CRX probe: allow encoder' ON first"); goto out; }
    if (RECORDING) { snprintf(res, sizeof(res), "stop recording first"); goto out; }
    if (!cx_check(&mgr)) { snprintf(res, sizeof(res), "candidates not confirmed, encoder NOT called"); goto out; }
    if (!rp_need_lv()) { snprintf(res, sizeof(res), "enter LiveView first"); goto out; }

    f = rp_open_log();
    {   int was = rp_enable_lv_raw; rp_enable_lv_raw = 1; rp_lv_raw_start(f); rp_enable_lv_raw = was; raw_started = 1; }

    struct rp_geom g; rp_get_geom(&g);
    cx_log("geometry %dx%d buf %08X pitch %d valid %d", g.w, g.h, g.buf, g.pitch, g.valid);
    if (!g.valid || g.w > 4095 || (g.w & 7) || (g.h & 1) || g.pitch != g.w * 14 / 8)
    { snprintf(res, sizeof(res), "geometry %dx%d not allowed in this probe", g.w, g.h); goto out; }
    uint32_t w = g.w, h = g.h, pitch = g.pitch, rawbytes = pitch * h;

    /* never Canon's live buffer: redirect, then park Canon on buffer 1 so buffer 0 is frozen */
    rp_rec_zc_run = 0; rp_rd_n = 2;       /* v22: frozen frame + parking buffer is all this test needs (saves 4 MB) */
    if (!rp_rd_start(f, &g)) { snprintf(res, sizeof(res), "raw redirect not confirmed, nothing encoded"); goto out; }
    rd_started = 1;
    msleep(250);
    if (!rp_rd_switch(1)) { snprintf(res, sizeof(res), "could not park Canon on buffer 1"); goto out; }
    msleep(200);
    uint32_t b0 = rp_rd_buf[0], b1 = rp_rd_buf[1];
    uint32_t s1 = cx_sum(b0, pitch, h); msleep(100);
    uint32_t s2 = cx_sum(b0, pitch, h); msleep(100);
    uint32_t s3 = cx_sum(b0, pitch, h);
    uint32_t l1 = cx_sum(b1, pitch, h); msleep(100);
    uint32_t l2 = cx_sum(b1, pitch, h);
    int frozen = s1 == s2 && s2 == s3;
    cx_log("frozen buffer %08X sums %08X %08X %08X -> %s | live buffer %08X sums %08X %08X (%s)", b0, s1, s2, s3,
           frozen ? "FROZEN" : "still changing", b1, l1, l2, l1 == l2 ? "static?" : "changing");
    cx_log("frozen frame first words %08X %08X %08X %08X", MEM(b0), MEM(b0 + 4), MEM(b0 + 8), MEM(b0 + 12));
    if (!frozen || s1 == 0) { snprintf(res, sizeof(res), "frame not frozen/empty, nothing encoded"); goto out; }

    /* encoder id 0 keeps the size/depth of the first encode until its flag is cleared; if Canon already
     * configured it (a photo was taken), clear it so ours takes effect, and always clear it afterwards */
    uint32_t fl0 = MEM(mgr + CX_F_INIT);
    cx_log("encoder id 0 init flag before: %d, counters %d/%d", fl0, MEM(mgr + CX_F_CNT0), MEM(mgr + CX_F_CNT1));
    if (fl0) { msleep(100); MEM(mgr + CX_F_INIT) = 0; flag_touched = 1; cx_log("  cleared id 0 init flag (re-init with our size)"); }
    flag_touched = 1;   /* algsmgr will set it during our encode: clear it afterwards either way */

    /* v22: output memory. Canon's resource manager sends an empty table in LiveView movie mode (see above),
     * so two regions of ours go into the table if (and only if) it arrives empty. */
    cx_tab_dump(mgr, "before");
    ob_lo = fio_malloc(CX_OUT_BYTES + 4096);
    ob_hi = fio_malloc(CX_OUT_BYTES + 4096);
    if (!ob_lo || !ob_hi)
    {
        cx_log("output regions: alloc failed (%08X %08X)", (uint32_t)ob_lo, (uint32_t)ob_hi);
        if (ob_lo) fio_free(ob_lo);
        if (ob_hi) fio_free(ob_hi);
        ob_lo = ob_hi = 0;
        snprintf(res, sizeof(res), "no memory for encoder output regions");
        goto out;
    }
    uint32_t olo = ((uint32_t)UNCACHEABLE(ob_lo) + 4095) & ~4095u, ohi = ((uint32_t)UNCACHEABLE(ob_hi) + 4095) & ~4095u;
    memset((void *)olo, 0, CX_OUT_BYTES);
    memset((void *)ohi, 0, CX_OUT_BYTES);
    cx_inj_lo = olo; cx_inj_hi = ohi; cx_inj_size = CX_OUT_BYTES;
    cx_inj_hit = cx_inj_calls = 0;
    int hr = cx_hook_install();
    cx_log("output regions: lower %08X upper %08X size %08X (zeroed); CBR hook %s (%d)", olo, ohi, CX_OUT_BYTES, hr ? "FAILED" : "installed", hr);
    if (hr) { snprintf(res, sizeof(res), "CBR hook not installed (%d)%s, encoder NOT called", hr, (hr & 0x800) ? " (pages used up: restart)" : ""); goto out; }
    cx_inj_armed = 1;
    ob_used = 1;

    uint32_t desc[11] = { 0, w, h, 0, 0, 14, rp_rd_val(0), w, 0, 0, 0 };   /* type 0 = lossless CR3, 14-bit; line in pixels */
    uint32_t enc_ms = 0, total = 0;
    char why[64] = "";
    {   /* keep the original frame (Canon layout) for offline checking, before it is repacked */
        FILE *o = FIO_CreateFile(CX_RAW_FILE);
        if (o) { int wr = FIO_WriteFile(o, (void *)b0, rawbytes); cx_log("wrote raw frame (Canon layout): %d of %d", wr, rawbytes); FIO_CloseFile(o); }
    }
    if ((w & 7) || pitch != w * 14 / 8) { snprintf(res, sizeof(res), "row size %d not repackable", pitch); goto out; }
    uint32_t tr0 = get_ms_clock();
    cx_repack_lsb14(b0, pitch, w, h);
    s1 = cx_sum(b0, pitch, h);
    cx_log("frame repacked in place to LSB-first 14-bit in %d ms (first words %08X %08X)", (int)(get_ms_clock() - tr0), MEM(b0), MEM(b0 + 4));
    int rr = cx_run(mgr, desc, "A lsb14", &enc_ms);
    cx_tab_dump(mgr, "after A");
    if (rr == 2) { snprintf(res, sizeof(res), "StartEncode failed"); goto out; }
    if (rr == 1)
    {
        leak = 1;
        snprintf(res, sizeof(res), "TIMEOUT: no callback after answering, restart the camera");
        goto out;
    }
    {
        int cr = cx_collect(mgr, "A lsb14", CX_ENC_FILE, "ML/LOGS/CRXLO.BIN", "ML/LOGS/CRXHI.BIN", w, h, pitch, desc[6], frozen, enc_ms, &total, why, sizeof(why));
        uint32_t s4 = cx_sum(b0, pitch, h);
        cx_log("frame unchanged after encode: %s", s4 == s1 ? "yes" : "NO");
        if (cr) { snprintf(res, sizeof(res), "A: %s", why[0] ? why : "collect failed"); leak = (cr == -1); goto out; }
        uint32_t bpp100 = (uint32_t)((uint64_t)total * 800 / (w * h));
        cx_log("A lsb14: compressed %d B (%d.%02d bits/px) vs raw %d B (14 bit packed = 14.00 bits/px)", total, bpp100 / 100, bpp100 % 100, rawbytes);
        snprintf(res, sizeof(res), "lossless %d.%02d bpp, %d pct of raw", bpp100 / 100, bpp100 % 100, (int)((uint64_t)total * 100 / rawbytes));
        cx_log("first frame: %d.%02d bpp = %d pct of raw; encoder time (callback minus our answer) see log above", bpp100 / 100, bpp100 % 100, (int)((uint64_t)total * 100 / rawbytes));

        /* v27: the whole per-frame chain on 12 LIVE frames (Canon keeps writing buffer 1): copy to cached RAM, repack in cached
         * RAM, copy into the frozen buffer, encode, free. Times are logged per frame and summed. */
        {
            const int NF = 12;
            void *m1 = fio_malloc(rawbytes + 64), *m2 = fio_malloc(rawbytes + 64);
            if (!m1 || !m2) { cx_log("multi-frame: no memory for the two cached work buffers (%08X %08X)", (uint32_t)m1, (uint32_t)m2); if (m1) fio_free(m1); if (m2) fio_free(m2); snprintf(res + strlen(res), sizeof(res) - strlen(res), "; multi: no memory"); }
            else
            {
                uint32_t s_cp = 0, s_rp = 0, s_wb = 0, s_en = 0, s_sz = 0, s_all = 0;
                int done = 0, stuck = 0;
                uint32_t m1c = (uint32_t)CACHEABLE(m1), m2c = (uint32_t)CACHEABLE(m2);
                uint32_t b1c = (uint32_t)CACHEABLE(b1);
                uint32_t desc_saved = desc[6];
                /* encoder address uses the same alias rule as the redirect buffers */
                uint32_t m2_enc = (rp_rd_orig & 0x40000000) ? (uint32_t)UNCACHEABLE(m2) : m2c;
                {   /* one-shot speed comparison on the live Canon-layout frame */
                    uint32_t t0b = get_ms_clock();
                    memcpy(m1, (void *)b1, rawbytes);
                    uint32_t t1b = get_ms_clock();
                    rp_dcache_clean_inv(b1c, rawbytes);
                    memcpy((void *)m1c, (void *)b1c, rawbytes);
                    uint32_t t2b = get_ms_clock();
                    cx_repack_to((uint32_t)m2, (uint32_t)m1, pitch, w, h);
                    uint32_t t3b = get_ms_clock();
                    cx_repack_fast((uint8_t *)m2c, (const uint8_t *)m1c, pitch, w, h);
                    uint32_t t4b = get_ms_clock();
                    cx_log("speed: memcpy uncached %d ms, memcpy cached %d ms, repack uncached %d ms, repack cached fast %d ms",
                           (int)(t1b - t0b), (int)(t2b - t1b), (int)(t3b - t2b), (int)(t4b - t3b));
                }
                desc[6] = m2_enc;
                uint32_t t_all = get_ms_clock();
                for (int fi = 0; fi < NF; fi++)
                {
                    uint32_t ta = get_ms_clock();
                    if (fi == NF - 1)
                    {   /* keep the source frame for the offline check, outside the timed repack */
                        rp_dcache_clean_inv(b1c, rawbytes);
                        memcpy((void *)m1c, (void *)b1c, rawbytes);
                        rp_dcache_clean_inv(m1c, rawbytes);
                    }
                    uint32_t tb = get_ms_clock();
                    rp_dcache_clean_inv(b1c, rawbytes);
                    cx_repack_fast((uint8_t *)m2c, (const uint8_t *)b1c, pitch, w, h);   /* v31: repack straight from the live frame */
                    uint32_t tc = get_ms_clock();
                    rp_dcache_clean_inv(m2c, rawbytes);     /* encoder DMA reads RAM, not the cache */
                    uint32_t td = get_ms_clock();           /* copy-out replaced by cache clean; encoder reads m2 directly */
                    if (fi == NF - 1)
                    {
                        rp_dcache_clean_inv(m1c, rawbytes);   /* m1 was written through the cacheable alias */
                        FILE *o = FIO_CreateFile("ML/LOGS/CRXRAW2.BIN");
                        if (o) { FIO_WriteFile(o, m1, rawbytes); FIO_CloseFile(o); }
                        cx_quiet = 0;
                    }
                    else cx_quiet = 1;
                    uint32_t em = 0, tot = 0;
                    char wy[64] = "";
                    int r2 = cx_run(mgr, desc, "F", &em);
                    if (r2) { stuck = 1; cx_log("frame %d: encode %s", fi, r2 == 1 ? "TIMEOUT" : "start failed"); break; }
                    int c2 = cx_collect(mgr, "F", "ML/LOGS/CRXENC2.BIN", "ML/LOGS/CRXLO2.BIN", "ML/LOGS/CRXHI2.BIN", w, h, pitch, desc[6], 0, em, &tot, wy, sizeof(wy));
                    cx_quiet = 0;
                    if (c2) { cx_log("frame %d: collect failed: %s", fi, wy); break; }
                    uint32_t te2 = get_ms_clock();
                    cx_log("frame %d: pre %d ms, repack-from-live %d ms, cache-clean %d ms, encode %d ms, %d B (%d.%02d bpp), frame total %d ms", fi,
                           (int)(tb - ta), (int)(tc - tb), (int)(td - tc), (int)em, tot, (int)((uint64_t)tot * 800 / (w * h) / 100), (int)((uint64_t)tot * 800 / (w * h) % 100), (int)(te2 - ta));
                    s_cp += tb - ta; s_rp += tc - tb; s_wb += td - tc; s_en += em; s_sz += tot; s_all += te2 - ta; done++;
                }
                desc[6] = desc_saved;
                cx_quiet = 0;
                uint32_t wall = get_ms_clock() - t_all;
                if (done)
                {
                    uint32_t avg = s_sz / done, bpa = (uint32_t)((uint64_t)avg * 800 / (w * h));
                    cx_log("multi-frame: %d frames in %d ms wall; averages: pre %d, repack-from-live %d, cache-clean %d, encode %d ms, frame %d ms; %d B = %d.%02d bpp",
                           done, wall, s_cp / done, s_rp / done, s_wb / done, s_en / done, s_all / done, avg, bpa / 100, bpa % 100);
                    snprintf(res + strlen(res), sizeof(res) - strlen(res), "; %d frames: encode %d ms, cpu %d ms/frame, avg %d.%02d bpp",
                             done, s_en / done, (s_cp + s_rp + s_wb) / done, bpa / 100, bpa % 100);
                }
                if (stuck) { leak = 1; snprintf(res + strlen(res), sizeof(res) - strlen(res), "; STUCK at frame %d", done); }
                else { fio_free(m1); fio_free(m2); }
            }
        }
        snprintf(res + strlen(res), sizeof(res) - strlen(res), " - restart the camera");
    }

out:
    cx_hook_remove();
    if (!ob_used && ob_lo) { fio_free(ob_lo); fio_free(ob_hi); }      /* never shown to algsmgr */
    if (ob_used) cx_log("encoder output regions %08X / %08X kept allocated on purpose (algsmgr has them in its list): restart the camera before taking photos", cx_inj_lo, cx_inj_hi);
    if (flag_touched && mgr)
    {
        msleep(100);
        if (!leak) { MEM(mgr + CX_F_INIT) = 0; cx_log("encoder id 0 config released (init flag cleared for Canon's next encode)"); }
        else cx_log("encoder in unknown state: init flag left alone, restart the camera");
    }
    if (rd_started)
    {
        if (leak)
        {   /* encoder may still read buffer 0: give Canon its pointer back but never free our buffers */
            MEM(rp_rd_addr) = rp_rd_orig;
            rp_rd_wait_dest(rp_rd_orig, 500);
            rp_rd_active = 0;
            for (int i = 0; i < RP_RD_MAXBUF; i++) rp_rd_mem[i] = 0;
            cx_log("redirect restored, buffers leaked on purpose");
        }
        else rp_rd_stop(f);
    }
    if (raw_started) rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    cx_log("done in %d ms: %s", get_ms_clock() - t0, res);
    NotifyBox(6000, "CRX probe: %s", res);
    rp_busy = 0;
}

/* ---- v32 (variant 17): read-only trace of Canon's own CRX encode requests (stills CR3) ----
 * ROM facts (addresses only):
 *   ALGSMGR_StartEncode E0795850 has exactly two callers, both in ImageCodecExec.c:
 *     E083E60C (plain raw / CRAW, types 0,4,6,8) and E083E6B0 (DP raw, types 1,5,7,9).
 *   Both build the 32-byte descriptor on the stack:
 *     +0x00 type, +0x04 width, +0x08 height, +0x0C/+0x10 offsets, +0x14 bit depth (14),
 *     +0x18 input address, +0x1C line (pixels).
 *   Our probe calls E0795850 directly, so these two wrappers only ever see Canon's own requests.
 * Each wrapper starts with 8 bytes on an instruction boundary (push.w; mov; sub sp), so an
 * 8-byte function hook fits. The hook records and replays those 3 instructions unchanged.
 * Nothing is written to files from the hook: records stay in RAM until "save". */
#define CT_A_WRAP0   0xE083E60Cu
#define CT_A_WRAP1   0xE083E6B0u
#define CT_NREC      8
#define CT_SAMPLE    16384
#define CT_LOG       "ML/LOGS/CRXTRC.LOG"

struct ct_rec
{
    uint32_t used, which, t, arg0, arg1, arg2;
    uint32_t in_addr, sel4, sel8;
    uint32_t ctx, cw, ch, cline, off0, off1;
    uint32_t dpw, dph, dpline, dpoff0, dpoff1;
    uint32_t pack_wr3, pack_wr2, pack_cfg[5];
    uint32_t movie, lvf, smode, sample_len, sum;
    uint32_t head[16];
};
static struct ct_rec *ct_recs;       /* CT_NREC records, fio_malloc (bss headroom is small) */
static uint8_t *ct_samples;          /* CT_NREC * CT_SAMPLE, fio_malloc, never freed (hooks may still be live) */
static volatile int ct_n, ct_armed;
static int ct_on;
static struct patch ct_patch[2];
static uint8_t ct_code[2][8];

void ct_note(uint32_t which, uint32_t a0, uint32_t a1, uint32_t a2)
{
    if (!ct_armed || !ct_recs) return;
    int i = ct_n;
    if (i >= CT_NREC) return;
    ct_n = i + 1;
    struct ct_rec *r = &ct_recs[i];
    memset(r, 0, sizeof(*r));
    r->used = 1; r->which = which; r->t = get_ms_clock();
    r->arg0 = a0; r->arg1 = a1; r->arg2 = a2;
    r->movie = is_movie_mode(); r->lvf = lv; r->smode = shooting_mode;
    if (a0 >= 0x1000 && a0 < 0x80000000)
    {
        r->in_addr = MEM(a0);
        r->sel4 = MEM(a0 + 4);
        r->sel8 = MEM(a0 + 8);
    }
    uint32_t ctx = MEM(0xB424);
    r->ctx = ctx;
    if (ctx >= 0x1000 && ctx < 0xF0000000)
    {
        r->cw = MEM(ctx + 0x1B8); r->ch = MEM(ctx + 0x1BC); r->cline = MEM(ctx + 0x28);
        r->off0 = MEM(ctx + 0x280); r->off1 = MEM(ctx + 0x284);
        r->dpw = MEM(ctx + 0x2A0); r->dph = MEM(ctx + 0x2A4); r->dpline = MEM(ctx + 0x208);
        r->dpoff0 = MEM(ctx + 0x368); r->dpoff1 = MEM(ctx + 0x36C);
    }
    r->pack_wr2 = MEM(0xD0422124);
    r->pack_wr3 = MEM(0xD0422224);
    for (int k = 0; k < 5; k++) r->pack_cfg[k] = MEM(0x127AC + 4 * k);

    uint32_t a = r->in_addr;
    if (a && a < 0xF0000000)
    {
        uint32_t c = (uint32_t)CACHEABLE(a);
        rp_dcache_clean_inv(c, CT_SAMPLE);
        for (int k = 0; k < 16; k++) r->head[k] = MEM(c + 4 * k);
        uint32_t s = 0;
        for (int k = 0; k < CT_SAMPLE; k += 4) s += MEM(c + k);
        r->sum = s;
        if (ct_samples)
        {
            memcpy(ct_samples + i * CT_SAMPLE, (void *)c, CT_SAMPLE);
            r->sample_len = CT_SAMPLE;
        }
    }
}

void __attribute__((noinline, naked, aligned(4))) ct_hook0(void)
{
    asm volatile(
        "push {r0, r1, r2, r3, r12, lr}\n"
        "mov  r3, r2\n"
        "mov  r2, r1\n"
        "mov  r1, r0\n"
        "movs r0, #0\n"
        "ldr  r12, =ct_note\n"
        "blx  r12\n"
        "pop  {r0, r1, r2, r3, r12, lr}\n"
        "push.w {r4, r5, r6, r7, r8, sb, sl, lr}\n"
        "mov  sb, r2\n"
        "sub  sp, #0x20\n"
        "ldr  pc, =0xE083E615\n"
        ".ltorg\n");
}

void __attribute__((noinline, naked, aligned(4))) ct_hook1(void)
{
    asm volatile(
        "push {r0, r1, r2, r3, r12, lr}\n"
        "mov  r3, r2\n"
        "mov  r2, r1\n"
        "mov  r1, r0\n"
        "movs r0, #1\n"
        "ldr  r12, =ct_note\n"
        "blx  r12\n"
        "pop  {r0, r1, r2, r3, r12, lr}\n"
        "push.w {r4, r5, r6, r7, r8, sb, lr}\n"
        "mov  r8, r2\n"
        "sub  sp, #0x24\n"
        "ldr  pc, =0xE083E6B9\n"
        ".ltorg\n");
}

static void ct_arm(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    cx_log("==== v32 Canon CRX encode trace (read-only), build %s, lv=%d movie=%d", build_version, lv, is_movie_mode());
    if (ct_on) { cx_log("trace already armed, %d records so far", ct_n); NotifyBox(2000, "Trace already armed (%d records)", ct_n); rp_busy = 0; return; }
    static const uint8_t want[2][8] = {
        { 0x2d, 0xe9, 0xf0, 0x47, 0x91, 0x46, 0x88, 0xb0 },
        { 0x2d, 0xe9, 0xf0, 0x43, 0x90, 0x46, 0x89, 0xb0 },
    };
    uint32_t addr[2] = { CT_A_WRAP0, CT_A_WRAP1 };
    for (int i = 0; i < 2; i++)
        if (memcmp((void *)addr[i], want[i], 8))
        {
            cx_log("wrapper %d at %08X: unexpected bytes, trace NOT armed", i, addr[i]);
            NotifyBox(4000, "Trace: unexpected code at %08X, not armed", addr[i]);
            rp_busy = 0; return;
        }
    if (!ct_recs) ct_recs = fio_malloc(CT_NREC * sizeof(struct ct_rec));
    if (!ct_samples) ct_samples = fio_malloc(CT_NREC * CT_SAMPLE);
    cx_log("record buffer %08X, sample buffer %08X", (uint32_t)ct_recs, (uint32_t)ct_samples);
    if (!ct_recs) { NotifyBox(4000, "Trace: no memory for records"); rp_busy = 0; return; }
    memset(ct_recs, 0, CT_NREC * sizeof(struct ct_rec));
    ct_n = 0;
    struct function_hook_patch fp[2] = {
        { .patch_addr = CT_A_WRAP0, .orig_content = { 0x2d, 0xe9, 0xf0, 0x47, 0x91, 0x46, 0x88, 0xb0 },
          .target_function_addr = (uint32_t)ct_hook0, .description = "ImageCodec StartEncode wrapper (raw/CRAW) trace" },
        { .patch_addr = CT_A_WRAP1, .orig_content = { 0x2d, 0xe9, 0xf0, 0x43, 0x90, 0x46, 0x89, 0xb0 },
          .target_function_addr = (uint32_t)ct_hook1, .description = "ImageCodec StartEncode wrapper (DP raw) trace" },
    };
    memset(ct_patch, 0, sizeof(ct_patch));
    for (int i = 0; i < 2; i++)
        if (convert_f_patch_to_patch(&fp[i], &ct_patch[i], ct_code[i]))
        { cx_log("trace hook %d convert failed", i); NotifyBox(4000, "Trace hook convert failed"); rp_busy = 0; return; }
    for (int i = 0; i < 2; i++)
    {
        int r = apply_patches(&ct_patch[i], 1);
        cx_log("trace hook %d at %08X result %d", i, addr[i], r);
        if (r != E_PATCH_OK)
        {
            while (--i >= 0) unpatch_memory(addr[i]);
            NotifyBox(4000, "Trace hook failed (%d)%s", r, (r & 0x800) ? " pages used up: restart" : "");
            rp_busy = 0; return;
        }
    }
    ct_on = 1;
    ct_armed = 1;
    cx_log("trace armed: take RAW photos now, then run 'CRX trace Canon encode (save)'");
    NotifyBox(4000, "Trace armed. Take 2-3 RAW photos, then save trace.");
    rp_busy = 0;
}

static void ct_save(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    ct_armed = 0;
    msleep(200);
    int n = ct_n;
    if (n > CT_NREC) n = CT_NREC;
    FILE *f = FIO_CreateFile(CT_LOG);
    char buf[240];
    #define CTW(...) do { if (f) { int l = snprintf(buf, sizeof(buf), __VA_ARGS__); FIO_WriteFile(f, buf, l); } } while (0)
    CTW("v32 Canon CRX encode trace, build %s, armed=%d, records=%d\n", build_version, ct_on, n);
    for (int i = 0; i < n; i++)
    {
        struct ct_rec *r = &ct_recs[i];
        CTW("[%d] t=%d wrapper=%s args %08X %08X %08X movie=%d lv=%d shoot=%d\n", i, r->t,
            r->which ? "E083E6B0 DP" : "E083E60C raw", r->arg0, r->arg1, r->arg2, r->movie, r->lvf, r->smode);
        CTW("    input addr %08X sel+4 %d sel+8 %d\n", r->in_addr, r->sel4, r->sel8);
        CTW("    ctx %08X raw: w %d h %d line %d off %d %d | dp: w %d h %d line %d off %d %d\n", r->ctx,
            r->cw, r->ch, r->cline, r->off0, r->off1, r->dpw, r->dph, r->dpline, r->dpoff0, r->dpoff1);
        CTW("    pack ch2 %08X ch3 %08X cfg127AC %08X %08X %08X %08X %08X\n", r->pack_wr2, r->pack_wr3,
            r->pack_cfg[0], r->pack_cfg[1], r->pack_cfg[2], r->pack_cfg[3], r->pack_cfg[4]);
        CTW("    sample %d B sum %08X head:", r->sample_len, r->sum);
        for (int k = 0; k < 16; k++) CTW(" %08X", r->head[k]);
        CTW("\n");
        if (ct_samples && r->sample_len)
        {
            char nm[40];
            snprintf(nm, sizeof(nm), "ML/LOGS/CRXIN%d.BIN", i);
            FILE *o = FIO_CreateFile(nm);
            if (o) { FIO_WriteFile(o, ct_samples + i * CT_SAMPLE, r->sample_len); FIO_CloseFile(o); }
        }
    }
    if (f) FIO_CloseFile(f);
    #undef CTW
    if (ct_on)
    {
        unpatch_memory(CT_A_WRAP0);
        unpatch_memory(CT_A_WRAP1);
        ct_on = 0;
    }
    cx_log("trace saved: %d records -> ML/LOGS/CRXTRC.LOG, hooks removed", n);
    NotifyBox(4000, "Trace saved: %d Canon encode calls", n);
    rp_busy = 0;
}


/* ---- v33 (variant 18): does Canon's raw EDMAC write LSB-first 14-bit when pack word1 (0x127B0) is 0? ----
 * probe36 (variant 17 trace): Canon's own stills CR3 encode input is a plain LSB-first 14-bit bitstream, and the
 * stills pack registers read C0000021 (bit 20 = 0). LiveView's pack config 0x127AC = {0,1,2,1,0}; word1 (0x127B0) = 1
 * goes to bit 20 (E054B912: word1 << 20). Hypothesis: word1 = 0 makes LiveView ch 3 write LSB-first 14-bit.
 * Test: redirect ch 3 (as v31), set 0x127B0 = 0, wait 3 frames, freeze one frame in buffer 0, restore 0x127B0 at once
 * (also on every error path), save the frame, decode its optical black both ways, and encode it with no CPU repack
 * and no cache clean (v29 RscMgr bypass). */
#define HW_PACK_W1 0x127B0
static int hw_w1_changed;
static uint32_t hw_w1_orig;

static void hw_w1_restore(void)
{
    if (!hw_w1_changed) return;
    MEM(UNCACHEABLE(HW_PACK_W1)) = hw_w1_orig;
    hw_w1_changed = 0;
    cx_log("pack word1 127B0 restored to %d (now %d), pack ch3 %08X", hw_w1_orig, MEM(UNCACHEABLE(HW_PACK_W1)), MEM(0xD0422224));
}

static uint32_t hw_getbits(uint32_t base, uint32_t bit, int n, int lsb)
{
    uint32_t v = 0;
    for (int k = 0; k < n; k++, bit++)
    {
        uint32_t b;
        if (lsb) b = (MEM(base + (bit >> 3)) >> (bit & 7)) & 1;                 /* plain little-endian LSB-first stream */
        else
        {   /* Canon LiveView raw_pixblock: MSB-first inside little-endian 16-bit words */
            uint32_t byte = (bit >> 4) * 2 + 1 - ((bit >> 3) & 1);
            b = (MEM(base + byte) >> (7 - (bit & 7))) & 1;
        }
        if (lsb) v |= b << k;                                                    /* LSB-first stream: first bit is the pixel's LSB */
        else v = (v << 1) | b;                                                   /* MSB-first stream: first bit is the pixel's MSB */
    }
    return v;
}

/* optical black stats of one frame decoded as LSB-first (lsb=1) or Canon LiveView layout (lsb=0) */
static void hw_ob_stats(uint32_t base, uint32_t pitch, int lsb, int *mean, int *dev)
{
    int n = 0, sum = 0, d = 0;
    for (int y = 8; y < 32; y += 2)
        for (int x = 8; x < 80; x += 4) { sum += hw_getbits(base + y * pitch, x * 14, 14, lsb); n++; }
    *mean = n ? sum / n : -1;
    for (int y = 8; y < 32; y += 2)
        for (int x = 8; x < 80; x += 4) { int e = (int)hw_getbits(base + y * pitch, x * 14, 14, lsb) - *mean; d += e < 0 ? -e : e; }
    *dev = n ? d / n : -1;
}

static void cx_hw_lsb_test(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    uint32_t t0 = get_ms_clock();
    cx_log("==== v33 CRX HW LSB-first test (pack word1 127B0 -> 0, no CPU repack), build %s, lv=%d movie=%d allow=%d", build_version, lv, is_movie_mode(), cx_allow);
    FILE *f = 0;
    int raw_started = 0, rd_started = 0, leak = 0, flag_touched = 0;
    uint32_t mgr = 0;
    void *ob_lo = 0, *ob_hi = 0;
    int ob_used = 0;
    char res[140] = "BUG: exited without a reason (see CRXPRB.LOG)";
    hw_w1_changed = 0;

    if (!cx_allow) { snprintf(res, sizeof(res), "switch 'CRX probe: allow encoder' ON first"); goto out; }
    if (RECORDING) { snprintf(res, sizeof(res), "stop recording first"); goto out; }
    if (ct_on) { snprintf(res, sizeof(res), "save the Canon encode trace first"); goto out; }
    if (!cx_check(&mgr)) { snprintf(res, sizeof(res), "candidates not confirmed, encoder NOT called"); goto out; }
    if (!rp_need_lv()) { snprintf(res, sizeof(res), "enter LiveView first"); goto out; }

    f = rp_open_log();
    {   int was = rp_enable_lv_raw; rp_enable_lv_raw = 1; rp_lv_raw_start(f); rp_enable_lv_raw = was; raw_started = 1; }

    struct rp_geom g; rp_get_geom(&g);
    cx_log("geometry %dx%d buf %08X pitch %d valid %d", g.w, g.h, g.buf, g.pitch, g.valid);
    if (!g.valid || g.w > 4095 || (g.w & 7) || (g.h & 1) || g.pitch != g.w * 14 / 8)
    { snprintf(res, sizeof(res), "geometry %dx%d not allowed in this probe", g.w, g.h); goto out; }
    uint32_t w = g.w, h = g.h, pitch = g.pitch, rawbytes = pitch * h;

    rp_rec_zc_run = 0; rp_rd_n = 2;
    if (!rp_rd_start(f, &g)) { snprintf(res, sizeof(res), "raw redirect not confirmed, nothing changed"); goto out; }
    rd_started = 1;
    msleep(250);
    uint32_t b0 = rp_rd_buf[0], b1 = rp_rd_buf[1];

    /* reference: optical black of the normal LiveView frame (Canon layout) */
    int m_msb, d_msb, m_lsb, d_lsb;
    hw_ob_stats(b0, pitch, 0, &m_msb, &d_msb);
    hw_ob_stats(b0, pitch, 1, &m_lsb, &d_lsb);
    cx_log("before: OB as Canon LV layout mean %d dev %d | as LSB-first mean %d dev %d", m_msb, d_msb, m_lsb, d_lsb);
    int ref_black = m_msb;

    hw_w1_orig = MEM(UNCACHEABLE(HW_PACK_W1));
    cx_log("before: pack word1 127B0 = %d, bit depth word 127B4 = %d, cfg127AC %08X %08X %08X %08X %08X, pack ch2 %08X ch3 %08X",
           hw_w1_orig, MEM(UNCACHEABLE(0x127B4)), MEM(0x127AC), MEM(0x127B0), MEM(0x127B4), MEM(0x127B8), MEM(0x127BC),
           MEM(0xD0422124), MEM(0xD0422224));
    if (hw_w1_orig != 1) { snprintf(res, sizeof(res), "pack word1 127B0 is %d, not 1: nothing changed", hw_w1_orig); goto out; }

    hw_w1_changed = 1;
    MEM(UNCACHEABLE(HW_PACK_W1)) = 0;
    uint32_t c0 = rp_ctr(); int tw = get_ms_clock();
    while (rp_ctr() - c0 < 3 && get_ms_clock() - tw < 1000) msleep(2);
    uint32_t passed = rp_ctr() - c0;
    cx_log("during: pack word1 127B0 = %d, %d frames passed, pack ch2 %08X ch3 %08X", MEM(UNCACHEABLE(HW_PACK_W1)), (int)passed,
           MEM(0xD0422124), MEM(0xD0422224));

    /* freeze buffer 0: send the next frames to buffer 1 */
    int sw = rp_rd_switch(1);
    msleep(120);
    hw_w1_restore();
    msleep(150);
    cx_log("after: pack word1 127B0 = %d, pack ch2 %08X ch3 %08X, switch to buffer 1 %s", MEM(UNCACHEABLE(HW_PACK_W1)),
           MEM(0xD0422124), MEM(0xD0422224), sw ? "ok" : "FAILED");
    if (!sw) { snprintf(res, sizeof(res), "could not park Canon on buffer 1"); goto out; }
    if (passed < 2) { snprintf(res, sizeof(res), "only %d frames while word1=0", (int)passed); goto out; }

    uint32_t s1 = cx_sum(b0, pitch, h); msleep(100);
    uint32_t s2 = cx_sum(b0, pitch, h);
    int frozen = s1 == s2 && s1 != 0;
    cx_log("buffer 0 %08X sums %08X %08X -> %s, first words %08X %08X %08X %08X", b0, s1, s2, frozen ? "FROZEN" : "still changing",
           MEM(b0), MEM(b0 + 4), MEM(b0 + 8), MEM(b0 + 12));
    if (!frozen) { snprintf(res, sizeof(res), "frame not frozen, nothing encoded"); goto out; }

    {
        FILE *o = FIO_CreateFile("ML/LOGS/CRXHWRAW.BIN");
        if (o) { int wr = FIO_WriteFile(o, (void *)b0, rawbytes); cx_log("wrote ML/LOGS/CRXHWRAW.BIN (frame captured with word1=0): %d of %d", wr, rawbytes); FIO_CloseFile(o); }
    }
    hw_ob_stats(b0, pitch, 0, &m_msb, &d_msb);
    hw_ob_stats(b0, pitch, 1, &m_lsb, &d_lsb);
    int lsb_ok = ABS(m_lsb - ref_black) <= 40 && d_lsb <= 40;
    int msb_ok = ABS(m_msb - ref_black) <= 40 && d_msb <= 40;
    const char *layout = lsb_ok && !msb_ok ? "LSB-first" : msb_ok && !lsb_ok ? "Canon LV layout" : lsb_ok ? "both plausible" : "neither";
    cx_log("captured frame: OB reference %d | as LSB-first mean %d dev %d | as Canon LV layout mean %d dev %d -> %s",
           ref_black, m_lsb, d_lsb, m_msb, d_msb, layout);
    /* also check the live buffer 1 after restore: should be Canon layout again */
    {
        int a, b, c, d;
        hw_ob_stats(b1, pitch, 0, &a, &b); hw_ob_stats(b1, pitch, 1, &c, &d);
        cx_log("live buffer 1 after restore: OB as Canon LV layout mean %d dev %d | as LSB-first mean %d dev %d", a, b, c, d);
    }

    uint32_t fl0 = MEM(mgr + CX_F_INIT);
    cx_log("encoder id 0 init flag before: %d, counters %d/%d", fl0, MEM(mgr + CX_F_CNT0), MEM(mgr + CX_F_CNT1));
    if (fl0) { msleep(100); MEM(mgr + CX_F_INIT) = 0; cx_log("  cleared id 0 init flag (re-init with our size)"); }
    flag_touched = 1;

    cx_tab_dump(mgr, "before");
    ob_lo = fio_malloc(CX_OUT_BYTES + 4096);
    ob_hi = fio_malloc(CX_OUT_BYTES + 4096);
    if (!ob_lo || !ob_hi)
    {
        cx_log("output regions: alloc failed (%08X %08X)", (uint32_t)ob_lo, (uint32_t)ob_hi);
        if (ob_lo) fio_free(ob_lo);
        if (ob_hi) fio_free(ob_hi);
        ob_lo = ob_hi = 0;
        snprintf(res, sizeof(res), "no memory for encoder output regions");
        goto out;
    }
    uint32_t olo = ((uint32_t)UNCACHEABLE(ob_lo) + 4095) & ~4095u, ohi = ((uint32_t)UNCACHEABLE(ob_hi) + 4095) & ~4095u;
    memset((void *)olo, 0, CX_OUT_BYTES);
    memset((void *)ohi, 0, CX_OUT_BYTES);
    cx_inj_lo = olo; cx_inj_hi = ohi; cx_inj_size = CX_OUT_BYTES;
    cx_inj_hit = cx_inj_calls = 0;
    int hr = cx_hook_install();
    cx_log("output regions: lower %08X upper %08X size %08X (zeroed); CBR hook %s (%d)", olo, ohi, CX_OUT_BYTES, hr ? "FAILED" : "installed", hr);
    if (hr) { snprintf(res, sizeof(res), "CBR hook not installed (%d)%s, encoder NOT called", hr, (hr & 0x800) ? " (pages used up: restart)" : ""); goto out; }
    cx_inj_armed = 1;
    ob_used = 1;

    uint32_t desc[11] = { 0, w, h, 0, 0, 14, rp_rd_val(0), w, 0, 0, 0 };
    uint32_t enc_ms = 0, total = 0;
    char why[64] = "";
    cx_log("encoding buffer 0 directly: no CPU repack, no cache clean");
    int rr = cx_run(mgr, desc, "HW lsb?", &enc_ms);
    cx_tab_dump(mgr, "after HW");
    if (rr == 2) { snprintf(res, sizeof(res), "StartEncode failed"); goto out; }
    if (rr == 1) { leak = 1; snprintf(res, sizeof(res), "TIMEOUT: no callback, restart the camera"); goto out; }
    {
        int cr = cx_collect(mgr, "HW lsb?", "ML/LOGS/CRXHWENC.BIN", "ML/LOGS/CRXHWLO.BIN", "ML/LOGS/CRXHWHI.BIN", w, h, pitch, desc[6], frozen, enc_ms, &total, why, sizeof(why));
        uint32_t s4 = cx_sum(b0, pitch, h);
        cx_log("frame unchanged after encode: %s", s4 == s1 ? "yes" : "NO");
        if (cr) { snprintf(res, sizeof(res), "HW: %s", why[0] ? why : "collect failed"); leak = (cr == -1); goto out; }
        uint32_t bpp100 = (uint32_t)((uint64_t)total * 800 / (w * h));
        cx_log("HW: compressed %d B (%d.%02d bits/px), encode %d ms, layout guess %s; bit-exactness is checked offline from CRXHWENC.BIN vs CRXHWRAW.BIN",
               total, bpp100 / 100, bpp100 % 100, enc_ms, layout);
        snprintf(res, sizeof(res), "HW %s: %d.%02d bpp, enc %d ms - restart camera", layout, bpp100 / 100, bpp100 % 100, enc_ms);
    }

out:
    hw_w1_restore();
    cx_hook_remove();
    if (!ob_used && ob_lo) { fio_free(ob_lo); fio_free(ob_hi); }
    if (ob_used) cx_log("encoder output regions %08X / %08X kept allocated on purpose: restart the camera before taking photos", cx_inj_lo, cx_inj_hi);
    if (flag_touched && mgr)
    {
        msleep(100);
        if (!leak) { MEM(mgr + CX_F_INIT) = 0; cx_log("encoder id 0 config released (init flag cleared for Canon's next encode)"); }
        else cx_log("encoder in unknown state: init flag left alone, restart the camera");
    }
    if (rd_started)
    {
        if (leak)
        {
            MEM(rp_rd_addr) = rp_rd_orig;
            rp_rd_wait_dest(rp_rd_orig, 500);
            rp_rd_active = 0;
            for (int i = 0; i < RP_RD_MAXBUF; i++) rp_rd_mem[i] = 0;
            cx_log("redirect restored, buffers leaked on purpose");
        }
        else rp_rd_stop(f);
    }
    if (raw_started) rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    cx_log("done in %d ms: %s (pack word1 127B0 = %d)", get_ms_clock() - t0, res, MEM(UNCACHEABLE(HW_PACK_W1)));
    NotifyBox(6000, "CRX HW test: %s", res);
    rp_busy = 0;
}


/* ---- v34 (variant 19): fast dual-core aligned repack + pipelined CRX encode benchmark ----
 * Goal: get the full per-frame path (invalidate src + repack LV MSB-first 14-bit to LSB-first
 * 14-bit + clean dst + CRX encode) under ~41 ms/frame (24 fps).
 * Optimisations vs v31 (95 ms repack-from-live + 19 ms cache-clean + 4 ms encode):
 *   1. Aligned 16-px (28 B = 7 uint32_t) Thumb-2 repack loop with pld prefetch, no 64-bit math.
 *   2. Separate invalidate-only (DCIMVAC, c7,c6,1) on src and clean-only (DCCMVAC, c7,c10,1) on dst.
 *   3. Dual-core (cpu0 + cpu1 via task_create_ex): frame split on a multiple of 8 rows so the
 *      split byte offset (half_y * 3668) is 32-byte aligned (zero false sharing).
 *   4. Pipelined double-buffered encode: CRX hardware encodes frame N while cpu0+cpu1 repack N+1.
 *   5. Benchmarks both full 2096x1164 and 2096x900 (y_off=132, RGGB-preserving crop). */
extern uint32_t is_cpu1_ready;

static void rp_dcache_inv(uint32_t start, uint32_t len)
{
    uint32_t a = start & ~31u, end = start + len;
    for (; a < end; a += 32)
        asm volatile("mcr p15, 0, %0, c7, c6, 1" : : "r"(a) : "memory");
    asm volatile("dsb" : : : "memory");
}

static void rp_dcache_clean(uint32_t start, uint32_t len)
{
    uint32_t a = start & ~31u, end = start + len;
    for (; a < end; a += 32)
        asm volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(a) : "memory");
    asm volatile("dsb" : : : "memory");
}

__attribute__((optimize("O3")))
static void cx_repack_v34(uint8_t * restrict dst, const uint8_t * restrict src, uint32_t pitch, uint32_t w, uint32_t h)
{
    uint32_t blocks = w >> 4;
    for (uint32_t y = 0; y < h; y++)
    {
        const uint32_t * restrict s = (const uint32_t *)(src + y * pitch);
        uint32_t * restrict d = (uint32_t *)(dst + y * pitch);
        const uint32_t *end = s + blocks * 7;
        for (; s != end; s += 7, d += 7)
        {
            __builtin_prefetch(s + 32, 0, 0);
            uint32_t w0 = s[0], w1 = s[1];
            uint32_t c  = ((w1 >> 6) & 0x3FFu) | (((w0 >> 16) & 0xFu) << 10);
            d[0] = ((w0 >> 2) & 0x3FFFu)
                 | ((((w0 >> 20) & 0xFFFu) | ((w0 & 0x3u) << 12)) << 14)
                 | (c << 28);
            uint32_t w2 = s[2];
            uint32_t e  = ((w2 >> 10) & 0x3Fu) | (((w1 >> 16) & 0xFFu) << 6);
            d[1] = (c >> 4)
                 | ((((w1 >> 24) & 0xFFu) | ((w1 & 0x3Fu) << 8)) << 10)
                 | (e << 24);
            uint32_t w3 = s[3];
            uint32_t g  = ((w3 >> 14) & 0x3u) | (((w2 >> 16) & 0xFFFu) << 2);
            d[2] = (e >> 8)
                 | ((((w2 >> 28) & 0xFu) | ((w2 & 0x3FFu) << 4)) << 6)
                 | (g << 20);
            uint32_t a3 = (g >> 12) | ((w3 & 0x3FFFu) << 2);

            uint32_t w4 = s[4];
            uint32_t u0 = (w3 >> 16) | (w4 << 16);
            uint32_t w5 = s[5];
            uint32_t u1 = (w4 >> 16) | (w5 << 16);
            uint32_t c2 = ((u1 >> 6) & 0x3FFu) | (((u0 >> 16) & 0xFu) << 10);
            uint32_t b0 = ((u0 >> 2) & 0x3FFFu)
                        | ((((u0 >> 20) & 0xFFFu) | ((u0 & 0x3u) << 12)) << 14)
                        | (c2 << 28);
            d[3] = a3 | (b0 << 16);
            uint32_t w6 = s[6];
            uint32_t u2 = (w5 >> 16) | (w6 << 16);
            uint32_t e2 = ((u2 >> 10) & 0x3Fu) | (((u1 >> 16) & 0xFFu) << 6);
            uint32_t b1 = (c2 >> 4)
                        | ((((u1 >> 24) & 0xFFu) | ((u1 & 0x3Fu) << 8)) << 10)
                        | (e2 << 24);
            d[4] = (b0 >> 16) | (b1 << 16);
            uint32_t h6 = w6 >> 16;
            uint32_t g2 = ((h6 >> 14) & 0x3u) | (((u2 >> 16) & 0xFFFu) << 2);
            uint32_t b2 = (e2 >> 8)
                        | ((((u2 >> 28) & 0xFu) | ((u2 & 0x3FFu) << 4)) << 6)
                        | (g2 << 20);
            d[5] = (b1 >> 16) | (b2 << 16);
            uint32_t b3 = (g2 >> 12) | ((h6 & 0x3FFFu) << 2);
            d[6] = (b2 >> 16) | (b3 << 16);
        }
    }
}

struct cx_w1_job
{
    struct semaphore *go, *done;
    uint8_t *dst;
    const uint8_t *src;
    uint32_t pitch, w, h;
    volatile int stop, ran, do_inv, do_cln;
    volatile uint32_t t_inv, t_rep, t_cln;
};

static struct cx_w1_job cx_w1;

static void cx_cpu1_worker(void *unused)
{
    (void)unused;
    for (;;)
    {
        take_semaphore(cx_w1.go, 0);
        if (cx_w1.stop) { give_semaphore(cx_w1.done); break; }
        uint32_t bytes = cx_w1.h * cx_w1.pitch;
        uint32_t t0 = get_ms_clock();
        if (cx_w1.do_inv) rp_dcache_inv((uint32_t)cx_w1.src, bytes);
        uint32_t t1 = get_ms_clock();
        cx_repack_v34(cx_w1.dst, cx_w1.src, cx_w1.pitch, cx_w1.w, cx_w1.h);
        uint32_t t2 = get_ms_clock();
        if (cx_w1.do_cln) rp_dcache_clean((uint32_t)cx_w1.dst, bytes);
        uint32_t t3 = get_ms_clock();
        cx_w1.t_inv = t1 - t0; cx_w1.t_rep = t2 - t1; cx_w1.t_cln = t3 - t2;
        cx_w1.ran++;
        give_semaphore(cx_w1.done);
    }
}

/* Repack one frame (optionally across cpu0 + cpu1). Returns 1 if dual-core succeeded, 0 if fell back to 1-core. */
static int cx_repack_dual(uint8_t *dst, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                          int use_cpu1, int do_inv, int do_cln, uint32_t *ms_inv, uint32_t *ms_rep, uint32_t *ms_cln)
{
    if (use_cpu1)
    {
        uint32_t hy = (h >> 1) & ~7u;   /* multiple of 8 rows => hy * 3668 is 32-byte aligned */
        uint32_t off = hy * pitch;
        cx_w1.dst = dst + off;
        cx_w1.src = src + off;
        cx_w1.pitch = pitch; cx_w1.w = w; cx_w1.h = h - hy;
        cx_w1.do_inv = do_inv; cx_w1.do_cln = do_cln;
        asm volatile("dmb" : : : "memory");
        give_semaphore(cx_w1.go);

        uint32_t t0 = get_ms_clock();
        if (do_inv) rp_dcache_inv((uint32_t)src, off);
        uint32_t t1 = get_ms_clock();
        cx_repack_v34(dst, src, pitch, w, hy);
        uint32_t t2 = get_ms_clock();
        if (do_cln) rp_dcache_clean((uint32_t)dst, off);
        uint32_t t3 = get_ms_clock();

        int to = take_semaphore(cx_w1.done, 2000);
        *ms_inv = t1 - t0; *ms_rep = t2 - t1; *ms_cln = t3 - t2;
        if (!to) return 1;
        cx_log("cpu1 worker timeout! falling back to 1-core");
        return 0;
    }
    uint32_t bytes = h * pitch;
    uint32_t t0 = get_ms_clock();
    if (do_inv) rp_dcache_inv((uint32_t)src, bytes);
    uint32_t t1 = get_ms_clock();
    cx_repack_v34(dst, src, pitch, w, h);
    uint32_t t2 = get_ms_clock();
    if (do_cln) rp_dcache_clean((uint32_t)dst, bytes);
    uint32_t t3 = get_ms_clock();
    *ms_inv = t1 - t0; *ms_rep = t2 - t1; *ms_cln = t3 - t2;
    return 0;
}

/* Run NF pipelined dual-core encodes of height `eh` (starting at row `y_off` of live buffer b1c). */
static int cx_pipe_run(uint32_t mgr, uint32_t w, uint32_t eh, uint32_t pitch, uint32_t y_off,
                       uint32_t b1c, uint8_t *m2c[2], uint32_t m2_enc[2], int *use_cpu1,
                       const char *label, uint32_t *avg_ms_out, uint32_t *fps10_out, uint32_t *bpp100_out)
{
    const int NF = 12;
    const uint8_t *src = (const uint8_t *)(b1c + y_off * pitch);
    uint32_t desc[11] = { 0, w, eh, 0, 0, 14, m2_enc[0], w, 0, 0, 0 };
    uint32_t s_inv = 0, s_rep = 0, s_cln = 0, s_wt = 0, s_sz = 0;
    int done = 0;
    uint32_t mi = 0, mr = 0, mc = 0;

    /* Pre-fill frame 0 into slot 0 */
    uint32_t t_wall0 = get_ms_clock();
    if (*use_cpu1 && !cx_repack_dual(m2c[0], src, pitch, w, eh, 1, 1, 1, &mi, &mr, &mc)) *use_cpu1 = 0;
    else if (!*use_cpu1) cx_repack_dual(m2c[0], src, pitch, w, eh, 0, 1, 1, &mi, &mr, &mc);
    s_inv += mi; s_rep += mr; s_cln += mc;

    cx_quiet = 1;
    for (int fi = 0; fi < NF; fi++)
    {
        int cur = fi & 1, nxt = cur ^ 1;
        desc[6] = m2_enc[cur];
        while (take_semaphore(cx_sem, 1) == 0) {}
        cx_cb_n = 0; cx_cb_a1 = cx_cb_a2 = 0;
        uint32_t te = get_ms_clock();
        int rc = CX_START(desc, 1, cx_cb, (void *)0x4D35);
        if (rc & 1) { cx_log("[%s] frame %d StartEncode failed (%d)", label, fi, rc); break; }

        /* Overlap next frame's dual-core repack with CRX hardware encode of current frame */
        uint32_t t_r0 = get_ms_clock();
        if (fi + 1 < NF)
        {
            if (*use_cpu1 && !cx_repack_dual(m2c[nxt], src, pitch, w, eh, 1, 1, 1, &mi, &mr, &mc)) *use_cpu1 = 0;
            else if (!*use_cpu1) cx_repack_dual(m2c[nxt], src, pitch, w, eh, 0, 1, 1, &mi, &mr, &mc);
            s_inv += mi; s_rep += mr; s_cln += mc;
        }
        uint32_t t_w0 = get_ms_clock();
        int to = take_semaphore(cx_sem, 5500);
        uint32_t wt = get_ms_clock() - t_w0;
        uint32_t em = get_ms_clock() - te;
        if (to) { cx_log("[%s] frame %d TIMEOUT", label, fi); cx_quiet = 0; return -1; }
        uint32_t tot = 0; char wy[64] = "";
        int cr = cx_collect(mgr, label, "", "", "", w, eh, pitch, desc[6], 0, em, &tot, wy, sizeof(wy));
        if (cr) { cx_log("[%s] frame %d collect failed: %s", label, fi, wy); break; }
        s_wt += wt; s_sz += tot; done++;
        if (fi == 0 || fi == NF - 1)
            cx_log("[%s] f%d: inv %d rep %d cln %d (c1 %d/%d/%d) wait_enc %d ms, %d B", label, fi,
                   mi, mr, mc, cx_w1.t_inv, cx_w1.t_rep, cx_w1.t_cln, wt, tot);
        (void)t_r0;
    }
    cx_quiet = 0;
    uint32_t wall = get_ms_clock() - t_wall0;
    if (!done) return -2;
    uint32_t avg_ms = wall / done;
    uint32_t fps10 = wall ? (uint32_t)((uint64_t)done * 10000 / wall) : 0;
    uint32_t avg_sz = s_sz / done;
    uint32_t bpp100 = (uint32_t)((uint64_t)avg_sz * 800 / (w * eh));
    cx_log("[%s] %d frames in %d ms wall = %d ms/frame (%d.%d fps) | avg c0 inv %d rep %d cln %d, wait_enc %d ms | %d B = %d.%02d bpp",
           label, done, wall, avg_ms, fps10 / 10, fps10 % 10, s_inv / done, s_rep / done, s_cln / done, s_wt / done, avg_sz, bpp100 / 100, bpp100 % 100);
    *avg_ms_out = avg_ms; *fps10_out = fps10; *bpp100_out = bpp100;
    return done;
}

static void cx_fast_bench(void)
{
    if (rp_busy) return;
    rp_busy = 1;
    uint32_t t0 = get_ms_clock();
    uint32_t midr = 0, cpacr = 0;
    asm volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(midr));
    asm volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cpacr));
    cx_log("==== v34 CRX fast dual-core bench, build %s, lv=%d movie=%d allow=%d | MIDR=%08X CPACR=%08X cpu1_ready=%d",
           build_version, lv, is_movie_mode(), cx_allow, midr, cpacr, is_cpu1_ready);

    FILE *f = 0;
    int raw_started = 0, rd_started = 0, leak = 0, flag_touched = 0, w1_started = 0;
    uint32_t mgr = 0;
    void *ob_lo = 0, *ob_hi = 0, *m2_raw[2] = { 0, 0 };
    int ob_used = 0;
    char res[140] = "BUG: exited without a reason (see CRXPRB.LOG)";

    if (!cx_allow) { snprintf(res, sizeof(res), "switch 'CRX probe: allow encoder' ON first"); goto out; }
    if (RECORDING) { snprintf(res, sizeof(res), "stop recording first"); goto out; }
    if (ct_on) { snprintf(res, sizeof(res), "save the Canon encode trace first"); goto out; }
    if (!cx_check(&mgr)) { snprintf(res, sizeof(res), "candidates not confirmed, encoder NOT called"); goto out; }
    if (!rp_need_lv()) { snprintf(res, sizeof(res), "enter LiveView first"); goto out; }

    f = rp_open_log();
    {   int was = rp_enable_lv_raw; rp_enable_lv_raw = 1; rp_lv_raw_start(f); rp_enable_lv_raw = was; raw_started = 1; }

    struct rp_geom g; rp_get_geom(&g);
    cx_log("geometry %dx%d buf %08X pitch %d valid %d", g.w, g.h, g.buf, g.pitch, g.valid);
    if (!g.valid || g.w > 4095 || (g.w & 15) || (g.h & 1) || g.pitch != g.w * 14 / 8)
    { snprintf(res, sizeof(res), "geometry %dx%d not supported (need w%%16==0)", g.w, g.h); goto out; }
    uint32_t w = g.w, h = g.h, pitch = g.pitch, rawbytes = pitch * h;

    rp_rec_zc_run = 0; rp_rd_n = 2;
    if (!rp_rd_start(f, &g)) { snprintf(res, sizeof(res), "raw redirect not confirmed"); goto out; }
    rd_started = 1;
    msleep(250);
    if (!rp_rd_switch(1)) { snprintf(res, sizeof(res), "could not park Canon on buffer 1"); goto out; }
    msleep(150);
    uint32_t b0 = rp_rd_buf[0], b1 = rp_rd_buf[1];
    uint32_t b0c = (uint32_t)CACHEABLE(b0), b1c = (uint32_t)CACHEABLE(b1);

    /* Allocate encoder output regions + two 64-byte-aligned work buffers */
    ob_lo = fio_malloc(CX_OUT_BYTES + 4096);
    ob_hi = fio_malloc(CX_OUT_BYTES + 4096);
    m2_raw[0] = fio_malloc(rawbytes + 128);
    m2_raw[1] = fio_malloc(rawbytes + 128);
    if (!ob_lo || !ob_hi || !m2_raw[0] || !m2_raw[1])
    {
        cx_log("alloc failed: ob %08X %08X m2 %08X %08X", (uint32_t)ob_lo, (uint32_t)ob_hi, (uint32_t)m2_raw[0], (uint32_t)m2_raw[1]);
        snprintf(res, sizeof(res), "not enough memory for double-buffered bench");
        goto out;
    }
    uint8_t *m2c[2]; uint32_t m2_enc[2];
    for (int k = 0; k < 2; k++)
    {
        uint32_t a = ((uint32_t)CACHEABLE(m2_raw[k]) + 63) & ~63u;
        m2c[k] = (uint8_t *)a;
        m2_enc[k] = (rp_rd_orig & 0x40000000) ? (uint32_t)UNCACHEABLE(a) : a;
    }

    /* Spawn cpu1 worker if cpu1 is ready */
    int use_cpu1 = 0;
    if (is_cpu1_ready)
    {
        struct semaphore *g0 = cx_w1.go, *d0 = cx_w1.done;
        memset(&cx_w1, 0, sizeof(cx_w1));
        cx_w1.go = g0 ? g0 : create_named_semaphore("crx_w1_go", 0);
        cx_w1.done = d0 ? d0 : create_named_semaphore("crx_w1_dn", 0);
        while (cx_w1.go && take_semaphore(cx_w1.go, 1) == 0) {}
        while (cx_w1.done && take_semaphore(cx_w1.done, 1) == 0) {}
        if (cx_w1.go && cx_w1.done)
        {
            task_create_ex("crx_w1", 0x18, 0x1000, cx_cpu1_worker, 0, 1);
            w1_started = 1;
            use_cpu1 = 1;
            cx_log("cpu1 worker started");
        }
    }

    /* Phase 1: A/B timing + on-camera bit-exactness check on frozen buffer 0 */
    {
        rp_dcache_inv(b0c, rawbytes);
        uint32_t ta = get_ms_clock();
        cx_repack_fast(m2c[0], (const uint8_t *)b0c, pitch, w, h);
        uint32_t t_old = get_ms_clock() - ta;

        uint32_t mi1 = 0, mr1 = 0, mc1 = 0;
        cx_repack_dual(m2c[1], (const uint8_t *)b0c, pitch, w, h, 0, 1, 1, &mi1, &mr1, &mc1);
        uint32_t diff1 = 0;
        for (uint32_t i = 0; i < rawbytes; i++) if (m2c[0][i] != m2c[1][i]) diff1++;

        uint32_t mi2 = 0, mr2 = 0, mc2 = 0, diff2 = 0;
        int ok2 = 0;
        if (use_cpu1)
        {
            memset(m2c[1], 0, rawbytes);
            ok2 = cx_repack_dual(m2c[1], (const uint8_t *)b0c, pitch, w, h, 1, 1, 1, &mi2, &mr2, &mc2);
            if (!ok2) use_cpu1 = 0;
            for (uint32_t i = 0; i < rawbytes; i++) if (m2c[0][i] != m2c[1][i]) diff2++;
        }
        cx_log("A/B (2096x%d): old 1-core %d ms | v34 1-core inv %d rep %d cln %d (tot %d, diff %d) | v34 2-core(%d) inv %d rep %d cln %d (tot %d, c1 %d/%d/%d, diff %d)",
               h, t_old, mi1, mr1, mc1, mi1 + mr1 + mc1, diff1, ok2, mi2, mr2, mc2, mi2 + mr2 + mc2, cx_w1.t_inv, cx_w1.t_rep, cx_w1.t_cln, diff2);
        if (diff1 || diff2) { snprintf(res, sizeof(res), "repack mismatch (%d/%d B), aborting", diff1, diff2); goto out; }
    }

    /* Setup encoder bypass hook & regions */
    uint32_t fl0 = MEM(mgr + CX_F_INIT);
    if (fl0) { msleep(100); MEM(mgr + CX_F_INIT) = 0; }
    flag_touched = 1;
    uint32_t olo = ((uint32_t)UNCACHEABLE(ob_lo) + 4095) & ~4095u, ohi = ((uint32_t)UNCACHEABLE(ob_hi) + 4095) & ~4095u;
    memset((void *)olo, 0, CX_OUT_BYTES);
    memset((void *)ohi, 0, CX_OUT_BYTES);
    cx_inj_lo = olo; cx_inj_hi = ohi; cx_inj_size = CX_OUT_BYTES;
    cx_inj_hit = cx_inj_calls = 0;
    int hr = cx_hook_install();
    if (hr) { snprintf(res, sizeof(res), "CBR hook failed (%d)", hr); goto out; }
    cx_inj_armed = 1;
    ob_used = 1;
    if (!cx_sem) cx_sem = create_named_semaphore("crx_probe", 0);

    /* Save frozen raw (Canon layout) + encode its 2-core repacked m2c[1] for offline lossless check */
    {
        FILE *o = FIO_CreateFile("ML/LOGS/CRXRAW2.BIN");
        if (o) { FIO_WriteFile(o, (void *)b0, rawbytes); FIO_CloseFile(o); }
        uint32_t desc[11] = { 0, w, h, 0, 0, 14, m2_enc[1], w, 0, 0, 0 };
        uint32_t em = 0, tot = 0; char wy[64] = "";
        int r1 = cx_run(mgr, desc, "V34 chk", &em);
        if (r1) { leak = (r1 == 1); snprintf(res, sizeof(res), "check encode failed (%d)", r1); goto out; }
        int c1 = cx_collect(mgr, "V34 chk", "ML/LOGS/CRXENC2.BIN", "ML/LOGS/CRXLO2.BIN", "ML/LOGS/CRXHI2.BIN", w, h, pitch, desc[6], 1, em, &tot, wy, sizeof(wy));
        if (c1) { leak = (c1 == -1); snprintf(res, sizeof(res), "check collect: %s", wy); goto out; }
    }

    /* Phase 2: 12-frame pipelined 2-core benchmark at full 2096x1164 */
    uint32_t ms_full = 0, fps_full = 0, bpp_full = 0;
    int n_full = cx_pipe_run(mgr, w, h, pitch, 0, b1c, m2c, m2_enc, &use_cpu1, "FULL", &ms_full, &fps_full, &bpp_full);
    if (n_full < 0) { leak = (n_full == -1); snprintf(res, sizeof(res), "FULL bench failed (%d) - restart", n_full); goto out; }

    /* Phase 3: 12-frame pipelined 2-core benchmark at 2096x900 (y_off = 132, RGGB phase kept) */
    uint32_t ms_900 = 0, fps_900 = 0, bpp_900 = 0;
    if (h >= 900)
    {
        MEM(mgr + CX_F_INIT) = 0;   /* re-init encoder id 0 for height 900 */
        msleep(50);
        uint32_t y_off = ((h - 900) / 2) & ~7u;
        int n_900 = cx_pipe_run(mgr, w, 900, pitch, y_off, b1c, m2c, m2_enc, &use_cpu1, "900p", &ms_900, &fps_900, &bpp_900);
        if (n_900 < 0) { leak = (n_900 == -1); snprintf(res, sizeof(res), "900p bench failed (%d) - restart", n_900); goto out; }
        snprintf(res, sizeof(res), "full %dms(%d.%dfps) 900p %dms(%d.%dfps) %d.%02dbpp - restart",
                 ms_full, fps_full / 10, fps_full % 10, ms_900, fps_900 / 10, fps_900 % 10, bpp_900 / 100, bpp_900 % 100);
    }
    else
        snprintf(res, sizeof(res), "full %dms(%d.%dfps) %d.%02dbpp - restart", ms_full, fps_full / 10, fps_full % 10, bpp_full / 100, bpp_full % 100);

out:
    if (w1_started)
    {
        cx_w1.stop = 1;
        asm volatile("dmb" : : : "memory");
        give_semaphore(cx_w1.go);
        take_semaphore(cx_w1.done, 1000);
        cx_log("cpu1 worker stopped (ran %d jobs)", cx_w1.ran);
    }
    cx_hook_remove();
    if (!leak)
    {
        if (m2_raw[0]) fio_free(m2_raw[0]);
        if (m2_raw[1]) fio_free(m2_raw[1]);
    }
    if (!ob_used && ob_lo) { fio_free(ob_lo); fio_free(ob_hi); }
    if (ob_used) cx_log("encoder output regions %08X / %08X kept allocated on purpose: restart the camera before taking photos", cx_inj_lo, cx_inj_hi);
    if (flag_touched && mgr)
    {
        msleep(100);
        if (!leak) { MEM(mgr + CX_F_INIT) = 0; cx_log("encoder id 0 config released"); }
        else cx_log("encoder in unknown state: restart the camera");
    }
    if (rd_started)
    {
        if (leak)
        {
            MEM(rp_rd_addr) = rp_rd_orig;
            rp_rd_wait_dest(rp_rd_orig, 500);
            rp_rd_active = 0;
            for (int i = 0; i < RP_RD_MAXBUF; i++) rp_rd_mem[i] = 0;
            cx_log("redirect restored, buffers leaked on purpose");
        }
        else rp_rd_stop(f);
    }
    if (raw_started) rp_lv_raw_stop(f);
    if (f) FIO_CloseFile(f);
    cx_log("done in %d ms: %s", get_ms_clock() - t0, res);
    NotifyBox(7000, "CRX v34: %s", res);
    rp_busy = 0;
}

#endif /* M50_WITH_CRX */

static MENU_UPDATE_FUNC(rp_mp_menu_update)
{
    MENU_SET_VALUE("SM %X S2 %X ST %X LMS %X mv %d", rp_mp_val[0][0], rp_mp_val[1][0],
                   rp_mp_val[2][0], rp_mp_val[3][0], is_movie_mode() ? 1 : 0);
}

static struct menu_entry rp_menu[] = {
    {
        .name   = "M50 RAW probe",
        .select = menu_open_submenu,
        .help   = "Unofficial fork: diagnostics for RAW video bring-up.",
        .help2  = "Writes ML/LOGS/RAWPRB.LOG. Read-only RAM probing.",
        .submenu_width = 710,
        .children = (struct menu_entry[]) {
            {
                .name   = "ML menu backing (test)",
                .priv   = &m50_menu_dlg,
                .max    = 6,
                .choices = CHOICES("0x66 (default, no flash)", "0x63 (test, flashes)", "Canon menu (test, flashes)", "Play (test)", "0x64 (test, flashes)", "0x65 (test, flashes)", "0x68 (test, flashes)"),
                .help   = "Canon screen kept behind the ML menu in LiveView. Saved.",
                .help2  = "Next menu open. 0x66 = default, stays visible (tested). Others get painted over.",
            },
            {
                .name   = "Mode props (live)",
                .update = rp_mp_menu_update,
                .help   = "Raw mode properties: turn the dial photo<->video and watch.",
                .help2  = "SM=SHOOTING_MODE, S2=_2, ST=SHOOTING_TYPE, LMS=LV_MOVIE_SELECT. Logged at REC.",
            },
            {
                .name   = "Video-mode detect (v19)",
                .priv   = &m50_movie_detect,
                .max    = 1,
                .choices = CHOICES("OFF (old: never movie)", "ON"),
                .help   = "ON: video dial counts as movie mode (SHOOTING_MODE/_2 = 0x14 or TYPE 4).",
                .help2  = "OFF if overlays act odd in video mode.",
            },
            {
                .name   = "ML menu keep-alive (test)",
                .priv   = &m50_menu_keepalive,
                .max    = 1,
                .help   = "Sends Canon a harmless 'key activity' event (0x61) every 3 s",
                .help2  = "while the ML menu is open in LiveView, so Canon keeps its dialog.",
            },
            {
                .name   = "Card write speed test",
                .priv   = rp_card_speed,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Writes 32 MB x3 (1/4/16 MB per call) to ML/LOGS, then deletes it.",
                .help2  = "MB/s per write size on screen and in RAWPRB.LOG.",
            },
            {
                .name   = "Also enable LV raw stream",
                .priv   = &rp_enable_lv_raw,
                .max    = 1,
                .help   = "Calls lv_set_mm(1)+lv_save_raw(1) during probes (as raw.c does).",
                .help2  = "Experimental. Default OFF, resets at boot. Power-cycle after.",
            },
            {
                .name   = "Sample RAM globals",
                .priv   = rp_sample_globals,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "In LiveView: samples 0xD0C0-0xD1FC 60x and logs changes.",
            },
            {
                .name   = "Dump candidate raw buffer",
                .priv   = rp_dump_buffer,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "In LiveView: copies RAM at ptr from 0xD1C8 to ML/LOGS/RAWBUF.BIN.",
                .help2  = "Max 8 MB. Refuses if the pointer is not a RAM address.",
            },
            {
                .name   = "Save raw frame as DNG",
                .priv   = rp_save_dng,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "One LiveView raw frame -> ML/LOGS/M50RAW.DNG.",
                .help2  = "Canon width/height, RGGB, white 16383, black from OB.",
            },
            {
                .name   = "REC test: resolution",
                .priv   = &rp_rec_res,
                .max    = 8,
                .update = rp_rec_est_update,
                .choices = CHOICES("Full buffer", "Active area", "1920x1080", "1920x800", "1600x900",
                                   "1280x720", "1280x540", "1152x648", "640x360"),
                .help   = "Centered crop. Right side: estimated sustained fps to card",
                .help2  = "(min of LV rate and last measured card speed / frame size).",
            },
            {
                .name   = "REC test: bit depth",
                .priv   = &rp_rec_bits,
                .max    = 2,
                .update = rp_rec_est_update,
                .choices = CHOICES("14-bit", "12-bit", "10-bit"),
                .help   = "12/10-bit: smaller frames (86% / 71%), packed during the copy.",
                .help2  = "Costs CPU; copy time per frame is logged. Ignored for Full buffer.",
            },
            {
                .name   = "REC test: frame pacing",
                .priv   = &rp_rec_div,
                .max    = 3,
                .update = rp_rec_est_update,
                .choices = CHOICES("Every frame", "Every 2nd", "Every 3rd", "Every 4th"),
                .help   = "Keep every Nth LV frame (24 -> 12 / 8 / 6 fps) so drops are",
                .help2  = "regular instead of random. Header fps is set to match.",
            },
            {
                .name   = "REC test: ring memory",
                .priv   = &rp_rec_budget,
                .max    = 2,
                .choices = CHOICES("16 MB", "24 MB (untested)", "32 MB (untested)"),
                .help   = "RAM buffer between capture and card. 16 MB ran fine (v9).",
                .help2  = "v5 crashed at ~87 MB. If 24/32 freeze: battery out, back to 16.",
            },
            {
                .name   = "REC test: when buffer full",
                .priv   = &rp_rec_ovf_stop,
                .max    = 1,
                .choices = CHOICES("Drop frames", "Stop recording"),
                .help   = "Drop: keep recording, skip frames the card can't take.",
                .help2  = "Stop: end the clip at the first dropped frame (no gaps).",
            },
            {
                .name   = "REC test: frames",
                .priv   = &rp_rec_frames,
                .max    = 5,
                .choices = CHOICES("10", "30", "60", "100", "240", "Until half-press"),
                .help   = "Until half-press: stops on half-shutter (max 10 min / 3.9 GB).",
            },
            {
                .name   = "REC test: write to card",
                .priv   = &rp_rec_to_card,
                .max    = 1,
                .choices = CHOICES("OFF (RAM only)", "ON (M50TEST.MLV)"),
                .help   = "OFF: only copies frames in RAM, to test capture speed safely.",
                .help2  = "Step-by-step trail: ML/LOGS/RECTRAIL.LOG",
            },
            {
                .name   = "REC test: copy method",
                .priv   = &rp_rec_cached,
                .max    = 1,
                .choices = CHOICES("Uncached", "Cached+flush"),
                .help   = "Cached+flush (default): ~30-40 ms/frame at 720p 14-bit.",
                .help2  = "Uncached: old method, ~145 ms/frame, torn frames.",
            },
            {
                .name   = "Find raw pointer (read-only)",
                .priv   = rp_rd_find,
                .select = run_in_separate_task,
                .help   = "Scans RAM for Canon's raw buffer pointer. Writes nothing.",
                .help2  = "Results in ML/LOGS/RAWPRB.LOG.",
            },
            {
                .name   = "REC test: raw redirect (exp.)",
                .priv   = &rp_redirect,
                .max    = 1,
                .help   = "Same setting as RAW video > Raw buffer redirect.",
            },
            {
                .name   = "Start raw REC test",
                .priv   = rp_rec_test,
                .update = rp_rec_est_update,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Records LV raw to ML/LOGS/M50TEST.MLV, logs fps/drops.",
                .help2  = "Half-shutter stops. Frames can still tear on fast motion.",
            },
            {
                .name   = "Log Canon raw state",
                .priv   = rp_log_state_menu,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Logs Canon's LV raw struct (0x12748): size, buffer, mode.",
            },
            {
                .name   = "Snapshot full raw frame",
                .priv   = rp_snapshot,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Turns raw stream on, copies one whole frame to RAM, saves",
                .help2  = "ML/LOGS/RAWFRM.BIN (~13 MB) and logs timing.",
            },
            {
                .name   = "Raw spotmeter (10 s)",
                .priv   = rp_spotmeter,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Turns raw stream on and shows live raw levels of the",
                .help2  = "centre for ~10 s. Point at bright/dark things.",
            },
#ifdef M50_WITH_CRX
            {
                .name   = "CRX probe: allow encoder",
                .priv   = &cx_allow,
                .max    = 1,
                .help   = "Safety switch for 'CRX encode ONE frame'. Not saved: OFF at every boot.",
                .help2  = "Canon's CR3 lossless encoder (algsmgr), experimental.",
            },
            {
                .name   = "CRX candidates (read-only)",
                .priv   = cx_candidates,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Checks the mapped algsmgr addresses and manager object. Calls nothing.",
                .help2  = "Results in ML/LOGS/CRXPRB.LOG.",
            },
            {
                .name   = "CRX encode ONE frame (exp.)",
                .priv   = cx_encode_one,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Redirect on, freeze one LV frame, compress it with Canon's encoder,",
                .help2  = "save ML/LOGS/CRXENC.BIN + CRXRAW.BIN. Needs allow switch + LiveView.",
            },
#endif
#ifdef M50_WITH_CRX
            {
                .name   = "CRX trace Canon encode (arm)",
                .priv   = ct_arm,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Read-only: records Canon's own CR3 encode requests (input",
                .help2  = "address, size, pack settings, 16 KB of input). Then take RAW photos.",
            },
            {
                .name   = "CRX fast dual-core bench (exp.)",
                .priv   = cx_fast_bench,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Benchmarks aligned dual-core (cpu0+cpu1) repack + pipelined CRX encode",
                .help2  = "at 2096x1164 and 2096x900 (12 frames each). Needs allow switch + LV.",
            },
            {
                .name   = "CRX HW LSB-first test (exp.)",
                .priv   = cx_hw_lsb_test,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "LiveView: sets raw pack word 127B0 to 0 for 3 frames, freezes one",
                .help2  = "frame, restores it, encodes with no CPU repack. Saves CRXHWRAW/CRXHWENC.",
            },
            {
                .name   = "CRX trace Canon encode (save)",
                .priv   = ct_save,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Writes ML/LOGS/CRXTRC.LOG and CRXINn.BIN, then removes the trace hooks.",
                .help2  = "Copy the CR3 photos taken meanwhile too.",
            },
#endif
            {
                .name   = "Dump Canon debug log",
                .priv   = rp_dumpf,
                .select = run_in_separate_task,
                .icon_type = IT_ACTION,
                .help   = "Runs Canon's dumpf. Use right after a glitch / before ERR70.",
            },
            MENU_EOL,
        },
    },
};


static void raw_probe_init()
{
    menu_add("Debug", rp_menu, COUNT(rp_menu));
    menu_add("Movie", rv_menu, COUNT(rv_menu));
}

INIT_FUNC(__FILE__, raw_probe_init);

#endif
