/**
 * n64_pager.c -- demand paging of code/rodata from ROM (see n64_pager.h).
 *
 * MUST stay resident: compiled without LTO and placed in kseg0 by
 * cmake/n64_paged.ld. It may only call resident code (libdragon, libc).
 *
 * Mechanism
 *   - The paged image is linked at PG_VBASE (0xC0000000, kseg2) and stored in
 *     ROM as "<target>.pgc". Each TLB entry maps an even/odd pair of 16 KiB
 *     pages; with 16 KiB pages the caches' index bits lie inside the page
 *     offset, so virtual and physical indices agree and hit-invalidating a
 *     frame through its kseg0 address is enough to keep I/D caches coherent.
 *   - Any TLB miss in the paged range (refill or invalid entry) reaches the
 *     libdragon exception handler, which calls pager_exception(). That either
 *     re-installs the TLB entry of a resident page (a "refill") or loads the
 *     page from ROM into a frame (a "fault"), evicting with a clock policy.
 *   - libdragon clears EXL before calling handlers, so faults are re-entrant:
 *     paged code may run in interrupt callbacks and in the crash inspector.
 *   - Pages are mapped read-only (D=0): a stray write into code or rodata
 *     raises a TLB-modification exception and is reported as a crash.
 */

#include <stdarg.h>
#include "n64_pager.h"

#include <libdragon.h>
#include <cop0.h>
#include <dma.h>
#include <exception.h>
#include <n64sys.h>
#include <malloc.h>
#include <string.h>

extern uint32_t rompak_search_ext(const char* ext);       // libdragon rompak.c

extern char __paged_start[];
extern char __paged_end[];

// Frame pool size. A target may define its own (strong) value.
__attribute__((weak)) uint32_t n64_pager_frames_requested = 160;   // 2.5 MiB

// ---------------------------------------------------------------------------
// Regions. Page indices are global: code pages [0, s_ncode), heap pages
// [s_ncode, s_ncode + s_nheap).
//   code  PG_VBASE (0xC0000000)  read-only, backed by the ROM (.pgc)
//   heap  VH_BASE  (0xD0000000)  read/write, zero on first touch, backed by
//                               SummerCart64 SDRAM (swap) beyond the ROM
// ---------------------------------------------------------------------------
#define MAX_PAGES 8192u          // 128 MiB of virtual space
#define NO_FRAME  0xFFFFu
#define F_DIRTY   1u             // heap page modified since loaded
#define F_SWAPPED 2u             // heap page has a copy in swap

// SummerCart64 (registers as in libdragon's usb.c)
#define SC64_REG_SR_CMD     0x1FFF0000u
#define SC64_REG_DATA_0     0x1FFF0004u
#define SC64_REG_DATA_1     0x1FFF0008u
#define SC64_REG_IDENTIFIER 0x1FFF000Cu
#define SC64_REG_KEY        0x1FFF0010u
#define SC64_V2_IDENTIFIER  0x53437632u
#define SC64_CMD_CONFIG_SET 'C'
#define SC64_CFG_ROM_WRITE_ENABLE 1u
// Swap: cartridge SDRAM from the end of the ROM image up to the USB debug
// area. The ROM's last TOC entry is an end marker ("rom.end", added by
// n64_create_paged_rom), so the swap never overlaps ROM data. libdragon's USB
// log (debug_init_usblog, used by n64_main) stages every debugf line in the
// top 8 MiB of the 64 MiB cartridge space (usb.c DEBUG_ADDRESS, 0x13800000):
// the swap must stop below it, or log output overwrites swapped pages.
// A build without the USB log (N64_NO_USB_LOG) can use up to the IS-Viewer window.
#ifdef N64_NO_USB_LOG
#define SWAP_CART_END       0x13FC0000u
#else
#define SWAP_CART_END       0x13800000u
#endif
static uint32_t s_swap_base;

static uint16_t s_pte[MAX_PAGES];            // page -> frame (NO_FRAME if absent)
static uint8_t  s_flags[MAX_PAGES];
typedef struct { int32_t page; uint8_t ref; } frame_t;
static frame_t*  s_frames;
static uint8_t*  s_pool;                     // kseg0 address of frame 0
// Extra frames lent by the renderer while its texture memory is idle (loading
// screens). The physical heap is fragmented by then, so they are borrowed in
// small chunks: frame s_base_frames + i lives in chunk i / CHUNK_FRAMES.
#define CHUNK_FRAMES 8u                      // 128 KiB
#define MAX_CHUNKS   12u
#define EXTRA_FRAMES (CHUNK_FRAMES * MAX_CHUNKS)   // 1.5 MiB
static uint8_t*  s_chunk[MAX_CHUNKS];
static uint32_t  s_nchunks;
static uint32_t  s_base_frames;
static inline uint8_t* frame_addr(uint32_t fi) {
    if (fi < s_base_frames) return s_pool + fi * PG_SIZE;
    const uint32_t i = fi - s_base_frames;
    return s_chunk[i / CHUNK_FRAMES] + (i % CHUNK_FRAMES) * PG_SIZE;
}
static uint32_t  s_nframes, s_ncode, s_nheap, s_rom, s_hand;
static n64_pager_stats_t s_stats;
static exception_handler_t s_prev_handler;
static int s_ready;

static inline int is_heap(uint32_t page) { return page >= s_ncode; }
static inline uint32_t page_va(uint32_t page) {
    return is_heap(page) ? VH_BASE + (page - s_ncode) * PG_SIZE : PG_VBASE + page * PG_SIZE;
}
// Global page index of a virtual address, or -1.
static inline int32_t va_page(uint32_t va) {
    if (va >= PG_VBASE && va < PG_VBASE + s_ncode * PG_SIZE) return (int32_t)((va - PG_VBASE) >> PG_SHIFT);
    if (va >= VH_BASE && va < VH_BASE + s_nheap * PG_SIZE) return (int32_t)(s_ncode + ((va - VH_BASE) >> PG_SHIFT));
    return -1;
}

// Heap pages beyond what the cartridge SDRAM holds swap to a file on the SD
// card (attached after the card is mounted, see n64_pager_attach_sd_swap).
#define SD_SWAP_MAX_PAGES   4096u            /* 64 MiB */
#define SD_UNIT             4096u            /* swap file mapped in 4 KiB units */
static uint32_t  s_nsdram;                   // heap pages backed by SDRAM
static uint32_t* s_sd_lba;                   // first sector of each 4 KiB unit of the swap file
static uint32_t  s_sd_pages;                 // pages the attached swap file holds
static inline int on_sd(uint32_t page) { return page >= s_ncode + s_nsdram; }
extern int cart_card_rd_dram(void* dram, uint32_t lba, uint32_t count);      // libdragon libcart
extern int cart_card_wr_dram(const void* dram, uint32_t lba, uint32_t count);

// Read/write one page of the SD swap file, merging contiguous units.
static void sd_page_io(uint32_t page, uint8_t* ram, int write) {
    const uint32_t idx = page - s_ncode - s_nsdram;
    assertf(s_sd_lba && idx < s_sd_pages,
            "out of swap: the heap outgrew the cartridge SDRAM and no SD swap file is attached (page %lu)",
            (unsigned long)idx);
    const uint32_t* lba = s_sd_lba + idx * (PG_SIZE / SD_UNIT);
    const uint32_t units = PG_SIZE / SD_UNIT, spu = SD_UNIT / 512;
    for (uint32_t u = 0; u < units;) {
        uint32_t n = 1;
        while (u + n < units && lba[u + n] == lba[u] + n * spu) ++n;
        int err = write ? cart_card_wr_dram(ram + u * SD_UNIT, lba[u], n * spu)
                        : cart_card_rd_dram(ram + u * SD_UNIT, lba[u], n * spu);
        assertf(err == 0, "SD swap %s failed (sector %lu)", write ? "write" : "read", (unsigned long)lba[u]);
        u += n;
    }
}

