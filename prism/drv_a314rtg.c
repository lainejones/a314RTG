/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 Laine Jones */
/*
 * drv_a314rtg.c - the A314's Raspberry Pi as a PrismRTG display.
 *
 * The A314 (clockport, trapdoor or Zorro) links an Amiga to a Raspberry Pi.
 * The Pi runs the "rtg" service of A314RTG (pi/rtg.py, github.com/lainejones/
 * a314RTG), which draws what it is sent into its HDMI frame buffer. On the
 * clockport A314 the Amiga cannot see the Pi's memory at all, so every pixel
 * goes over an a314.device stream (about 100 KB/s): this driver keeps the
 * "VRAM" in fast RAM and streams what changes on the shown screen.
 *
 * PrismD does the hard part: the board is a PBF_SHADOW board, so PrismD
 * draws into its own copies of the bitmaps, compares the shown one with what
 * it last handed over, and calls ops->write with only the changed span of
 * each row. write() copies the span into the fast-RAM VRAM and marks the
 * rows; a sender process of the driver's own compares those rows with what
 * the Pi already has and sends runs of pixels (or one fill command for a run
 * of one colour), several commands to an A314 write.
 *
 * The wire protocol is A314RTG's (rtg.py), unchanged, so one Pi service
 * serves the Picasso96 card and this driver:
 *   SETMODE   1  w(2) h(2) bpp(1)
 *   SETSWITCH 2  on(1)                          (off: the Pi shows black)
 *   PIXELS    4  x(2) y(2) n(1) + n RGB565 pixels, PC byte order
 *   FILL      5  x(2) y(2) n(2) + one pixel
 *   PALETTE   6  first(1) count(1) + count RGB565 pixels, PC byte order
 *   PIXELS8   7  x(2) y(2) n(1) + n palette indices
 *   FILL8     8  x(2) y(2) n(2) + one index
 *   SHMMODE  10  addr(4) pitch(2)               (A314-TD/FE only, below)
 *   SHMROWS  11  y(2) n(2)
 * all numbers big-endian; a314.device takes at most 252 bytes a write.
 *
 * A314-TD and -FE share memory with the Pi (the trapdoor's 1 MB of chip
 * RAM): there the shown frame is kept in that memory (AllocMem MEMF_A314,
 * TranslateAddressA314), the sender copies the changed rows into it and
 * sends only SHMROWS, and rtg.py reads those rows itself through a314d.
 * Whatever does not fit there, the clockport A314 (it shares nothing), or
 * ENV:A314RTG_STREAM set: the pixels are streamed as described above.
 * UNTESTED on a TD - built from a314.device's sources, no board here yet.
 *
 * Formats: 8-bit and 16-bit 565 in PC byte order, which is the Pi frame
 * buffer's own order (no conversion on either side). Sizes up to 1024x768;
 * the Pi centres a smaller screen. No blitter, no sprite: PrismD draws the
 * pointer into the screen.
 *
 * a314.device's interface (the request layout and command numbers) is from
 * the A314 project's a314.h (CC0, github.com/niklasekstrom/a314).
 *
 * BOARD=A314RTG. On Auto the probe takes any Amiga with a314.device
 * installed, so give BOARD= on one that has a graphics card as well.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <string.h>
#include "boardops.h"
#ifdef PRISM_DRIVER_MODULE
#include "driver_module.h"
#endif

/* ---- a314.device (from a314.h, CC0) ------------------------------------ */
#define A314_CONNECT      (CMD_NONSTD + 0)
#define A314_WRITE        (CMD_NONSTD + 2)
#define A314_CONNECT_OK   0
#define A314_WRITE_OK     0
struct A314_IORequest {
    struct IORequest a314_Request;
    ULONG  a314_Socket;
    STRPTR a314_Buffer;
    WORD   a314_Length;
};

#define MEMF_A314         (1UL << 7)
#define INVALID_A314_ADDRESS 0xFFFFFFFFUL

