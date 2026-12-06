# A314RTG.driver - the A314's Pi as a PrismRTG display

A native [PrismRTG](https://github.com/lainejones/PrismRTG) board driver for
the same Pi-side `rtg` service (`pi/rtg.py`) the Picasso96 card uses. It
stays in this repository for now; it is not part of PrismRTG's package.

**Licence:** this folder is GPL-3.0-only (see `LICENSE` here), because the
driver is linked with PrismRTG's GPL module glue. The rest of A314RTG stays
MIT.

## How it works

The board is a PrismRTG "shadow" board: PrismD draws into its own copies of
the bitmaps and hands the driver only the changed span of each shown row.
The driver keeps its "VRAM" in fast RAM, marks those rows, and a sender
process of its own compares them with what the Pi already shows and streams
the differences with A314RTG's protocol, several commands to an A314 write.

8-bit and 16-bit, 320x200 up to 1024x768. No blitter, no sprite.

**A314-TD / A314-FE (untested, no board here yet):** these share memory
with the Pi (the trapdoor's 1 MB of chip RAM). There the driver keeps the
shown frame in that memory, copies the changed rows into it and only tells
the Pi which rows to read (`SHMMODE`/`SHMROWS`); `pi/rtg.py` then reads them
itself through a314d instead of every pixel crossing the stream. A mode
whose frame doesn't fit (a 640x480 16-bit frame is 600 KB) is streamed as
on the clockport. `SetEnv A314RTG_STREAM 1` forces streaming, to compare.
The clockport A314 shares no memory and always streams.

## Build

Inside WSL, with a PrismRTG checkout next to this repository:

    sh prism/build.sh                 # or: sh prism/build.sh /path/to/PrismRTG

gives `prism/out/A314RTG.driver`.

## Use

Copy it to `LIBS:Prism/`, install PrismRTG (its installer backs Picasso96
up), and set `BOARD=A314RTG` in `ENVARC:Prism.prefs`. The Pi side is the
same as for the card (`pi/install.sh`).

Tested on an A1200 (68030, OS 3.2.3, clockport A314, Pi Zero 2 W) with
PrismRTG 1.5 beta 4: p96test passes at 8 and 16 bit, pictures match, a full
screen of noise at 640x480 16-bit arrives in about 4 s.