// ---------------------------------------------------------------------------
// TLB helpers
// ---------------------------------------------------------------------------
static inline void tlb_write_pagemask(uint32_t m) { asm volatile("mtc0 %0,$5; nop; nop" :: "r"(m)); }
// libdragon runs the CPU with 64-bit kernel addressing (SR.KX=1): EntryHi is a
// 64-bit register and kseg2 is the sign-extended 0xFFFFFFFFCxxxxxxx region.
static inline void tlb_write_hi(uint32_t v)       { asm volatile("dmtc0 %0,$10; nop; nop" :: "r"((int64_t)(int32_t)v)); }
static inline void tlb_write_lo0(uint32_t v)      { asm volatile("mtc0 %0,$2; nop; nop" :: "r"(v)); }
static inline void tlb_write_lo1(uint32_t v)      { asm volatile("mtc0 %0,$3; nop; nop" :: "r"(v)); }
static inline void tlb_write_index(uint32_t v)    { asm volatile("mtc0 %0,$0; nop; nop" :: "r"(v)); }
static inline void tlb_write_wired(uint32_t v)    { asm volatile("mtc0 %0,$6; nop; nop" :: "r"(v)); }
static inline uint32_t tlb_read_index(void)       { uint32_t v; asm volatile("mfc0 %0,$0; nop" : "=r"(v)); return v; }
static inline void tlb_probe(void)                { asm volatile("tlbp; nop; nop; nop" ::: "memory"); }
static inline void tlb_wi(void)                   { asm volatile("tlbwi; nop; nop; nop" ::: "memory"); }
static inline void tlb_wr(void)                   { asm volatile("tlbwr; nop; nop; nop" ::: "memory"); }

#define PAGEMASK_16K 0x00006000u

static uint8_t s_touched[MAX_PAGES];   // pages referenced since the last working-set report
static int s_ws_on;

static inline uint32_t entry_lo(uint32_t page) {
    if (page >= s_ncode + s_nheap || s_pte[page] == NO_FRAME) return 1u;   // invalid, global
    uint32_t phys = PhysicalAddr(frame_addr(s_pte[page]));
    // PFN | C=3 (cacheable, non-coherent) | D (writable: dirty heap pages only) | V | G
    uint32_t d = (is_heap(page) && (s_flags[page] & F_DIRTY)) ? 4u : 0u;
    return ((phys >> 12) << 6) | (3u << 3) | d | 2u | 1u;
}

// Install (or refresh) the TLB entry for the pair containing `page`.
// If `insert` is false, only an existing entry is updated. Pairs never straddle
// regions: both regions start on a 32 KiB boundary and the code region has an
// even page count.
static void tlb_set_pair(uint32_t page, int insert) {
    uint32_t even = is_heap(page) ? s_ncode + ((page - s_ncode) & ~1u) : (page & ~1u);
    uint32_t hi = page_va(even);                                     // ASID 0
    uint32_t sr = C0_STATUS();
    C0_WRITE_STATUS(sr & ~1u);                                       // IE off while using TLB regs
    tlb_write_pagemask(PAGEMASK_16K);
    tlb_write_hi(hi);
    tlb_probe();
    uint32_t idx = tlb_read_index();
    if ((idx & 0x80000000u) && !insert) { C0_WRITE_STATUS(sr); return; }
    // While measuring the working set, a page is only mapped once it has
    // itself been referenced (its pair partner would otherwise go uncounted).
    tlb_write_lo0(s_ws_on && !s_touched[even] ? 1u : entry_lo(even));
    tlb_write_lo1(s_ws_on && (even + 1 >= MAX_PAGES || !s_touched[even + 1]) ? 1u : entry_lo(even + 1));
    tlb_write_hi(hi);
    if (idx & 0x80000000u) tlb_wr(); else tlb_wi();
    C0_WRITE_STATUS(sr);
}

static void tlb_reset(void) {
    tlb_write_wired(0);
    tlb_write_pagemask(PAGEMASK_16K);
    for (uint32_t i = 0; i < 32; ++i) {
        // Unique, never-matching kseg0 addresses (kseg0 is not TLB-mapped).
        tlb_write_hi(0x80000000u + i * 0x8000u);
        tlb_write_lo0(0);
        tlb_write_lo1(0);
        tlb_write_index(i);
        tlb_wi();
    }
}

// ---------------------------------------------------------------------------
// SummerCart64: unlock and enable writes to the cartridge SDRAM.
// ---------------------------------------------------------------------------
static void pi_wait(void) { while (*(volatile uint32_t*)0xA4600010 & 3) {} }
static void sc64_write(uint32_t reg, uint32_t v) { pi_wait(); io_write(reg, v); pi_wait(); }
static uint32_t sc64_read(uint32_t reg) { pi_wait(); return io_read(reg); }

static int sc64_enable_sdram_writes(void) {
    sc64_write(SC64_REG_KEY, 0);
    sc64_write(SC64_REG_KEY, 0x5F554E4Cu);
    sc64_write(SC64_REG_KEY, 0x4F434B5Fu);
    if (sc64_read(SC64_REG_IDENTIFIER) != SC64_V2_IDENTIFIER) return 0;
    sc64_write(SC64_REG_DATA_0, SC64_CFG_ROM_WRITE_ENABLE);
    sc64_write(SC64_REG_DATA_1, 1);
    sc64_write(SC64_REG_SR_CMD, SC64_CMD_CONFIG_SET);
    uint32_t sr;
    do { sr = sc64_read(SC64_REG_SR_CMD); } while (sr & (1u << 31));
    return !(sr & (1u << 30));
}

// ---------------------------------------------------------------------------
// Paging
// ---------------------------------------------------------------------------
static uint32_t pick_frame(void) {
    for (;;) {
        frame_t* f = &s_frames[s_hand];
        uint32_t i = s_hand;
        s_hand = (s_hand + 1) % s_nframes;
        if (f->page < 0) return i;
        if (f->ref) { f->ref = 0; continue; }
        return i;
    }
}