/* ---- the protocol (rtg.py) --------------------------------------------- */
#define CMD_SETMODE    1
#define CMD_SETSWITCH  2
#define CMD_PIXELS     4
#define CMD_FILL       5
#define CMD_SETPALETTE 6
#define CMD_PIXELS8    7
#define CMD_FILL8      8
#define CMD_SHMMODE    10       /* addr(4) pitch(2): the frame in shared memory */
#define CMD_SHMROWS    11       /* y(2) n(2): read these rows from it           */
#define WIRE_MAX      252      /* one A314_WRITE                           */
#define PIX_PER_CMD    120      /* 6 + 240 bytes                            */
#define IDX_PER_CMD    240      /* 6 + 240 bytes                            */
#define PAL_PER_CMD    120      /* 3 + 240 bytes                            */
#define FILL_MIN_RUN   3        /* a fill (9 bytes) beats pixels from 3 on  */

#define AR_MAX_W   1024
#define AR_MAX_H   768
#define AR_SENT    ((ULONG)AR_MAX_W * AR_MAX_H * 2)

/* rows to send: bit 0 = compare with what the Pi has, bit 1 = send it all */
#define ROW_DIFF   1
#define ROW_ALL    2

struct A314Priv {
    UBYTE *dev;                 /* the "VRAM": fast RAM                      */
    ULONG devSize;
    UBYTE *sent;                /* what the Pi shows, rows packed at w*bpp   */
    struct Task *sender;        /* the sender process; NULL when it ended    */
    struct Task *parent;        /* the driver process (driver_retain)        */
    /* the mode and screen on display, written by the callbacks */
    volatile ULONG disp, pitch;
    volatile UWORD w, h;
    volatile UBYTE bpp;         /* 1 or 2; 0 = no mode yet                   */
    volatile UBYTE rtg;         /* the RTG picture is wanted                 */
    volatile UBYTE modeDirty, palDirty, switchDirty, quit;
    volatile UWORD gen;         /* bumped by every mode and start change     */
    volatile UBYTE rows[AR_MAX_H];
    UBYTE pal[512];             /* RGB565, PC order, for 8-bit modes         */
    /* the sender's own */
    struct MsgPort *port;
    struct A314_IORequest *ior;
    BOOL open, connected;
    /* A314-TD/FE: the shown frame in memory the Pi reads itself */
    UBYTE *shm;                 /* CPU address, NULL = stream the pixels    */
    ULONG shmSize, shmAddr;     /* its size and A314 address                */
    UWORD outLen;
    UBYTE out[WIRE_MAX];
    UBYTE cmd[WIRE_MAX];
};
static struct A314Priv priv;

static void ar_wake(struct A314Priv *p)
{
    if (p->sender)
        Signal(p->sender, SIGBREAKF_CTRL_F);
}

static void ar_mark(struct A314Priv *p, UWORD r0, UWORD r1, UBYTE how)
{
    for (; r0 <= r1 && r0 < AR_MAX_H; r0++)
        p->rows[r0] |= how;
}

/* ---- callbacks (any task; PrismD's lock held; no Wait, no DOS) ---------- */

static BOOL ar_CheckMode(struct PrismBoard *b, struct PrismMode *m)
{
    UBYTE bpp = board_bpp(m->format);
    if ((bpp != 1 && bpp != 2) || !(b->formats & PF_BIT(m->format)))
        return FALSE;
    if (m->width < 320 || m->height < 200 || m->width > AR_MAX_W || m->height > AR_MAX_H)
        return FALSE;
    /* no oversized (autoscroll) screens: the Pi gets rows of the mode's width */
    if (m->pitchPixels && m->pitchPixels != m->width)
        return FALSE;
    m->bytesPerRow = ((ULONG)m->width * bpp + 7) & ~7UL;
    return m->bytesPerRow * m->height <= b->vramSize;
}

static BOOL ar_SetMode(struct PrismBoard *b, struct PrismMode *m)
{
    struct A314Priv *p = b->priv;
    if (!ar_CheckMode(b, m))
        return FALSE;
    p->w = m->width;
    p->h = m->height;
    p->pitch = m->bytesPerRow;
    p->bpp = board_bpp(m->format);
    p->gen++;
    p->modeDirty = 1;
    ar_wake(p);
    return TRUE;
}

static void ar_SetDisplayStart(struct PrismBoard *b, ULONG off)
{
    struct A314Priv *p = b->priv;
    if (off == p->disp)
        return;
    p->disp = off;
    p->gen++;
    ar_mark(p, 0, AR_MAX_H - 1, ROW_DIFF);
    ar_wake(p);
}

