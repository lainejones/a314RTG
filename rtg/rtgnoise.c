/*
 * rtgnoise.c - worst-case speed test: open an RTG screen by DisplayID and
 * fill its whole bitmap with pseudo-random pixels (nothing for the diff to
 * compress into fills), hold it, close.
 *
 *   rtgnoise <hexModeID> [seconds]      default 40 s
 *
 * Time the arrival on the Pi with a framebuffer sampler.
 */

#include <exec/types.h>
#include <intuition/intuition.h>
#include <cybergraphics/cybergraphics.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/cybergraphics.h>
#include <stdio.h>
#include <stdlib.h>

struct Library *CyberGfxBase;

int main(int argc, char **argv)
{
    ULONG mode, secs = 40, base = 0, bpr = 0, y, x, s = 0x12345678UL;
    struct Screen *scr;
    APTR lock;

    if (argc < 2) { printf("usage: rtgnoise <hexModeID> [seconds]\n"); return 10; }
    mode = strtoul(argv[1], NULL, 16);
    if (argc > 2) secs = atol(argv[2]);
    if (!(CyberGfxBase = OpenLibrary((STRPTR)"cybergraphics.library", 40))) {
        printf("rtgnoise: no cybergraphics.library\n"); return 10;
    }
    scr = OpenScreenTags(NULL, SA_DisplayID, mode, SA_Depth, 16,
                         SA_ShowTitle, FALSE, SA_Quiet, TRUE, TAG_DONE);
    if (!scr) { printf("rtgnoise: screen did not open\n"); CloseLibrary(CyberGfxBase); return 5; }

    lock = LockBitMapTags(scr->RastPort.BitMap, LBMI_BASEADDRESS, (ULONG)&base,
                          LBMI_BYTESPERROW, (ULONG)&bpr, TAG_DONE);
    if (lock && base) {
        for (y = 0; y < (ULONG)scr->Height; y++) {
            ULONG *row = (ULONG *)(base + y * bpr);
            for (x = 0; x < (ULONG)scr->Width / 2; x++) {
                s ^= s << 13; s ^= s >> 17; s ^= s << 5;
                row[x] = s;
            }
        }
        UnLockBitMap(lock);
        printf("rtgnoise: %dx%d filled (bpr %lu)\n", scr->Width, scr->Height, bpr);
    } else {
        if (lock) UnLockBitMap(lock);
        printf("rtgnoise: could not lock the bitmap\n");
    }
    Delay(secs * 50);
    CloseScreen(scr);
    CloseLibrary(CyberGfxBase);
    return 0;
}