// ---------------------------------------------------------------------------
// Compressed swap. Heap pages written back to the cartridge SDRAM are stored
// LZ4-compressed in slots of whole 1 KiB units (all-zero pages take none), so
// the virtual heap can be well over twice the SDRAM it uses. Slots are kept
// in per-size free lists and carved from the top of the swap area.
// ---------------------------------------------------------------------------
#define LZ4_STATIC_LINKING_ONLY
#define LZ4_MEMORY_USAGE 12   /* 4 KiB hash table: the VR4300 data cache is 8 KiB (set for lz4.c too) */
#include "lz4/lz4.h"
#define CS_UNIT        1024u
#define CS_CLASSES     (PG_SIZE / CS_UNIT)       // a page takes 1..16 units
#define CS_RAW         0xFFFFu                   // clen: stored uncompressed
#define CS_MAX_UNITS   65536u
static LZ4_stream_t s_lz4_state;
static uint8_t s_cbuf[LZ4_COMPRESSBOUND(PG_SIZE) + 16] __attribute__((aligned(16)));
static uint8_t s_dbuf[PG_SIZE] __attribute__((aligned(16)));        // compaction bounce buffer
static uint16_t s_slot[MAX_PAGES];             // first unit of the page's slot (0 = none)
static uint8_t  s_sunits[MAX_PAGES];           // units the slot spans
static uint16_t s_clen[MAX_PAGES];             // compressed bytes (CS_RAW: uncompressed)
static uint32_t s_csum[MAX_PAGES];             // checksum of the stored bytes (integrity check)
// A diagnostic only (-DN64_SWAP_VERIFY=ON): summing every page written and
// read back costs a noticeable part of each swap fault.
static inline uint32_t cs_checksum(const uint8_t* p, uint32_t n) {
#ifdef N64_SWAP_VERIFY
    uint32_t a = 1, b = 0;                     // Adler-style, cheap next to LZ4
    for (uint32_t i = 0; i < n; ++i) { a += p[i]; b += a; if ((i & 2047) == 2047) { a %= 65521u; b %= 65521u; } }
    return ((b % 65521u) << 16) | (a % 65521u);
#else
    (void)p; (void)n;
    return 0;
#endif
}
// PI DMA transfers are kept to whole 8-byte multiples (the slot always has room).
static inline uint32_t cs_dma_len(uint32_t n) { return (n + 7u) & ~7u; }
static uint32_t s_cs_map[CS_MAX_UNITS / 32];   // allocation bitmap, 1 = used
static uint32_t s_cs_units, s_cs_used, s_cs_rover = 1;
static uint64_t s_cz_in, s_cz_out, s_cz_ticks;
static uint32_t s_cz_zero;

static inline int  cs_bit(uint32_t u) { return (s_cs_map[u >> 5] >> (u & 31)) & 1; }
static inline void cs_set(uint32_t u, uint32_t n, int v) {
    for (uint32_t i = u; i < u + n; ++i) {
        if (v) s_cs_map[i >> 5] |= 1u << (i & 31); else s_cs_map[i >> 5] &= ~(1u << (i & 31));
    }
    if (v) s_cs_used += n; else s_cs_used -= n;
}
static inline uint32_t cs_units_for(uint32_t page) {
    return s_clen[page] == CS_RAW ? CS_CLASSES : (s_clen[page] + CS_UNIT - 1) / CS_UNIT;
}
static void cs_release(uint32_t page) {
    if (!s_slot[page]) return;
    cs_set(s_slot[page], s_sunits[page], 0);
    s_slot[page] = 0;
    s_sunits[page] = 0;
}
static void cs_compact(void);
static uint32_t s_cs_compactions;

// Next-fit search for a run of free units (unit 0 is never used).
static int cs_find(uint32_t units, uint16_t* out) {
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t u = pass ? 1 : s_cs_rover, run = 0, start = u;
        const uint32_t end = pass ? s_cs_rover + units : s_cs_units;
        for (; u < end && u < s_cs_units; ++u) {
            if ((u & 31) == 0 && run == 0 && s_cs_map[u >> 5] == 0xFFFFFFFFu) {
                u += 31;                           // whole word in use: skip it
                start = u + 1;
                continue;
            }
            if (cs_bit(u)) { run = 0; start = u + 1; continue; }
            if (++run == units) {
                cs_set(start, units, 1);
                s_cs_rover = start + units;
                *out = (uint16_t)start;
                return 1;
            }
        }
    }
    return 0;
}

// When the free space is enough but too fragmented, compact and retry.
static uint16_t cs_alloc(uint32_t units) {
    uint16_t u;
    if (cs_find(units, &u)) return u;
    if (s_cs_used + units + 1 <= s_cs_units) {
        cs_compact();
        s_cs_rover = 1;
        if (cs_find(units, &u)) return u;
    }
    assertf(0, "out of swap: the heap does not fit in the cartridge SDRAM even compressed "
               "(%lu of %lu KiB in use)", (unsigned long)s_cs_used, (unsigned long)s_cs_units);
    return 0;
}
static inline uint32_t cs_addr(uint16_t unit) { return s_swap_base + (uint32_t)unit * CS_UNIT; }

// Slide every stored page down to close the gaps (SDRAM -> RAM -> SDRAM).
static void cs_compact(void) {
    static uint16_t order[MAX_PAGES];
    uint32_t n = 0;
    for (uint32_t p = s_ncode; p < s_ncode + s_nheap; ++p)
        if (s_slot[p]) order[n++] = (uint16_t)p;
    // sort by slot position (insertion sort on a nearly sorted list is fine; n is a few thousand)
    for (uint32_t i = 1; i < n; ++i) {
        uint16_t v = order[i];
        uint32_t j = i;
        while (j > 0 && s_slot[order[j - 1]] > s_slot[v]) { order[j] = order[j - 1]; --j; }
        order[j] = v;
    }
    uint32_t next = 1;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t p = order[i], len = s_sunits[p];
        if (s_slot[p] != next) {
            const uint32_t bytes = len * CS_UNIT;
            data_cache_hit_writeback_invalidate(s_dbuf, bytes);
            dma_read(s_dbuf, cs_addr(s_slot[p]), bytes);
            dma_write(s_dbuf, cs_addr((uint16_t)next), bytes);
            s_slot[p] = (uint16_t)next;
        }
        next += len;
    }
    memset(s_cs_map, 0, sizeof s_cs_map);
    s_cs_used = 0;
    cs_set(0, next, 1);                              // unit 0 (reserved) and the packed slots
    s_cs_used -= 1;
    ++s_cs_compactions;
    debugf("[pager] compressed swap compacted: %lu KiB in %lu pages\n",
           (unsigned long)((next - 1) * CS_UNIT >> 10), (unsigned long)n);
}


// Write a heap page (frame contents) to compressed swap.
static void cs_store(uint32_t page, const uint8_t* src) {
    const uint64_t t0 = get_ticks();
    const uint64_t* w = (const uint64_t*)src;
    uint32_t i = 0;
    while (i < PG_SIZE / 8 && w[i] == 0) ++i;
    s_cz_in += PG_SIZE;
    if (i == PG_SIZE / 8) { cs_release(page); s_clen[page] = 0; ++s_cz_zero; return; }   // zero page
    int n = LZ4_compress_fast_extState(&s_lz4_state, (const char*)src, (char*)s_cbuf, PG_SIZE,
                                       (int)sizeof s_cbuf - 16, 8);
    const uint8_t* data = s_cbuf;
    if (n <= 0 || n > (int)(PG_SIZE - CS_UNIT)) { n = PG_SIZE; s_clen[page] = CS_RAW; data = src; }
    else s_clen[page] = (uint16_t)n;
    const uint32_t units = cs_units_for(page);
    if (s_slot[page] && units <= s_sunits[page]) {
        // fits in the old slot: keep it, give back the tail
        cs_set(s_slot[page] + units, s_sunits[page] - units, 0);
    } else {
        cs_release(page);
        s_slot[page] = cs_alloc(units);
    }
    s_sunits[page] = (uint8_t)units;
    if (data == s_cbuf) {
        memset(s_cbuf + n, 0, cs_dma_len((uint32_t)n) - (uint32_t)n);
        data_cache_hit_writeback(s_cbuf, (n + 15) & ~15);
    }
    s_csum[page] = cs_checksum(data, (uint32_t)n);
    dma_write(data, cs_addr(s_slot[page]), cs_dma_len((uint32_t)n));
#ifdef N64_SWAP_VERIFY
    {   // read back what was just written (diagnostics)
        static uint8_t vbuf[PG_SIZE + 16] __attribute__((aligned(16)));
        data_cache_hit_writeback_invalidate(vbuf, sizeof vbuf);
        dma_read(vbuf, cs_addr(s_slot[page]), cs_dma_len((uint32_t)n));
        data_cache_hit_invalidate(vbuf, sizeof vbuf);
        const uint32_t c = cs_checksum(vbuf, (uint32_t)n);
        assertf(c == s_csum[page], "swap: write of page %lu did not stick (slot %u, %d bytes at %08lx)",
                (unsigned long)page, s_slot[page], n, (unsigned long)cs_addr(s_slot[page]));
        if (data == s_cbuf) {
            const int got = LZ4_decompress_safe((const char*)s_cbuf, (char*)vbuf, n, (int)PG_SIZE);
            assertf(got == (int)PG_SIZE && memcmp(vbuf, src, PG_SIZE) == 0,
                    "swap: page %lu does not decompress to what was stored (%d)", (unsigned long)page, got);
        }
    }
#endif
    s_cz_out += (uint64_t)units * CS_UNIT;
    s_cz_ticks += get_ticks() - t0;
}