static void ar_SetPalette(struct PrismBoard *b, UWORD first, UWORD count, const UBYTE *rgb)
{
    struct A314Priv *p = b->priv;
    UWORD i;
    for (i = 0; i < count && first + i < 256; i++, rgb += 3) {
        UWORD v = ((UWORD)(rgb[0] & 0xF8) << 8) | ((UWORD)(rgb[1] & 0xFC) << 3) | (rgb[2] >> 3);
        p->pal[(first + i) * 2]     = (UBYTE)v;
        p->pal[(first + i) * 2 + 1] = (UBYTE)(v >> 8);
    }
    p->palDirty = 1;
    ar_wake(p);
}

static void ar_SetSwitch(struct PrismBoard *b, BOOL rtg)
{
    struct A314Priv *p = b->priv;
    if (p->rtg == (rtg ? 1 : 0))
        return;
    p->rtg = rtg ? 1 : 0;
    p->switchDirty = 1;
    ar_wake(p);
}

static void ar_Shutdown(struct PrismBoard *b)
{
    ar_SetSwitch(b, FALSE);
}

static BOOL ar_read(struct PrismBoard *b, const struct PrismSurface *s, ULONG off,
                    APTR buf, ULONG count)
{
    struct A314Priv *p = b->priv;
    ULONG a = s->offset + off;
    if (a > p->devSize || count > p->devSize - a)
        return FALSE;
    CopyMem(p->dev + a, buf, count);
    return TRUE;
}

/* PrismD hands over the changed span of a row (or of several): copy it, and
 * mark the shown rows it covers for the sender. */
static BOOL ar_write(struct PrismBoard *b, const struct PrismSurface *s, ULONG off,
                     const void *data, ULONG count)
{
    struct A314Priv *p = b->priv;
    ULONG a = s->offset + off, e, d0, d1, pitch = p->pitch;
    if (a > p->devSize || count > p->devSize - a)
        return FALSE;
    if (!count)
        return TRUE;
    CopyMem((APTR)data, p->dev + a, count);
    e = a + count;
    d0 = p->disp;
    d1 = d0 + pitch * p->h;
    if (p->bpp && pitch && e > d0 && a < d1) {
        ULONG r0 = ((a > d0 ? a : d0) - d0) / pitch;
        ULONG r1 = ((e < d1 ? e : d1) - 1 - d0) / pitch;
        ar_mark(p, (UWORD)r0, (UWORD)r1, ROW_DIFF);
        ar_wake(p);
    }
    return TRUE;
}

static const struct PrismOps ar_ops = { .read = ar_read, .write = ar_write };

/* ---- the sender process ------------------------------------------------- */

static BOOL ar_quit(struct A314Priv *p)
{
    return p->quit || (SetSignal(0, 0) & SIGBREAKF_CTRL_C);
}

/* a314.device's library call TranslateAddressA314 (LVO -42, a0 = address):
 * the A314 address of memory the Pi can reach, INVALID_A314_ADDRESS for
 * anything else - always so on the clockport A314, which shares none */
static ULONG ar_translate(struct Library *base, APTR addr)
{
    register ULONG d0 __asm("d0");
    register struct Library *a6 __asm("a6") = base;
    register APTR a0 __asm("a0") = addr;
    __asm volatile ("jsr -42(%%a6)"
                    : "=r"(d0), "+r"(a0)
                    : "r"(a6)
                    : "d1", "a1", "cc", "memory");
    return d0;
}

static void ar_shm_free(struct A314Priv *p)
{
    if (p->shm)
        FreeMem(p->shm, p->shmSize);
    p->shm = NULL;
    p->shmSize = p->shmAddr = 0;
}

/* The frame of a w x h mode in memory the Pi can read (A314-TD, -FE): only
 * there, only if it fits (TD shares 1 MB of chip RAM, a 640x480 16-bit
 * frame is 600 KB), and not with ENV:A314RTG_STREAM set. Else the pixels
 * are streamed as on the clockport. */
static void ar_shm_setup(struct A314Priv *p, UWORD w, UWORD h, UBYTE bpp)
{
    UBYTE c;
    ULONG size = (ULONG)w * bpp * h, addr;
    ar_shm_free(p);
    if (!p->open || GetVar((STRPTR)"A314RTG_STREAM", &c, 1, GVF_GLOBAL_ONLY) >= 0)
        return;
    if (!(p->shm = AllocMem(size, MEMF_A314 | MEMF_CLEAR)))
        return;
    p->shmSize = size;
    addr = ar_translate((struct Library *)p->ior->a314_Request.io_Device, p->shm);
    if (addr == INVALID_A314_ADDRESS) {
        ar_shm_free(p);
        return;
    }
    p->shmAddr = addr;
}

