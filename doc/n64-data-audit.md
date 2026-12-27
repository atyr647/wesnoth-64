# What fills the console's heap, and how to shrink it

Measured with `-DN64_HEAP_PROFILE=ON` on ares at the first map frame of Heir to
the Throne, scenario 1. The profiling build reports 27.1 MiB live (a normal
build 25.0 MiB); about 3.3 MiB of RAM frames back it (up to 1.5 MiB more on loan).

## Where it goes (measured)

| Holder | KiB | blocks |
|---|---|---|
| Image pixels (decoded surfaces and the renderer's texture copies) | 7997 | 2747 |
| Config trees (WML in memory) | 5550 | 91311 |
| Unit animations | 5053 | 14666 |
| Other strings and containers | 1731 | 42942 |
| Lua | 1335 | 28742 |
| Terrain builder and map | 1181 | 15405 |
| Image bookkeeping (existence checks, locators) | 842 | 22346 |
| SD card file index (ours) | 832 | 9057 |
| Translatable strings | 831 | 22706 |
| Unit types, units, movetypes | 641 | 2952 |
| Colour mappings | 581 | 8576 |
| GUI widgets and themes | 576 | 4764 |
| Fonts and text | 278 | 47 |

Grouping is by the allocating function and one caller above it, so lines near
a boundary (strings, containers) are approximate.

Object sizes on the console (bytes): animation frame 688, animation particle
792, unit_animation 992, unit 1148, unit_type 824, attack_type 192, config
object 64, config attribute node 72, std::string 24, attribute value 32.

Sampled small objects repeating an earlier one byte for byte: about 9 %.
Zero words in them: 36 %.

## Ways to shrink it (savings are estimates, not measured)

In the order I would do them.

1. **Animation frames** (5.1 MiB; save about 3 to 3.5). A frame carries some 18
   animatable properties of 40 bytes each whether used or not
   (units/frame.hpp), and every particle carries one more full set as its
   override. Allocate a property only when the WML sets it, and the override
   only when used. Same behaviour; change stays in units/frame and
   units/animation. Also speeds up copies (every animation started is a copy).
   First step: count how many properties are really empty.
2. **SD file index** (0.8 MiB; save about 0.6). One name pool and 8 bytes per
   entry instead of a std::string and a 40 byte record. Our code only. Goes
   away entirely once the data is in ROM.
3. **Terrain builder** (1.2 MiB; save perhaps 0.4). Per-tile vectors to packed
   arrays.
4. **Translatable strings** (0.8 MiB; save about 0.2). One allocation instead
   of two (make_shared); no translated copy where it equals the original.
5. **Config attributes** (5.5 MiB in all; save about 1.5 to 2). Key as a
   pointer to one shared copy of the name (4 bytes, not a 24 byte string), and
   a sorted vector instead of a std::map per node. Order and behaviour can stay
   the same, but config is used everywhere: the largest and riskiest change.
   Also worth finding first: who keeps copies of whole trees.
6. **Images** (8.0 MiB). The surface caches are already limited, to 1 MiB for
   each of three kinds; textures and lit surfaces are not limited.
   a. One shared limit instead of three: up to 2 MiB, but more PNG decoding,
      which may cost more time than it saves. Measure.
   b. Drop a texture's heap copy and rebuild it on demand: up to about 2.5.
   c. Bake images in the renderer's own format into ROM and read them from
      there: removes most of both, and belongs with the 64 MiB art work.
7. **Colour mappings** (0.6 MiB). Not yet understood; look before changing.

Not worth it: sharing identical strings (9 % repeats), Lua (1.3 MiB, includes
garbage), unit types and units (0.6 MiB).

Items 1 to 4 come to about 4 to 5 MiB with low risk; adding 5 and 6 perhaps
9 to 10 of 27.

## What this does not tell

Live bytes are not the same as swapped bytes. Time is saved only for data the
loading code touches, so no load-time figure follows from these numbers. Each
change should be timed on its own.

## Done

**1. Animation frames** (units/frame_private.hpp, `optional_progressive`,
`optional_string`): 25044 -> 22996 KiB live at the first map frame, 2.0 MiB
(less than the estimate). First map frame 506 s against 513 s for the build
before it: no real difference from one run each.

## Open: intermittent crashes

Cause: the test runs' `--n64-watchdog` report printed from a timer interrupt.
A stall over 200 ms between libdragon's last look at the RSP syncpoint and its
clock read makes `rspq_syncpoint_wait` report a timeout although the RSP had
finished. Late in the game the crash screen then cannot allocate its
framebuffers, so it shows `__safe_buffer[i] != NULL` instead. A forced 300 ms
stall in that window reproduces it. The report is now printed from the
allocator. A normal boot never ran the watchdog.

That is one route only: a later run with the fix still died with the same
assertion. `__rsp_crash` is now wrapped to print its message first.

Two further runs with the message logging (to 1700 s and 1946 s) did not crash,
so the second route is still unidentified.

**2. SD directory listings** (n64_vfs.cpp): 22996 -> 22536 KiB, 460 KiB.

**4. Translatable strings** (tstring): 22536 -> 22097 KiB, 440 KiB. Ran to
1474 s without a crash.

The second route, seen with the message logging at 1414 s: RSP halted and
broke at pc 0x018 with SIG_MORE set (SP status 0x7003), RDP idle: queued
commands and nobody to run them. A 20 ms timer (SDL_n64render.c,
`rsp_wake_cb`) restarts it from that state and counts. Two runs with it (to
1966 s and 2033 s) neither crashed nor counted a single restart, so the fix is
still unproven.

## Setup scripts

Heir to the Throne 1, prestart events, ares: 249 s, of which 179 s paging.
`spawn_npcs` creates 18 units (31 s), then `store_npcs` stores, edits and
rebuilds them through `{MODIFY_UNIT}` (`[unstore_unit]` x54: 53 s,
`[store_unit]` x55: 26 s, `[foreach]` itself: 31 s). Stock WML, left as is.
Lending the renderer's draw target too (loan 1024 -> 1536 KiB while nothing is
drawn): 217 s, first map frame 473 to 482 s (was 509).

## Idle redraw: texture thrash

An idle map redraw used 2303 KiB of textures (two 640x240 RGBA32 buffers are
1200 KiB of it) against a 1766 KiB budget, so LRU eviction reloaded every
texture from swapped heap on every frame. Off-screen buffers that stay opaque
are now RGBA16, like the display.

| idle redraw (ares) | before | after |
|---|---|---|
| frame time | ~4.2 s | ~2.6 s |
| heap referenced | ~7.1 MB | ~4.4 MB |
| page faults | ~700 | ~465 |

Still ~2.3 s of each frame is in the pager.

Screens now lack faint leftover content that older builds showed in black map
areas. Likely cause (inferred, not compared with stock): the RGBA32 map buffer
held RDP coverage in its alpha byte, so blits blended with the previous frame.

## Idle redraw: static terrain walk

Only 11 of 89 visible hexes animate in this scene, but update_animation()
visited (and wrote to) every image of every visible hex each frame. Tiles
whose images are all static are now skipped.

| idle redraw (ares, mean of 60 frames) | before | after |
|---|---|---|
| frame time | 2.65 s | 2.35 s |
| heap referenced | 4.4 MB | 4.1 MB |
| page faults | 464 | 431 |

Profiler note: code that an interrupt runs from swappable memory skews the
samples, which are read from EPC (rsp_wake_cb showed as the top cost; it is
now resident).