// Read a heap page back from compressed swap into a frame.
static void cs_load(uint32_t page, uint8_t* dst) {
    if (!s_slot[page]) { memset(dst, 0, PG_SIZE); return; }            // zero page
    if (s_clen[page] == CS_RAW) {
        data_cache_hit_writeback_invalidate(dst, PG_SIZE);
        dma_read(dst, cs_addr(s_slot[page]), PG_SIZE);
        data_cache_hit_invalidate(dst, PG_SIZE);
        const uint32_t c = cs_checksum(dst, PG_SIZE);
        assertf(c == s_csum[page], "swap: raw page %lu changed in SDRAM (slot %u, %u units): %08lx != %08lx",
                (unsigned long)page, s_slot[page], s_sunits[page], (unsigned long)c, (unsigned long)s_csum[page]);
        return;
    }
    const uint32_t n = s_clen[page];
    data_cache_hit_writeback_invalidate(s_cbuf, (n + 15) & ~15u);
    dma_read(s_cbuf, cs_addr(s_slot[page]), cs_dma_len(n));
    data_cache_hit_invalidate(s_cbuf, (n + 15) & ~15u);
    {
        const uint32_t c = cs_checksum(s_cbuf, n);
        if (c != s_csum[page]) {
            // read it again: a transfer problem, or the stored bytes changed?
            data_cache_hit_writeback_invalidate(s_cbuf, (n + 15) & ~15u);
            dma_read(s_cbuf, cs_addr(s_slot[page]), cs_dma_len(n));
            data_cache_hit_invalidate(s_cbuf, (n + 15) & ~15u);
            const uint32_t c2 = cs_checksum(s_cbuf, n);
            assertf(0, "swap: page %lu changed in SDRAM (slot %u, %u units, %lu bytes at %08lx): "
                       "%08lx then %08lx, stored %08lx",
                    (unsigned long)page, s_slot[page], s_sunits[page], (unsigned long)n,
                    (unsigned long)cs_addr(s_slot[page]), (unsigned long)c, (unsigned long)c2,
                    (unsigned long)s_csum[page]);
        }
    }
    // The reference decoder (bounds-checked, decodes straight into the frame).
    // libdragon's assembly fast decoder was used before and mis-decoded some
    // nearly incompressible pages.
    const int got = LZ4_decompress_safe((const char*)s_cbuf, (char*)dst, (int)n, (int)PG_SIZE);
    assertf(got == (int)PG_SIZE, "swap: corrupt compressed page %lu (%d bytes)", (unsigned long)page, got);
}

static void evict(uint32_t fi) {
    frame_t* f = &s_frames[fi];
    if (f->page < 0) return;
    uint32_t old = (uint32_t)f->page;
    s_pte[old] = NO_FRAME;
    tlb_set_pair(old, 0);                        // drop the mapping if cached
    if (is_heap(old) && (s_flags[old] & F_DIRTY)) {
        uint8_t* src = frame_addr(fi);
        data_cache_hit_writeback(src, PG_SIZE);   // CPU writes -> RAM, then RAM -> SDRAM / SD
        if (on_sd(old)) { sd_page_io(old, src, 1); ++s_stats.sd_writes; }
        else cs_store(old, src);
        s_flags[old] = (uint8_t)((s_flags[old] & ~F_DIRTY) | F_SWAPPED);
        ++s_stats.writebacks;
    }
    f->page = -1;
    ++s_stats.evictions;
    --s_stats.resident;
}

static void load_page(uint32_t page) {
    uint32_t fi = pick_frame();
    evict(fi);
    frame_t* f = &s_frames[fi];
    uint8_t* dst = frame_addr(fi);
    if (!is_heap(page)) {
        data_cache_hit_writeback_invalidate(dst, PG_SIZE);
        dma_read(dst, s_rom + page * PG_SIZE, PG_SIZE);
        data_cache_hit_invalidate(dst, PG_SIZE);
        inst_cache_hit_invalidate(dst, PG_SIZE);
    } else if (s_flags[page] & F_SWAPPED) {
        if (on_sd(page)) {
            data_cache_hit_writeback_invalidate(dst, PG_SIZE);
            sd_page_io(page, dst, 0);
            data_cache_hit_invalidate(dst, PG_SIZE);
            ++s_stats.sd_reads;
        } else {
            cs_load(page, dst);
        }
        ++s_stats.swapins;
    } else {
        memset(dst, 0, PG_SIZE);                 // fresh heap page
    }
    f->page = (int32_t)page;
    f->ref = 1;
    s_pte[page] = (uint16_t)fi;
    ++s_stats.faults;
    ++s_stats.resident;
}

// ---------------------------------------------------------------------------
// Thread-local storage. GCC accesses TLS with rdhwr $29 (MIPS32r2), which the
// VR4300 lacks; like the Linux kernel, emulate it in the Reserved Instruction
// handler. One thread: a single TLS block, thread pointer = block + 0x7000
// (the MIPS TLS ABI's TP offset).
// ---------------------------------------------------------------------------
extern char __tdata_start[], __tdata_end[], __tbss_start[], __tbss_end[];
static uint32_t s_thread_pointer;

static void tls_init(void) {
    uint32_t tdata = (uint32_t)(__tdata_end - __tdata_start);
    uint32_t total = (uint32_t)(__tbss_end - __tdata_start);
    if (__tbss_end < __tdata_end) total = tdata;
    uint8_t* block = memalign(16, total ? total : 16);
    assertf(block, "cannot allocate the TLS block");
    memcpy(block, __tdata_start, tdata);
    memset(block + tdata, 0, total - tdata);
    s_thread_pointer = (uint32_t)block + 0x7000u;
}

static int emulate_rdhwr(exception_t* ex) {
    if (ex->regs->cr & (1u << 31)) return 0;           // in a branch delay slot: not expected
    uint32_t insn = *(volatile uint32_t*)ex->regs->epc;
    if ((insn & 0xFFE0FFFFu) != 0x7C00E83Bu) return 0;  // rdhwr rt, $29
    uint32_t rt = (insn >> 16) & 31;
    if (rt) ex->regs->gpr[rt] = (uint64_t)(int64_t)(int32_t)s_thread_pointer;
    ex->regs->epc += 4;
    return 1;
}