static void ar_close(struct A314Priv *p)
{
    ar_shm_free(p);
    if (p->open)
        CloseDevice((struct IORequest *)p->ior);
    p->open = p->connected = FALSE;
    p->outLen = 0;
}

static BOOL ar_open(struct A314Priv *p)
{
    if (!p->port && !(p->port = CreateMsgPort()))
        return FALSE;
    if (!p->ior && !(p->ior = (struct A314_IORequest *)
                     CreateIORequest(p->port, sizeof(struct A314_IORequest))))
        return FALSE;
    if (OpenDevice((STRPTR)"a314.device", 0, (struct IORequest *)p->ior, 0))
        return FALSE;
    p->open = TRUE;
    return TRUE;
}

/* One connect, at most about 4 s: on a cold boot the Pi comes up after the
 * Amiga, and the caller tries again. */
static BOOL ar_connect(struct A314Priv *p)
{
    struct A314_IORequest *r = p->ior;
    int i;
    r->a314_Request.io_Command = A314_CONNECT;
    r->a314_Request.io_Error = 0;
    r->a314_Socket = (ULONG)p->port;
    r->a314_Buffer = (STRPTR)"rtg";
    r->a314_Length = 3;
    SendIO((struct IORequest *)r);
    for (i = 0; i < 20 && !CheckIO((struct IORequest *)r); i++)
        Delay(10);
    if (!CheckIO((struct IORequest *)r))
        AbortIO((struct IORequest *)r);
    WaitIO((struct IORequest *)r);
    return r->a314_Request.io_Error == A314_CONNECT_OK;
}

/* send what is gathered; FALSE = the stream is gone */
static BOOL ar_flush(struct A314Priv *p)
{
    struct A314_IORequest *r = p->ior;
    if (!p->outLen)
        return TRUE;
    r->a314_Request.io_Command = A314_WRITE;
    r->a314_Request.io_Error = 0;
    r->a314_Socket = (ULONG)p->port;
    r->a314_Buffer = (STRPTR)p->out;
    r->a314_Length = p->outLen;
    DoIO((struct IORequest *)r);
    p->outLen = 0;
    return r->a314_Request.io_Error == A314_WRITE_OK;
}

/* add one command (whole commands only: rtg.py takes them across writes,
 * but a write never splits one) */
static BOOL ar_put(struct A314Priv *p, const UBYTE *c, UWORD n)
{
    if (p->outLen + n > WIRE_MAX && !ar_flush(p))
        return FALSE;
    CopyMem((APTR)c, p->out + p->outLen, n);
    p->outLen += n;
    return TRUE;
}

#define PW(buf, o, v) ((buf)[(o)] = (UBYTE)((v) >> 8), (buf)[(o) + 1] = (UBYTE)(v))

/* One row of a 16-bit screen. Each pixel is read once, and that value goes
 * both to the Pi and into `sent` - a pixel drawn again while the slow write
 * is under way is then different from `sent` and goes next time. */
static BOOL ar_row16(struct A314Priv *p, const UBYTE *frow, UBYTE *srow, UWORD y, UWORD w, BOOL all)
{
    UBYTE *c = p->cmd;
    UWORD x = 0;
    while (x < w) {
        UWORD x0, x1, first, i;
        BOOL uniform = TRUE;
        if (!all)
            while (x < w && *(const UWORD *)(frow + x * 2) == *(UWORD *)(srow + x * 2))
                x++;
        if (x >= w)
            break;
        x0 = x;
        if (all)
            x = w;
        else
            while (x < w && *(const UWORD *)(frow + x * 2) != *(UWORD *)(srow + x * 2))
                x++;
        x1 = x;
        first = *(const volatile UWORD *)(frow + x0 * 2);
        for (i = x0 + 1; i < x1; i++)
            if (*(const UWORD *)(frow + i * 2) != first) {
                uniform = FALSE;
                break;
            }
        if (uniform && x1 - x0 >= FILL_MIN_RUN) {
            c[0] = CMD_FILL;
            PW(c, 1, x0); PW(c, 3, y); PW(c, 5, x1 - x0);
            c[7] = (UBYTE)(first >> 8);
            c[8] = (UBYTE)first;
            for (i = x0; i < x1; i++)
                *(UWORD *)(srow + i * 2) = first;
            if (!ar_put(p, c, 9))
                return FALSE;
            continue;
        }
        for (i = x0; i < x1; ) {
            UWORD n = x1 - i, k;
            if (n > PIX_PER_CMD)
                n = PIX_PER_CMD;
            c[0] = CMD_PIXELS;
            PW(c, 1, i); PW(c, 3, y);
            c[5] = (UBYTE)n;
            for (k = 0; k < n; k++) {
                UWORD px = *(const volatile UWORD *)(frow + (i + k) * 2);
                *(UWORD *)(srow + (i + k) * 2) = px;
                c[6 + k * 2] = (UBYTE)(px >> 8);
                c[7 + k * 2] = (UBYTE)px;
            }
            if (!ar_put(p, c, 6 + n * 2))
                return FALSE;
            i += n;
        }
    }
    return TRUE;
}

