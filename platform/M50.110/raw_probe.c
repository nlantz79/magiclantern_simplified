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
static int rp_lv_raw_on = 0;

static FILE *rp_open_log(void)
{
    FILE *f = FIO_CreateFileOrAppend(RP_LOG);
    if (f)
    {
        my_fprintf(f, "\n===== %s, t=%d ms, lv=%d movie=%d dispsize=%d rec=%d =====\n",
                   build_version, get_ms_clock(), lv, is_movie_mode(),
                   lv_dispsize, RECORDING ? 1 : 0);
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

    if (!lv)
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

    if (!lv)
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

static void rp_dumpf(void)
{
    /* Canon's own debug-log dump to card; recommended on the ML forum
     * for diagnosing ERR70 (topic=23296.350, names_are_hard). */
    NotifyBox(2000, "RAW probe: dumpf...");
    call("dumpf");
    NotifyBox(3000, "RAW probe: dumpf done (check card root)");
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
}

INIT_FUNC(__FILE__, raw_probe_init);

#endif