// A kernel address held zero-extended in a 64-bit register (0x00000000_8xxxxxxx
// instead of 0xFFFFFFFF_8xxxxxxx) is an xuseg address under SR.KX=1 and
// faults. GCC-generated o64 code never does this, but a few paths in the
// runtime libraries can (see tools/patch-n64-libgcc.sh). Repair the base
// register of the faulting load/store and retry; log where it happened.
static int fix_zero_extended_base(exception_t* ex) {
    uint64_t bad;
    asm volatile("dmfc0 %0,$8" : "=r"(bad));
    if ((bad >> 32) != 0 || (uint32_t)bad < 0x80000000u) return 0;
    uint32_t pc = ex->regs->epc + ((ex->regs->cr & (1u << 31)) ? 4 : 0);
    if (pc < 0x80000000u || pc >= 0xC0000000u + s_ncode * PG_SIZE) return 0;
    uint32_t insn = *(volatile uint32_t*)pc;
    uint32_t op = insn >> 26;
    if (!(op >= 0x20 || op == 0x1A || op == 0x1B)) return 0;      // loads/stores
    uint32_t base = (insn >> 21) & 31;
    uint64_t v = ex->regs->gpr[base];
    if ((v >> 32) != 0 || !(v & 0x80000000u)) return 0;
    ex->regs->gpr[base] = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
    static int logged;
    if (logged < 16) {
        ++logged;
        debugf("[pager] zero-extended pointer in $%lu at PC %08lx (ra %08lx): repaired\n",
               (unsigned long)base, (unsigned long)pc, (unsigned long)(uint32_t)ex->regs->gpr[31]);
    }
    return 1;
}

// The VR4300 converts a 64-bit integer to floating point (cvt.d.l, cvt.s.l)
// in hardware only when it fits in 53 bits; otherwise it raises an
// "unimplemented operation" exception and expects software to do it. Desktop
// code converts large 64-bit values freely (e.g. nanosecond time stamps), so
// do the conversion here: exact high half times 2^32 plus the low half,
// rounded once (the 32-bit conversions never trap).
static int emulate_cvt_from_long(exception_t* ex) {
    if (ex->regs->cr & (1u << 31)) return 0;                 // in a branch delay slot: not expected
    if (!(ex->regs->fc31 & (1u << 17))) return 0;            // cause: unimplemented operation
    uint32_t insn = *(volatile uint32_t*)ex->regs->epc;
    if ((insn >> 26) != 0x11 || ((insn >> 21) & 31) != 0x15) return 0;   // COP1, fmt = L
    uint32_t funct = insn & 63;
    if (funct != 0x20 && funct != 0x21) return 0;            // cvt.s.l / cvt.d.l
    uint32_t fs = (insn >> 11) & 31, fd = (insn >> 6) & 31;
    int64_t v = (int64_t)ex->regs->fpr[fs];
    int32_t hi = (int32_t)(v >> 32);
    uint32_t lo = (uint32_t)v;
    double d = (double)hi * 4294967296.0 + ((double)(int32_t)(lo ^ 0x80000000u) + 2147483648.0);
    if (funct == 0x21) {
        uint64_t bits;
        memcpy(&bits, &d, sizeof bits);
        ex->regs->fpr[fd] = bits;
    } else {
        float f = (float)d;
        uint32_t bits;
        memcpy(&bits, &f, sizeof bits);
        ex->regs->fpr[fd] = (ex->regs->fpr[fd] & 0xFFFFFFFF00000000ull) | bits;
    }
    ex->regs->fc31 &= ~(0x3Fu << 12);                        // clear the cause bits
    ex->regs->epc += 4;
    return 1;
}

static uint64_t s_pager_ticks;   // time spent in pager_exception (faults, swap)

// Fault attribution (with the watchdog's profile): which instruction loaded
// which kind of page, and what that cost. Keyed by (PC bucket | kind).
enum { FK_CODE, FK_SWAPIN, FK_FRESH };
#define FAULT_SLOTS 2048u
static struct { uint32_t key, ra, n, ticks; } s_fault[FAULT_SLOTS];
static uint32_t s_fault_kind_n[4];
static uint64_t s_fault_kind_ticks[4];
static int s_fault_on;

// The baked WML image lives in the paged read-only data: counted on its own.
extern const char n64_frozen_image_start[] __attribute__((weak));
extern const char n64_frozen_image_end[] __attribute__((weak));
static void fault_note(uint32_t pc, uint32_t ra, int kind, uint32_t ticks) {
    ++s_fault_kind_n[kind];
    s_fault_kind_ticks[kind] += ticks;
    const uint32_t key = (pc & ~15u) | (uint32_t)kind | 4u;
    uint32_t h = (key >> 2) * 2654435761u >> 21;          // 11 bits
    for (uint32_t i = 0; i < 16; ++i, h = (h + 1) & (FAULT_SLOTS - 1)) {
        if (s_fault[h].key == key || !s_fault[h].key) {
            s_fault[h].key = key; s_fault[h].ra = ra; ++s_fault[h].n; s_fault[h].ticks += ticks;
            return;
        }
    }
}

static void fault_dump(void) {
    static const char* const names[4] = { "code", "swapin", "fresh", "image" };
    for (int k = 0; k < 4; ++k) {
        debugf("[faults] total %s: %lu faults, %lu ms\n", names[k], (unsigned long)s_fault_kind_n[k],
               (unsigned long)TICKS_TO_MS(s_fault_kind_ticks[k]));
        s_fault_kind_n[k] = 0;
        s_fault_kind_ticks[k] = 0;
    }
    for (int j = 0; j < 40; ++j) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < FAULT_SLOTS; ++i)
            if (s_fault[i].ticks > best) { best = s_fault[i].ticks; bi = i; }
        if (!best) break;
        debugf("[faults]   %s pc %08lx ra %08lx n %lu ms %lu\n", names[s_fault[bi].key & 3],
               (unsigned long)(s_fault[bi].key & ~15u), (unsigned long)s_fault[bi].ra,
               (unsigned long)s_fault[bi].n, (unsigned long)TICKS_TO_MS(best));
        s_fault[bi].ticks = 0;
    }
    memset(s_fault, 0, sizeof s_fault);
}

static void pager_exception_body(exception_t* ex);
static void pager_exception(exception_t* ex) {
    const uint64_t t0 = get_ticks();
    pager_exception_body(ex);
    s_pager_ticks += get_ticks() - t0;
}