static BOOL ar_row8(struct A314Priv *p, const UBYTE *frow, UBYTE *srow, UWORD y, UWORD w, BOOL all)
{
    UBYTE *c = p->cmd;
    UWORD x = 0;
    while (x < w) {
        UWORD x0, x1, i;
        UBYTE first;
        BOOL uniform = TRUE;
        if (!all)
            while (x < w && frow[x] == srow[x])
                x++;
        if (x >= w)
            break;
        x0 = x;
        if (all)
            x = w;
        else
            while (x < w && frow[x] != srow[x])
                x++;
        x1 = x;
        first = ((const volatile UBYTE *)frow)[x0];
        for (i = x0 + 1; i < x1; i++)
            if (frow[i] != first) {
                uniform = FALSE;
                break;
            }
        if (uniform && x1 - x0 >= FILL_MIN_RUN) {
            c[0] = CMD_FILL8;
            PW(c, 1, x0); PW(c, 3, y); PW(c, 5, x1 - x0);
            c[7] = first;
            memset(srow + x0, first, x1 - x0);
            if (!ar_put(p, c, 8))
                return FALSE;
            continue;
        }
        for (i = x0; i < x1; ) {
            UWORD n = x1 - i, k;
            if (n > IDX_PER_CMD)
                n = IDX_PER_CMD;
            c[0] = CMD_PIXELS8;
            PW(c, 1, i); PW(c, 3, y);
            c[5] = (UBYTE)n;
            for (k = 0; k < n; k++)
                srow[i + k] = c[6 + k] = ((const volatile UBYTE *)frow)[i + k];
            if (!ar_put(p, c, 6 + n))
                return FALSE;
            i += n;
        }
    }
    return TRUE;
}

/* The Pi has to get everything again (new mode, its screen cleared, new
 * palette). It shows black after SETMODE and SETSWITCH 0: in 16-bit that
 * is pixel 0, so `sent` is cleared and only the rest goes; in 8-bit black
 * is no particular index, so whole rows go. */
static void ar_invalidate(struct A314Priv *p)
{
    if (p->bpp == 2) {
        memset(p->sent, 0, AR_SENT);
        ar_mark(p, 0, AR_MAX_H - 1, ROW_DIFF);
    } else
        ar_mark(p, 0, AR_MAX_H - 1, ROW_ALL);
}