static void pager_exception_body(exception_t* ex) {
    uint32_t code = C0_GET_CAUSE_EXC_CODE(ex->regs->cr);
    if (code == EXCEPTION_CODE_RESERVED_INSTRUCTION && emulate_rdhwr(ex)) return;
    if (code == EXCEPTION_CODE_FLOATING_POINT && emulate_cvt_from_long(ex)) return;
    if (code == EXCEPTION_CODE_TLB_LOAD_I_MISS || code == EXCEPTION_CODE_TLB_STORE_MISS ||
        code == EXCEPTION_CODE_TLB_MODIFICATION) {
        int32_t page = va_page(C0_BADVADDR());
        if (page >= 0) {
            s_touched[page] = 1;
            if (code == EXCEPTION_CODE_TLB_MODIFICATION) {
                // First write to a heap page since it was loaded: mark it dirty
                // and remap it writable. (Writes to code/rodata are bugs.)
                if (!is_heap((uint32_t)page) || s_pte[page] == NO_FRAME) goto unhandled;
                s_flags[page] |= F_DIRTY;
            } else if (s_pte[page] == NO_FRAME) {
                const int kind = !is_heap((uint32_t)page) ? FK_CODE
                               : s_slot[page] || on_sd((uint32_t)page) ? FK_SWAPIN : FK_FRESH;
                const uint64_t t0 = get_ticks();
                const uint32_t va = C0_BADVADDR();
                load_page((uint32_t)page);
                if (s_fault_on)
                    fault_note(ex->regs->epc, (uint32_t)ex->regs->gpr[31],
                               va >= (uint32_t)n64_frozen_image_start && va < (uint32_t)n64_frozen_image_end ? 3 : kind, (uint32_t)(get_ticks() - t0));
            } else {
                s_frames[s_pte[page]].ref = 1;
                ++s_stats.refills;
            }
            tlb_set_pair((uint32_t)page, 1);
            return;                              // retry the faulting instruction
        }
        if (code != EXCEPTION_CODE_TLB_MODIFICATION && fix_zero_extended_base(ex)) return;
    }
unhandled:
    // Logged first: the crash screen needs memory for its frame buffers and
    // fails there itself when there is none, which would lose the fault.
    debugf("[crash] exception %lu at pc %08lx ra %08lx address %08lx\n",
           (unsigned long)code, (unsigned long)ex->regs->epc, (unsigned long)ex->regs->gpr[31],
           (unsigned long)C0_BADVADDR());
    if (s_prev_handler) s_prev_handler(ex);
}

static void pager_init(void) {
    if (s_ready) return;
    s_ready = 1;

    s_ncode = (uint32_t)(__paged_end - __paged_start) / PG_SIZE;
    s_ncode = (s_ncode + 1) & ~1u;                // keep TLB pairs within the region
    if (s_ncode) {
        s_rom = rompak_search_ext(".pgc");
        assertf(s_rom != 0, "pager: paged image (.pgc) missing from the ROM");
    }

    // The swappable heap needs a SummerCart64 with SDRAM writes enabled.
    uint32_t rom_end = rompak_search_ext(".end");
    s_swap_base = rom_end ? ((rom_end + 64 + 0xFFFFu) & ~0xFFFFu) : 0;
    if (s_swap_base && s_swap_base < SWAP_CART_END && sc64_enable_sdram_writes()) {
        // Compressed swap: the SDRAM area holds the heap at ~2.7:1 (measured on
        // Wesnoth's heap); offer 2.5x its size as virtual heap.
        uint32_t swap_end = SWAP_CART_END;
#ifdef N64_SWAP_AREA_LIMIT_MB   /* testing: a smaller swap area, as with a bigger ROM image */
        if (swap_end - s_swap_base > N64_SWAP_AREA_LIMIT_MB * 1048576u) swap_end = s_swap_base + N64_SWAP_AREA_LIMIT_MB * 1048576u;
#endif
        s_cs_units = (swap_end - s_swap_base) / CS_UNIT;
        if (s_cs_units > CS_MAX_UNITS) s_cs_units = CS_MAX_UNITS;
        s_nsdram = ((uint32_t)((uint64_t)(swap_end - s_swap_base) * 5 / 2 / PG_SIZE)) & ~1u;
        if (s_ncode + s_nsdram > MAX_PAGES) s_nsdram = (MAX_PAGES - s_ncode) & ~1u;
#ifdef N64_SDRAM_SWAP_LIMIT_MB   /* testing: force most of the heap onto the SD swap file */
        if (s_nsdram > N64_SDRAM_SWAP_LIMIT_MB * 64u) s_nsdram = N64_SDRAM_SWAP_LIMIT_MB * 64u;
#endif
        // Virtual heap = SDRAM part + SD part (usable once the swap file is attached).
#ifdef N64_SD_SWAP
        s_nheap = s_nsdram + SD_SWAP_MAX_PAGES;
#else
        s_nheap = s_nsdram;                      // SD swap is opt-in (-DN64_SD_SWAP)
#endif
        if (s_ncode + s_nheap > MAX_PAGES) s_nheap = MAX_PAGES - s_ncode;
        s_nheap &= ~1u;
    }
    tls_init();
    if (s_ncode + s_nheap == 0) { s_prev_handler = register_exception_handler(pager_exception); return; }
    assertf(s_ncode <= MAX_PAGES, "paged image too large: %lu pages", (unsigned long)s_ncode);

    s_nframes = n64_pager_frames_requested;
    s_pool = memalign(PG_SIZE, s_nframes * PG_SIZE);
    assertf(s_pool, "pager: cannot allocate %lu frames", (unsigned long)s_nframes);
    s_pool = (uint8_t*)CachedAddr(s_pool);
    s_base_frames = s_nframes;
    s_frames = malloc((s_nframes + EXTRA_FRAMES) * sizeof(frame_t));
    for (uint32_t i = 0; i < s_nframes + EXTRA_FRAMES; ++i) { s_frames[i].page = -1; s_frames[i].ref = 0; }
    for (uint32_t i = 0; i < MAX_PAGES; ++i) { s_pte[i] = NO_FRAME; s_flags[i] = 0; }

    s_stats.pages = s_ncode;
    s_stats.heap_pages = s_nheap;
    s_stats.frames = s_nframes;

    tlb_reset();
    s_prev_handler = register_exception_handler(pager_exception);
}

uint32_t n64_pager_heap_size(void) { pager_init(); return s_nheap * PG_SIZE; }

// Lend the pager up to EXTRA_FRAMES more frames from the physical heap
// (returns the bytes taken, 0 if already lent or unavailable), and take them
// back (evicting what they hold). The renderer lends its idle texture memory
// while the game is loading.
uint32_t n64_pager_lend_frames(uint32_t max_bytes) {
    if (!s_ready || s_nchunks || !s_base_frames) return 0;
    uint32_t n = 0;
    while (n < MAX_CHUNKS && (n + 1) * CHUNK_FRAMES * PG_SIZE <= max_bytes) {
        uint8_t* p = memalign(PG_SIZE, CHUNK_FRAMES * PG_SIZE);
        if (!p) break;
        data_cache_hit_writeback_invalidate(p, CHUNK_FRAMES * PG_SIZE);
        s_chunk[n++] = (uint8_t*)CachedAddr(p);
    }
    if (!n) return 0;
    uint32_t sr = C0_STATUS();
    C0_WRITE_STATUS(sr & ~1u);
    s_nchunks = n;
    s_nframes = s_base_frames + n * CHUNK_FRAMES;
    C0_WRITE_STATUS(sr);
    return n * CHUNK_FRAMES * PG_SIZE;
}
void n64_pager_reclaim_frames(void) {
    if (!s_nchunks) return;
    uint32_t sr = C0_STATUS();
    C0_WRITE_STATUS(sr & ~1u);
    for (uint32_t fi = s_base_frames; fi < s_nframes; ++fi) evict(fi);
    s_nframes = s_base_frames;
    if (s_hand >= s_nframes) s_hand = 0;
    const uint32_t n = s_nchunks;
    s_nchunks = 0;
    C0_WRITE_STATUS(sr);
    for (uint32_t i = 0; i < n; ++i) { free(s_chunk[i]); s_chunk[i] = NULL; }
}

// The heap pages wholly inside [va, va + len) hold no live data any more:
// drop them (no write-back, swap slot released); the next touch maps a fresh
// zero page. Keeps freed memory from occupying compressed swap.
void n64_pager_discard(uint32_t va, uint32_t len) {
    va &= 0xFFFFFFFFu;
    uint32_t first = (va + PG_SIZE - 1) & ~(PG_SIZE - 1), last = (va + len) & ~(PG_SIZE - 1);
    if (!s_ready || first >= last) return;
    for (uint32_t a = first; a < last; a += PG_SIZE) {
        int32_t pg = va_page(a);
        if (pg < 0 || !is_heap((uint32_t)pg)) continue;
        const uint32_t page = (uint32_t)pg;
        if (on_sd(page)) continue;                  // SD swap file: nothing to reclaim
        uint32_t sr = C0_STATUS();
        C0_WRITE_STATUS(sr & ~1u);
        if (s_pte[page] != NO_FRAME) {
            s_frames[s_pte[page]].page = -1;
            s_pte[page] = NO_FRAME;
            --s_stats.resident;
        }
        s_flags[page] = 0;
        tlb_set_pair(page, 0);                      // invalidate a cached mapping
        cs_release(page);
        s_clen[page] = 0;
        ++s_stats.discards;
        C0_WRITE_STATUS(sr);
    }
}

int n64_pager_resident(uint32_t va) {
    const int32_t page = va_page(va);
    return page >= 0 && s_pte[page] != NO_FRAME;
}

void n64_pager_get_stats(n64_pager_stats_t* out) { *out = s_stats; }

// libdragon's entry point calls __do_global_ctors, which the link redirects
// (--wrap) to this function. It replaces libdragon's own wrapper so the pager
// is installed before anything paged runs: registering the exception frames
// already reads the (paged) .eh_frame, and every constructor is paged code.
// The rest mirrors libdragon's src/do_ctors.c.
typedef void (*func_ptr)(void);
extern func_ptr __CTOR_LIST__[];
extern func_ptr __CTOR_END__[];
extern char __EH_FRAME_BEGIN__[];
// libgcc's registration entry point. (__register_frame_info itself must not be
// named here: libdragon's archive defines a weak copy in do_ctors.o, and
// referencing it would pull that object -- and its __wrap___do_global_ctors --
// into the link.) __register_frame_info(b, o) == ..._bases(b, o, 0, 0).
extern void __register_frame_info_bases(const void* begin, void* object, void* tbase, void* dbase);
static uint32_t s_eh_frame_object[6];

void __wrap___do_global_ctors(void) {
    pager_init();
    __register_frame_info_bases(__EH_FRAME_BEGIN__, s_eh_frame_object, 0, 0);
    func_ptr* ctor = __CTOR_END__ - 2;          // g++ places a trailing 0
    func_ptr* sentinel = __CTOR_LIST__;
    assertf((uint32_t)sentinel[0] == 0xFFFFFFFFu &&
            (uint32_t)sentinel[(__CTOR_END__ - __CTOR_LIST__) - 1] == 0,
            "Invalid constructor sentinel, ensure you link via g++");
    while (ctor > sentinel) {
        (*ctor)();
        --ctor;
    }
}

// libdragon's entry point calls main() with a direct jump, which cannot reach
// kseg2. The paged program's entry point is n64_paged_main().
extern int n64_paged_main(void);
int main(void) {
    pager_init();
    int (*volatile entry)(void) = n64_paged_main;
    return entry();
}

// ---------------------------------------------------------------------------
// Watchdog: every 15 s (timer interrupt) log the interrupted program counter
// and the pager's counters -- a crude sampling profiler that tells a busy
// loop from paging thrash or an idle wait, without a debugger. Started by
// the --n64-watchdog option (src/n64/n64_main.cpp).
// ---------------------------------------------------------------------------
#include <timer.h>
static n64_pager_stats_t s_wd_last;
extern unsigned n64_vheap_live_kib(void);
extern void n64_vheap_profile_dump(const char* why) __attribute__((weak));
// The report is printed from ordinary code, not from the timer interrupt: a
// print that holds the CPU past 200 ms inside libdragon's RSP wait loop makes
// that loop declare a crash although the RSP had finished (it reads the clock
// after its last look). Only when nothing picked the previous report up -- a
// real hang -- is it printed from the interrupt.
volatile int n64_pager_report_due;
static uint32_t s_wd_epc;

void n64_pager_report(void)
{
    n64_pager_report_due = 0;
    debugf("[watchdog] frames %lu\n", (unsigned long)s_nframes);
    debugf("[watchdog] heap %u KiB  pc %08lx  faults +%lu  refills +%lu  evictions +%lu  writebacks +%lu  swapins +%lu  discards +%lu  sd w+%lu r+%lu\n",
           n64_vheap_live_kib(), (unsigned long)s_wd_epc,
           (unsigned long)(s_stats.faults - s_wd_last.faults),
           (unsigned long)(s_stats.refills - s_wd_last.refills),
           (unsigned long)(s_stats.evictions - s_wd_last.evictions),
           (unsigned long)(s_stats.writebacks - s_wd_last.writebacks),
           (unsigned long)(s_stats.swapins - s_wd_last.swapins),
           (unsigned long)(s_stats.discards - s_wd_last.discards),
           (unsigned long)(s_stats.sd_writes - s_wd_last.sd_writes),
           (unsigned long)(s_stats.sd_reads - s_wd_last.sd_reads));
    s_wd_last = s_stats;
    static unsigned ticks;
    if (n64_vheap_profile_dump && ++ticks % 8 == 0) n64_vheap_profile_dump("periodic");
    if (s_cz_in)
        debugf("[watchdog] compressed swap (virtual heap %lu MiB): %lu KiB of %lu KiB used; written %lu KiB as %lu KiB (%lu%%), %lu us per page\n",
               (unsigned long)((s_nsdram * PG_SIZE) >> 20),
               (unsigned long)((s_cs_used * CS_UNIT) >> 10), (unsigned long)((s_cs_units * CS_UNIT) >> 10),
               (unsigned long)(s_cz_in >> 10), (unsigned long)(s_cz_out >> 10),
               (unsigned long)(s_cz_out * 100 / s_cz_in),
               (unsigned long)(TICKS_TO_US(s_cz_ticks) / (s_cz_in / PG_SIZE - s_cz_zero + 1)));
}

static void watchdog_cb(int ovfl)
{
    (void)ovfl;
    asm volatile("mfc0 %0,$14" : "=r"(s_wd_epc));
    if (n64_pager_report_due) n64_pager_report();
    else n64_pager_report_due = 1;
}

// ---------------------------------------------------------------------------
// CPU profile (with the watchdog): a 1 kHz timer records the interrupted PC in
// 16-byte buckets. Page faults run with interrupts off, so their time is
// counted separately (s_pager_ticks, s_cz_ticks for compression).
// n64_pager_profile_dump() prints the hottest buckets since the last dump;
// symbolize with addr2line (bucket address = PC & ~15).
// ---------------------------------------------------------------------------
#define PROF_SLOTS 8192u
static uint32_t s_prof_pc[PROF_SLOTS];
static uint32_t s_prof_n[PROF_SLOTS];
static uint32_t s_prof_total, s_prof_lost;
static uint64_t s_prof_pager0, s_prof_cz0, s_prof_t0;
static int s_prof_on;

static void prof_cb(int ovfl)
{
    (void)ovfl;
    uint32_t epc;
    asm volatile("mfc0 %0,$14" : "=r"(epc));
    const uint32_t key = epc & ~15u;
    uint32_t h = (key >> 4) * 2654435761u >> 19;          // 13 bits
    for (uint32_t i = 0; i < 16; ++i, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (s_prof_pc[h] == key) { ++s_prof_n[h]; ++s_prof_total; return; }
        if (s_prof_pc[h] == 0) { s_prof_pc[h] = key; s_prof_n[h] = 1; ++s_prof_total; return; }
    }
    ++s_prof_lost;
}