/* Everything pending, once. FALSE = the stream is gone. */
static BOOL ar_pass(struct A314Priv *p)
{
    UBYTE *c = p->cmd;
    UWORD gen = p->gen, w, h, y;
    ULONG disp, pitch;
    UBYTE bpp;

    if (p->modeDirty) {
        p->modeDirty = 0;
        c[0] = CMD_SETMODE;
        PW(c, 1, p->w); PW(c, 3, p->h);
        c[5] = p->bpp * 8;
        if (!ar_put(p, c, 6))
            return FALSE;
        if (p->bpp == 1)
            p->palDirty = 1;
        ar_shm_setup(p, p->w, p->h, p->bpp);
        if (p->shm) {
            ULONG a = p->shmAddr;
            c[0] = CMD_SHMMODE;
            PW(c, 1, (UWORD)(a >> 16)); PW(c, 3, (UWORD)a);
            PW(c, 5, p->w * p->bpp);
            if (!ar_put(p, c, 7))
                return FALSE;
        }
        ar_invalidate(p);
    }
    if (p->palDirty) {
        UWORD first;
        p->palDirty = 0;
        for (first = 0; first < 256; first += PAL_PER_CMD) {
            UWORD n = 256 - first;
            if (n > PAL_PER_CMD)
                n = PAL_PER_CMD;
            c[0] = CMD_SETPALETTE;
            c[1] = (UBYTE)first;
            c[2] = (UBYTE)n;
            CopyMem(p->pal + first * 2, c + 3, n * 2);
            if (!ar_put(p, c, 3 + n * 2))
                return FALSE;
        }
        /* the Pi turns indices into colours as they arrive */
        if (p->bpp == 1)
            ar_mark(p, 0, AR_MAX_H - 1, ROW_ALL);
    }
    if (p->switchDirty) {
        p->switchDirty = 0;
        c[0] = CMD_SETSWITCH;
        c[1] = p->rtg;
        if (!ar_put(p, c, 2))
            return FALSE;
        if (!p->rtg && !ar_flush(p))
            return FALSE;
        ar_invalidate(p);
    }
    if (!p->rtg)
        return ar_flush(p);

    w = p->w; h = p->h; bpp = p->bpp; disp = p->disp; pitch = p->pitch;
    if (!bpp || !w || !h || disp + pitch * h > p->devSize)
        return ar_flush(p);
    /* A314-TD/FE: copy the marked rows into the shared frame and tell the
     * Pi which to read - a few bytes on the stream instead of the pixels */
    if (p->shm && p->shmSize == (ULONG)w * bpp * h) {
        ULONG rb = (ULONG)w * bpp;
        y = 0;
        while (y < h) {
            UWORD y0;
            if (!p->rows[y]) {
                y++;
                continue;
            }
            for (y0 = y; y < h && p->rows[y]; y++) {
                p->rows[y] = 0;
                CopyMem(p->dev + disp + (ULONG)y * pitch, p->shm + (ULONG)y * rb, rb);
            }
            c[0] = CMD_SHMROWS;
            PW(c, 1, y0); PW(c, 3, y - y0);
            if (!ar_put(p, c, 5))
                return FALSE;
            if (p->gen != gen || p->modeDirty || p->switchDirty || ar_quit(p))
                break;
        }
        return ar_flush(p);
    }
    for (y = 0; y < h; y++) {
        UBYTE how = p->rows[y];
        const UBYTE *frow;
        UBYTE *srow;
        BOOL ok;
        if (!how)
            continue;
        p->rows[y] = 0;
        frow = p->dev + disp + (ULONG)y * pitch;
        srow = p->sent + (ULONG)y * w * bpp;
        ok = bpp == 2 ? ar_row16(p, frow, srow, y, w, (how & ROW_ALL) != 0)
                      : ar_row8(p, frow, srow, y, w, (how & ROW_ALL) != 0);
        if (!ok)
            return FALSE;
        /* a new mode or screen: start again with it */
        if (p->gen != gen || p->modeDirty || p->switchDirty || ar_quit(p))
            break;
    }
    return ar_flush(p);
}

static BOOL ar_pending(struct A314Priv *p)
{
    UWORD y;
    if (p->modeDirty || p->palDirty || p->switchDirty)
        return TRUE;
    if (!p->rtg)
        return FALSE;
    for (y = 0; y < p->h && y < AR_MAX_H; y++)
        if (p->rows[y])
            return TRUE;
    return FALSE;
}

static void ar_sender(void)
{
    struct A314Priv *p = &priv;
    for (;;) {
        if (ar_quit(p))
            break;
        if (!p->connected) {
            /* nothing to show yet: wait for the first mode */
            if (!p->bpp) {
                Wait(SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F);
                continue;
            }
            if (!p->open && !ar_open(p)) {
                Delay(100);
                continue;
            }
            if (!ar_connect(p)) {
                ar_close(p);
                Delay(100);
                continue;
            }
            p->connected = TRUE;
            p->modeDirty = 1;
            p->palDirty = p->bpp == 1;
            p->switchDirty = 1;
        }
        SetSignal(0, SIGBREAKF_CTRL_F);
        if (!ar_pass(p)) {
            ar_close(p);
            continue;
        }
        if (!ar_pending(p))
            Wait(SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F);
    }
    /* last words: the Amiga's picture back on the Pi's side */
    if (p->connected) {
        p->cmd[0] = CMD_SETSWITCH;
        p->cmd[1] = 0;
        if (ar_put(p, p->cmd, 2))
            ar_flush(p);
    }
    ar_close(p);
    if (p->ior) {
        DeleteIORequest((struct IORequest *)p->ior);
        p->ior = NULL;
    }
    if (p->port) {
        DeleteMsgPort(p->port);
        p->port = NULL;
    }
    /* Forbid holds until this process is gone, so driver_retain (which
     * polls for NULL) cannot let the module be unloaded under it */
    Forbid();
    p->sender = NULL;
}