void n64_pager_profile_dump(const char* why)
{
    if (!s_prof_on) return;
    const uint32_t sr = C0_STATUS();
    C0_WRITE_STATUS(sr & ~1u);
    const uint64_t now = get_ticks();
    debugf("[cpuprof] %s: %lu ms elapsed, %lu samples (%lu lost); in page faults %lu ms, of which compressing %lu ms\n",
           why, (unsigned long)TICKS_TO_MS(now - s_prof_t0), (unsigned long)s_prof_total, (unsigned long)s_prof_lost,
           (unsigned long)TICKS_TO_MS(s_pager_ticks - s_prof_pager0), (unsigned long)TICKS_TO_MS(s_cz_ticks - s_prof_cz0));
    for (int k = 0; k < 60; ++k) {                      // top buckets, selection by repeated max
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < PROF_SLOTS; ++i)
            if (s_prof_n[i] > best) { best = s_prof_n[i]; bi = i; }
        if (!best) break;
        debugf("[cpuprof]   %08lx %lu\n", (unsigned long)s_prof_pc[bi], (unsigned long)best);
        s_prof_n[bi] = 0;
    }
    fault_dump();
    memset(s_prof_pc, 0, sizeof s_prof_pc);
    memset(s_prof_n, 0, sizeof s_prof_n);
    s_prof_total = s_prof_lost = 0;
    s_prof_pager0 = s_pager_ticks;
    s_prof_cz0 = s_cz_ticks;
    s_prof_t0 = now;
    C0_WRITE_STATUS(sr);
}

// libdragon's RSP crash screen allocates its own framebuffers before it prints
// anything; late in a game that fails, and all one sees is display_init's
// assertion. Say what happened first (--wrap=__rsp_crash).
void __real___rsp_crash(const char* file, int line, const char* func, const char* msg, ...);
void __wrap___rsp_crash(const char* file, int line, const char* func, const char* msg, ...)
{
    char text[128] = "";
    if (msg) {
        va_list ap;
        va_start(ap, msg);
        vsnprintf(text, sizeof text, msg, ap);
        va_end(ap);
    }
    volatile uint32_t* sp = (volatile uint32_t*)0xA4040000;
    volatile uint32_t* dp = (volatile uint32_t*)0xA4100000;
    debugf("[crash] RSP: %s (%s:%d %s) SP status %08lx pc %03lx  DP status %08lx current %06lx end %06lx\n",
           text, file, line, func, (unsigned long)sp[4], (unsigned long)*(volatile uint32_t*)0xA4080000,
           (unsigned long)dp[3], (unsigned long)dp[2], (unsigned long)dp[1]);
    __real___rsp_crash(file, line, func, "%s", text);
}

void n64_pager_start_watchdog(void)
{
    static int started;
    if (started) return;
    started = 1;
    timer_init();
    new_timer(TIMER_TICKS(15 * 1000000), TF_CONTINUOUS, watchdog_cb);
    s_prof_t0 = get_ticks();
    s_prof_on = 1;
    s_fault_on = 1;
    new_timer(TIMER_TICKS(1000), TF_CONTINUOUS, prof_cb);
    s_ws_on = 1;
}

// ---------------------------------------------------------------------------
// SD swap file. Created on first use (the size of the heap's SD part), then
// mapped once: the sector of every 4 KiB unit is recorded, so the pager does
// raw sector I/O from its exception handler without going through FatFs (and
// the file need not be contiguous).
// ---------------------------------------------------------------------------
#include <fatfs/ff.h>
int n64_pager_attach_sd_swap(const char* path)
{
    static FIL fil;
    if (s_sd_lba || s_nheap <= s_nsdram) return s_sd_lba != NULL;
    const uint32_t pages = s_nheap - s_nsdram;
    const FSIZE_t bytes = (FSIZE_t)pages * PG_SIZE;
    if (f_open(&fil, path, FA_READ | FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) return 0;
    if (f_size(&fil) < bytes) {
        // Extending by seeking allocates the clusters without writing data.
        if (f_lseek(&fil, bytes) != FR_OK || f_tell(&fil) != bytes || f_sync(&fil) != FR_OK) {
            debugf("[pager] cannot allocate a %lu MiB swap file on the SD card\n", (unsigned long)(bytes >> 20));
            f_close(&fil);
            return 0;
        }
    }
    FATFS* fs = fil.obj.fs;
    if ((fs->csize * 512u) % SD_UNIT != 0) {
        debugf("[pager] SD swap needs a cluster size that is a multiple of 4 KiB\n");
        f_close(&fil);
        return 0;
    }
    const uint32_t units = pages * (PG_SIZE / SD_UNIT);
    uint32_t* map = malloc(units * sizeof(uint32_t));
    if (!map) { f_close(&fil); return 0; }
    for (uint32_t u = 0; u < units; ++u) {
        const FSIZE_t off = (FSIZE_t)u * SD_UNIT;
        if (f_lseek(&fil, off) != FR_OK || fil.clust < 2) { free(map); f_close(&fil); return 0; }
        map[u] = (uint32_t)(fs->database + (LBA_t)(fil.clust - 2) * fs->csize + (off / 512) % fs->csize);
    }
    // The file stays open (never written through FatFs) so it cannot be removed.
    s_sd_pages = pages;
    s_sd_lba = map;
    debugf("[pager] SD swap attached: %lu MiB at %s (heap: %lu MiB SDRAM + %lu MiB SD)\n",
           (unsigned long)(bytes >> 20), path, (unsigned long)(s_nsdram * PG_SIZE >> 20),
           (unsigned long)(pages * PG_SIZE >> 20));
    return 1;
}

// ---------------------------------------------------------------------------
// Working set (with the watchdog): how many distinct code and heap pages were
// referenced since the previous call. The TLB is flushed at each call so that
// every page referenced afterwards passes through the exception handler once.
// The renderer calls this at every present: the result is what one frame
// needs resident to run without paging.
// ---------------------------------------------------------------------------
void n64_pager_workset_report(const char* why) {
    if (!s_ws_on) return;
    static uint64_t last_ticks, last_pager;
    static uint32_t last_faults;
    uint32_t code = 0, heap = 0;
    disable_interrupts();
    for (uint32_t i = 0; i < MAX_PAGES; ++i) {
        if (s_touched[i]) { if (is_heap(i)) ++heap; else ++code; s_touched[i] = 0; }
    }
    tlb_reset();
    enable_interrupts();
    const uint64_t now = get_ticks();
    debugf("[workset] %s: code %lu KiB, heap %lu KiB referenced (%lu KiB of frames); %lu faults, %lu ms in the pager of %lu ms\n",
           why, (unsigned long)(code * PG_SIZE >> 10), (unsigned long)(heap * PG_SIZE >> 10),
           (unsigned long)(s_nframes * PG_SIZE >> 10),
           (unsigned long)(s_stats.faults - last_faults),
           (unsigned long)(TICKS_TO_US(s_pager_ticks - last_pager) / 1000),
           (unsigned long)(TICKS_TO_US(now - last_ticks) / 1000));
    last_ticks = now; last_pager = s_pager_ticks; last_faults = s_stats.faults;
}