/* ---- the probe ---------------------------------------------------------- */

/* a314.device in memory, or on disk to be loaded: the Pi itself may not be
 * up yet (it boots with the Amiga), so it is not asked here. */
static BOOL ar_present(void)
{
    struct Node *n;
    BPTR lock;
    Forbid();
    n = FindName(&SysBase->DeviceList, (STRPTR)"a314.device");
    Permit();
    if (n)
        return TRUE;
    if ((lock = Lock((STRPTR)"DEVS:a314.device", ACCESS_READ))) {
        UnLock(lock);
        return TRUE;
    }
    return FALSE;
}

static void ar_free(struct A314Priv *p)
{
    if (p->dev)
        FreeVec(p->dev);
    if (p->sent)
        FreeVec(p->sent);
    p->dev = p->sent = NULL;
}

static BOOL ar_probe(struct PrismBoard *b)
{
    struct A314Priv *p = &priv;
    ULONG fast = MEMF_FAST;
    if (!ar_present())
        return FALSE;
    memset(p, 0, sizeof(*p));
    if (!AvailMem(MEMF_FAST))
        fast = MEMF_ANY;
    /* 4 MB when there is plenty, else 2 MB: one 1024x768 16-bit screen is 1.5 MB */
    p->devSize = AvailMem(fast | MEMF_LARGEST) > (24UL << 20) ? (4UL << 20) : (2UL << 20);
    p->dev = AllocVec(p->devSize, fast | MEMF_CLEAR);
    p->sent = AllocVec(AR_SENT, fast | MEMF_CLEAR);
    if (!p->dev || !p->sent) {
        ar_free(p);
        return FALSE;
    }
    p->parent = FindTask(NULL);
    p->sender = (struct Task *)CreateNewProcTags(NP_Entry, (ULONG)ar_sender,
                                                 NP_Name, (ULONG)"A314RTG sender",
                                                 NP_StackSize, 8192,
                                                 NP_Priority, 0,
                                                 TAG_DONE);
    if (!p->sender) {
        ar_free(p);
        return FALSE;
    }
    b->name      = "A314RTG (Raspberry Pi)";
    b->configDev = NULL;
    b->regs      = NULL;
    b->vram      = p->dev;
    b->vramSize  = p->devSize;
    b->formats   = PF_BIT(PF_CLUT8) | PF_BIT(PF_RGB565LE);
    b->flags     = PBF_SHADOW;
    b->maxWidth  = AR_MAX_W;
    b->maxHeight = AR_MAX_H;
    b->priv      = p;
    b->ops       = &ar_ops;

    b->setMode         = ar_SetMode;
    b->checkMode       = ar_CheckMode;
    b->setDisplayStart = ar_SetDisplayStart;
    b->setPalette      = ar_SetPalette;
    b->setSwitch       = ar_SetSwitch;
    b->shutdown        = ar_Shutdown;
    return TRUE;
}

#ifdef PRISM_DRIVER_MODULE
BOOL driver_probe(struct PrismBoard *b, const struct PrismDriverConfig *config)
{
    (void)config;
    return ar_probe(b);
}

/* PrismD has stopped: end the sender (it gives the Pi a last SETSWITCH 0)
 * and give the memory back. A sender stuck in a write to a dead link for
 * more than 10 s keeps its memory - it may still touch it. */
void driver_retain(void)
{
    struct A314Priv *p = &priv;
    int i;
    if (!p->sender)
        return;
    p->quit = 1;
    Signal(p->sender, SIGBREAKF_CTRL_C);
    for (i = 0; i < 200 && p->sender; i++)
        Delay(5);
    if (!p->sender)
        ar_free(p);
}
#endif
