/**
 * n64_vheap.cpp -- allocator for the swappable heap (see n64_pager.h).
 *
 * The engine's C++ allocations (global operator new/delete) and Lua come from
 * the virtual heap at VH_BASE, which the pager backs with RAM frames and
 * SummerCart64 SDRAM, so the engine can use far more memory than the
 * console's 8 MiB. libdragon and anything DMA/RSP/RDP-visible keep using the
 * physical malloc heap. Without an SC64 (no virtual heap) everything falls
 * back to malloc.
 *
 * MUST stay resident (listed in cmake/n64_paged.ld; compiled without LTO):
 * resident libstdc++ calls operator new with direct jumps.
 *
 * Layout
 *   small (<= 512 bytes): 64 size classes (8-byte steps); each slab is one
 *     16 KiB page holding objects of one class, free lists threaded through
 *     the free objects. No per-object header -- the class is looked up by
 *     page. This is where config trees live (map nodes, strings).
 *   large (> 512 bytes): boundary-tag blocks inside arenas of whole pages,
 *     segregated free lists by power of two, coalescing with neighbours.
 */

#include "n64_pager.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <malloc.h>
#include <new>

void n64_vheap_progress(uint32_t pages);

namespace {

constexpr uint32_t kPage      = PG_SIZE;
constexpr uint32_t kSmallMax  = 512;
constexpr uint32_t kClasses   = kSmallMax / 8;      // 64
constexpr uint32_t kMaxPages  = 7168;               // 112 MiB of heap at most
constexpr uint8_t  kLarge     = 0xFF;
constexpr uint8_t  kUnused    = 0;

uint32_t s_size = 0;              // heap bytes (0 = no virtual heap)
uint32_t s_top  = 0;              // next unassigned page (index)
bool     s_init = false;
uint8_t  s_page_kind[kMaxPages];  // 0 unused, 1..64 small class+1, 0xFF large

void init() {
    if (s_init) return;
    s_init = true;
    s_size = n64_pager_heap_size();
    if (s_size > kMaxPages * kPage) s_size = kMaxPages * kPage;
}

inline bool in_heap(const void* p) {
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & 0xFFFFFFFFu;
    return s_size && a >= VH_BASE && a < VH_BASE + s_size;
}
inline uint32_t page_of(const void* p) {
    return ((reinterpret_cast<uintptr_t>(p) & 0xFFFFFFFFu) - VH_BASE) / kPage;
}
inline uint8_t* page_addr(uint32_t page) {
    return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(VH_BASE + page * kPage));
}

// Take `n` fresh contiguous pages from the top, or nullptr.
uint8_t* take_pages(uint32_t n, uint8_t kind) {
    if ((s_top + n) * kPage > s_size) return nullptr;
    uint32_t first = s_top;
    s_top += n;
    if ((first * kPage) / (2u << 20) != (s_top * kPage) / (2u << 20)) {
        ::n64_vheap_progress(s_top);
    }
    for (uint32_t i = 0; i < n; ++i) s_page_kind[first + i] = kind;
    return page_addr(first);
}

// ---------------------------------------------------------------- small
// The free lists live per page, so an allocation can be taken from a page that
// is in RAM: one list per size class threads freed objects all over the heap,
// and popping it then faults in whichever page the last free happened to hit.
// The bookkeeping is resident; page numbers and object offsets are stored + 1
// (0 = none). A page's never-used tail is handed out by a bump counter, so a
// new or emptied page is not written until it is allocated from.
constexpr int kProbe = 16;           // pages with room looked at for a resident one

uint16_t s_free_head[kMaxPages];     // freed objects of a page (offset / 8 + 1)
uint16_t s_bump[kMaxPages];          // objects handed out from the tail so far
uint16_t s_used[kMaxPages];          // live objects
uint16_t s_next[kMaxPages];          // next/previous page of the class with room
uint16_t s_prev[kMaxPages];
uint16_t s_partial[kClasses];        // first page of each class with room

void partial_link(uint32_t page, uint32_t cls) {
    s_prev[page] = 0;
    s_next[page] = s_partial[cls];
    if (s_partial[cls]) s_prev[s_partial[cls] - 1] = static_cast<uint16_t>(page + 1);
    s_partial[cls] = static_cast<uint16_t>(page + 1);
}
void partial_unlink(uint32_t page, uint32_t cls) {
    if (s_prev[page]) s_next[s_prev[page] - 1] = s_next[page]; else s_partial[cls] = s_next[page];
    if (s_next[page]) s_prev[s_next[page] - 1] = s_prev[page];
}

void* small_alloc(uint32_t cls) {
    const uint32_t size = (cls + 1) * 8;
    const uint32_t count = kPage / size;
    uint32_t pick = s_partial[cls];
    uint32_t q = pick;
    for (int i = 0; q && i < kProbe; ++i, q = s_next[q - 1]) {
        if (n64_pager_resident(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(page_addr(q - 1))))) {
            pick = q;
            break;
        }
    }
    if (!pick) {
        uint8_t* slab = take_pages(1, static_cast<uint8_t>(cls + 1));
        if (!slab) return nullptr;
        pick = page_of(slab) + 1;
        partial_link(pick - 1, cls);
    }
    const uint32_t page = pick - 1;
    void* p;
    if (s_free_head[page]) {
        p = page_addr(page) + (s_free_head[page] - 1) * 8u;
        s_free_head[page] = *static_cast<uint16_t*>(p);
    } else {
        p = page_addr(page) + s_bump[page]++ * size;
    }
    ++s_used[page];
    if (!s_free_head[page] && s_bump[page] == count) partial_unlink(page, cls);
    return p;
}
void small_free(void* p, uint32_t cls) {
    const uint32_t page = page_of(p);
    const bool was_full = !s_free_head[page] && s_bump[page] == kPage / ((cls + 1) * 8);
    *static_cast<uint16_t*>(p) = s_free_head[page];
    s_free_head[page] = static_cast<uint16_t>((static_cast<uint8_t*>(p) - page_addr(page)) / 8 + 1);
    if (was_full) partial_link(page, cls);
    if (--s_used[page] == 0) {
        // Nothing live: the pager need not keep or swap the page's contents.
        s_free_head[page] = 0;
        s_bump[page] = 0;
        n64_pager_discard(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(page_addr(page))), kPage);
    }
}

// ---------------------------------------------------------------- large
// Block: [u32 prev_size][u32 size | flags] payload ... ; size includes header.
// prev_size is valid only when the previous block is free.
constexpr uint32_t kHdr      = 8;
constexpr uint32_t kInUse    = 1;
constexpr uint32_t kPrevUse  = 2;
constexpr uint32_t kMinBlock = 32;             // header + two free-list links + room
constexpr int      kBins     = 26;

struct Block {
    uint32_t prev_size;
    uint32_t size_flags;
    Block*   next;                             // free blocks only
    Block*   prev;
    uint32_t size() const { return size_flags & ~7u; }
    bool in_use() const { return size_flags & kInUse; }
    bool prev_in_use() const { return size_flags & kPrevUse; }
    Block* after() { return reinterpret_cast<Block*>(reinterpret_cast<uint8_t*>(this) + size()); }
    Block* before() { return reinterpret_cast<Block*>(reinterpret_cast<uint8_t*>(this) - prev_size); }
    void* payload() { return reinterpret_cast<uint8_t*>(this) + kHdr; }
};
inline Block* block_of(void* p) { return reinterpret_cast<Block*>(static_cast<uint8_t*>(p) - kHdr); }

Block* s_bins[kBins];

inline int bin_of(uint32_t size) {
    int b = 31 - __builtin_clz(size);           // floor(log2)
    return b < kBins ? b : kBins - 1;
}
void bin_insert(Block* b) {
    int i = bin_of(b->size());
    b->prev = nullptr;
    b->next = s_bins[i];
    if (s_bins[i]) s_bins[i]->prev = b;
    s_bins[i] = b;
}
void bin_remove(Block* b) {
    int i = bin_of(b->size());
    if (b->prev) b->prev->next = b->next; else s_bins[i] = b->next;
    if (b->next) b->next->prev = b->prev;
}
// Mark `b` free with size `size`, maintaining the next block's prev info.
void set_free(Block* b, uint32_t size, uint32_t prev_flag) {
    b->size_flags = size | prev_flag;
    Block* n = b->after();
    n->prev_size = size;
    n->size_flags &= ~kPrevUse;
}

void* large_alloc(uint32_t want) {
    uint32_t need = (want + kHdr + 7) & ~7u;
    if (need < kMinBlock) need = kMinBlock;
    // Free blocks are scattered over the swappable heap, so every block the
    // search looks at can cost a page fault. Look at a few blocks of the
    // request's own size class (which may be too small), then take the first
    // block of a larger class (always big enough); only when there is none
    // is the rest of the own class searched.
    const int own = bin_of(need);
    for (int pass = 0; pass < 3; ++pass) {
      for (int i = (pass == 1 ? own + 1 : own); i < (pass == 1 ? kBins : own + 1); ++i) {
        int probes = 0;
        for (Block* b = s_bins[i]; b; b = b->next) {
            if (pass == 0 && ++probes > 4) break;
            if (b->size() < need) continue;
            bin_remove(b);
            uint32_t rest = b->size() - need;
            if (rest >= kMinBlock) {
                b->size_flags = need | kInUse | (b->size_flags & kPrevUse);
                Block* r = b->after();
                set_free(r, rest, kPrevUse);
                bin_insert(r);
            } else {
                b->size_flags |= kInUse;
                b->after()->size_flags |= kPrevUse;
            }
            return b->payload();
        }
      }
    }
    // New arena: whole pages, one free block plus an in-use end sentinel.
    uint32_t pages = (need + kHdr + 16 + kPage - 1) / kPage;
    if (pages < 4) pages = 4;                         // 64 KiB arenas
    uint8_t* arena = take_pages(pages, kLarge);
    if (!arena) return nullptr;
    uint32_t total = pages * kPage - kHdr;            // leave room for the sentinel header
    Block* b = reinterpret_cast<Block*>(arena);
    b->prev_size = 0;
    Block* sentinel = reinterpret_cast<Block*>(arena + total);
    sentinel->size_flags = kInUse;                    // size 0: never coalesced
    set_free(b, total, kPrevUse);                     // nothing before the arena
    bin_insert(b);
    return large_alloc(want);
}

void large_free(void* p) {
    Block* b = block_of(p);
    uint32_t size = b->size();
    const uintptr_t freed_lo = reinterpret_cast<uintptr_t>(b), freed_hi = freed_lo + size;
    uint32_t prev_flag = b->size_flags & kPrevUse;
    // Merge with the next block if free.
    Block* n = b->after();
    if (n->size() && !n->in_use()) { bin_remove(n); size += n->size(); }
    // Merge with the previous block if free.
    if (!prev_flag) {
        Block* pv = b->before();
        bin_remove(pv);
        size += pv->size();
        b = pv;
        prev_flag = b->size_flags & kPrevUse;
    }
    set_free(b, size, prev_flag);
    bin_insert(b);
    // Whole pages of the merged free block around the freed one no longer
    // hold data: let the pager drop them instead of swapping them. The block
    // header and free-list links (first 16 bytes) and the next block's
    // prev_size (at the end) stay.
    if (size >= 2 * kPage) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(b) + 16, hi = reinterpret_cast<uintptr_t>(b) + size;
        uintptr_t a = freed_lo > kPage ? freed_lo - kPage : 0, e = freed_hi + kPage;
        if (a < lo) a = lo;
        if (e > hi) e = hi;
        if (e > a + kPage) n64_pager_discard(static_cast<uint32_t>(a), static_cast<uint32_t>(e - a));
    }
}

size_t usable(void* p) {
    uint8_t kind = s_page_kind[page_of(p)];
    if (kind == kLarge) return block_of(p)->size() - kHdr;
    return kind * 8u;
}

} // namespace

// ---------------------------------------------------------------- public C API
static size_t s_live;            // bytes in live allocations (usable sizes)

#ifdef N64_HEAP_PROFILE
static void* raw_vmalloc(size_t n);
static void raw_vfree(void* p);
static void* raw_vrealloc(void* p, size_t n);
#define n64_vmalloc raw_vmalloc
#define n64_vfree raw_vfree
#define n64_vrealloc raw_vrealloc
#define EXTERN_C static
#else
#define EXTERN_C extern "C"
#endif

EXTERN_C void* n64_vmalloc(size_t n) {
    init();
    if (__builtin_expect(n64_pager_report_due, 0)) n64_pager_report();
    if (!s_size) return std::malloc(n);
    if (n == 0) n = 1;
    void* p = (n <= kSmallMax) ? small_alloc(static_cast<uint32_t>((n + 7) / 8 - 1))
                               : large_alloc(static_cast<uint32_t>(n));
    if (p) s_live += usable(p);
    return p;
}

EXTERN_C void n64_vfree(void* p) {
    if (!p) return;
    if (!in_heap(p)) { std::free(p); return; }
    s_live -= usable(p);
    uint8_t kind = s_page_kind[page_of(p)];
    if (kind == kLarge) large_free(p);
    else if (kind != kUnused) small_free(p, kind - 1u);
}

EXTERN_C void* n64_vrealloc(void* p, size_t n) {
    if (!p) return n64_vmalloc(n);
    if (n == 0) { n64_vfree(p); return nullptr; }
    if (!in_heap(p)) return std::realloc(p, n);
    size_t have = usable(p);
    if (n <= have && (n > kSmallMax || have <= kSmallMax)) return p;
    void* q = n64_vmalloc(n);
    if (!q) return nullptr;
    std::memcpy(q, p, have < n ? have : n);
    n64_vfree(p);
    return q;
}

#ifdef N64_HEAP_PROFILE
#undef n64_vmalloc
#undef n64_vfree
#undef n64_vrealloc
// ---------------------------------------------------------------------------
// Heap profile (diagnostics build): every allocation carries an 8-byte header
// with the allocating call site's bucket; live bytes are kept per call site
// and the largest are logged at each [vheap] mark.
// ---------------------------------------------------------------------------
extern "C" char __paged_start[], __paged_end[];
namespace {
constexpr uint32_t kSites = 8192;
struct site { uint32_t ra, up; int32_t bytes; int32_t count; uint32_t dup, lo, hi; };
site s_sites[kSites];
struct hdr { uint16_t site; uint16_t back; uint32_t size; };
// The caller of the caller: the first other return address in the paged code
// found on the stack (a word that follows a call instruction).
uint32_t caller_above(uint32_t ra) {
    uint32_t sp;
    asm volatile("move %0,$sp" : "=r"(sp));
    const uint32_t lo = (uint32_t)(uintptr_t)__paged_start, hi = (uint32_t)(uintptr_t)__paged_end;
    const uint32_t* w = reinterpret_cast<const uint32_t*>((uintptr_t)(int32_t)(sp & ~3u));
    for (int i = 0; i < 160 && (uint32_t)(uintptr_t)(w + i) < 0x80800000u; ++i) {
        const uint32_t v = w[i];
        if (v < lo + 8 || v >= hi || (v & 3) || v == ra) continue;
        const uint32_t insn = *reinterpret_cast<const uint32_t*>((uintptr_t)(int32_t)(v - 8));
        if ((insn >> 26) == 3 || (insn & 0xFC1FFFFFu) == 0x0000F809u) return v;
    }
    return 0;
}
// Slot 0 is the overflow ("other"). The upper caller is read off the stack and
// can be stale, which makes many pairs: once the table is filling up, new ones
// are keyed by the direct caller alone.
uint32_t s_nsites;
uint16_t site_of(uint32_t ra, uint32_t up) {
    for (;;) {
        uint32_t h = ((ra >> 2) * 2654435761u ^ (up >> 2) * 40503u) >> 16;
        for (uint32_t i = 0; i < 64; ++i) {
            const uint32_t k = (h + i) & (kSites - 1);
            if (!k) continue;
            site& e = s_sites[k];
            if (e.ra == ra && e.up == up) return (uint16_t)k;
            if (e.ra == 0) {
                if (up && s_nsites > kSites / 2) break;
                e.ra = ra; e.up = up; ++s_nsites; return (uint16_t)k;
            }
        }
        if (!up) return 0;
        up = 0;
    }
}
void* prof_alloc(size_t n, uint32_t ra) {
    uint8_t* raw = static_cast<uint8_t*>(raw_vmalloc(n + 8));
    if (!raw) return nullptr;
    hdr* h = reinterpret_cast<hdr*>(raw);
    h->site = site_of(ra, ra == 0x4C5541u ? 0 : caller_above(ra));
    h->back = 0;
    h->size = (uint32_t)n;
    {
        site& e = s_sites[h->site];
        if (!e.lo || n < e.lo) e.lo = (uint32_t)n;
        if (n > e.hi) e.hi = (uint32_t)n;
    }
    s_sites[h->site].bytes += (int32_t)n;
    s_sites[h->site].count += 1;
    if (n >= 256 * 1024) std::fprintf(stderr, "[heapprof] + %u bytes at %p by %08lx\n", (unsigned)n, raw + 8, (unsigned long)ra);
    return raw + 8;
}
uint8_t* raw_of(void* p) {
    hdr* h = reinterpret_cast<hdr*>(static_cast<uint8_t*>(p) - 8);
    return reinterpret_cast<uint8_t*>(h) - h->back;
}
void prof_free(void* p) {
    hdr* h = reinterpret_cast<hdr*>(static_cast<uint8_t*>(p) - 8);
    site& e = s_sites[h->site];
    if (h->size >= 256 * 1024) std::fprintf(stderr, "[heapprof] - %u bytes at %p\n", (unsigned)h->size, p);
    e.bytes -= (int32_t)h->size;
    e.count -= 1;
    raw_vfree(raw_of(p));
}
} // namespace

// Large blocks (>= 128 KiB: decoded images, textures, font tables) are also
// logged individually with their size, so blocks allocated through SDL_malloc
// (charged to SDL_malloc itself) can be told apart.
static uint32_t charge_to(uint32_t ra) { return ra; }
extern "C" void* n64_vmalloc(size_t n) {
    init();
    if (n64_pager_report_due) n64_pager_report();
    if (!s_size) return std::malloc(n);
    return prof_alloc(n, charge_to((uint32_t)(uintptr_t)__builtin_return_address(0)));
}
extern "C" void n64_vfree(void* p) {
    if (!p) return;
    if (!in_heap(p)) { std::free(p); return; }
    prof_free(p);
}
extern "C" void* n64_vrealloc(void* p, size_t n) {
    if (!p) return n64_vmalloc(n);
    if (n == 0) { n64_vfree(p); return nullptr; }
    if (!in_heap(p)) return std::realloc(p, n);
    hdr* h = reinterpret_cast<hdr*>(static_cast<uint8_t*>(p) - 8);
    void* q = prof_alloc(n, s_sites[h->site].ra);   // (its own upper caller)
    if (!q) return nullptr;
    std::memcpy(q, p, h->size < n ? h->size : n);
    prof_free(p);
    return q;
}
extern "C" void* n64_lrealloc(void* p, size_t n) {   // Lua's allocator
    if (!n) { n64_vfree(p); return nullptr; }
    hdr* h = p && in_heap(p) ? reinterpret_cast<hdr*>(static_cast<uint8_t*>(p) - 8) : nullptr;
    void* q = prof_alloc(n, 0x4C5541u);
    if (q && h) { std::memcpy(q, p, h->size < n ? h->size : n); prof_free(p); }
    return q;
}
static void* vmalloc_aligned_prof(size_t n, size_t align, uint32_t ra) {
    uint8_t* u = static_cast<uint8_t*>(prof_alloc(n + align, ra));
    if (!u) return nullptr;
    uintptr_t a = (reinterpret_cast<uintptr_t>(u) + align - 1) & ~(uintptr_t)(align - 1);
    if (a != reinterpret_cast<uintptr_t>(u)) {
        hdr* h0 = reinterpret_cast<hdr*>(u - 8);
        hdr* h = reinterpret_cast<hdr*>(a - 8);
        const hdr copy = *h0;
        *h = copy;
        h->back = (uint16_t)(a - reinterpret_cast<uintptr_t>(u));
    }
    return reinterpret_cast<void*>(a);
}
extern "C" void n64_vheap_profile_dump(const char* why) {
    static uint16_t order[kSites];
    uint32_t n = 0;
    std::fprintf(stderr, "[heapprof] overflow %ld KiB, %lu sites in use; Lua %ld KiB\n", (long)(s_sites[0].bytes >> 10),
                 (unsigned long)s_nsites, (long)(s_sites[site_of(0x4C5541u, 0)].bytes >> 10));
    for (uint32_t i = 1; i < kSites; ++i) {
        if (!s_sites[i].ra || s_sites[i].bytes < 8 * 1024) continue;
        uint32_t k = n++;
        while (k > 0 && s_sites[order[k - 1]].bytes < s_sites[i].bytes) { order[k] = order[k - 1]; --k; }
        order[k] = (uint16_t)i;
    }
    std::fprintf(stderr, "[heapprof] %s: call sites by live bytes (ra, above, KiB, blocks, duplicate KiB)\n", why);
    for (uint32_t i = 0; i < n && i < 500; ++i) {
        const site& e = s_sites[order[i]];
        std::fprintf(stderr, "[heapprof]   %08lx %08lx %7ld %7ld %6lu %lu..%lu\n", (unsigned long)e.ra, (unsigned long)e.up,
                     (long)(e.bytes >> 10), (long)e.count, (unsigned long)(e.dup >> 10),
                     (unsigned long)e.lo, (unsigned long)e.hi);
    }
}
// Small objects whose contents (same size, same call site or not) occur more
// than once, and the live objects of each size class.
static void heap_duplicates() {
    // one content hash in 16 is followed up: the table then stays in RAM
    constexpr uint32_t kSlots = 1u << 16;
    uint32_t* seen = static_cast<uint32_t*>(raw_vmalloc(kSlots * 4));
    if (!seen) return;
    std::memset(seen, 0, kSlots * 4);
    static uint32_t live[kClasses], dups[kClasses];
    static uint8_t isfree[PG_SIZE / 8];
    uint32_t total = 0, dup = 0, zero = 0, words = 0;
    for (uint32_t page = 0; page < s_top; ++page) {
        const uint8_t kind = s_page_kind[page];
        if (kind == kLarge || kind == kUnused || !s_used[page]) continue;
        const uint32_t size = kind * 8u;
        std::memset(isfree, 0, sizeof isfree);
        for (uint32_t f = s_free_head[page]; f; f = *reinterpret_cast<uint16_t*>(page_addr(page) + (f - 1) * 8u))
            isfree[f - 1] = 1;
        for (uint32_t k = 0; k < s_bump[page]; ++k) {
            const uint32_t off = k * size;
            if (isfree[off / 8]) continue;
            const hdr* h = reinterpret_cast<const hdr*>(page_addr(page) + off);
            if (h->back || h->size + 8 > size) continue;
            const uint8_t* p = page_addr(page) + off + 8;
            uint32_t x = 2166136261u ^ h->size;
            for (uint32_t b = 0; b < h->size; ++b) x = (x ^ p[b]) * 16777619u;
            for (uint32_t b = 0; b + 4 <= h->size; b += 4) { ++words; zero += *reinterpret_cast<const uint32_t*>(p + b) == 0; }
            if (!x) x = 1;
            if (x >> 28) continue;
            ++live[kind - 1]; total += size;
            for (uint32_t i = x & (kSlots - 1), t = 0; t < 64; ++t, i = (i + 1) & (kSlots - 1)) {
                if (seen[i] == x) { ++dups[kind - 1]; dup += size; s_sites[h->site].dup += h->size; break; }
                if (!seen[i]) { seen[i] = x; break; }
            }
        }
    }
    raw_vfree(seen);
    std::fprintf(stderr, "[heapdup] sampled small objects %lu KiB, of which repeats of an earlier one %lu KiB; zero words %lu%%\n",
                 (unsigned long)(total >> 10), (unsigned long)(dup >> 10), (unsigned long)(words ? zero * 100ull / words : 0));
    for (uint32_t c = 0; c < kClasses; ++c)
        if (live[c] > 40)
            std::fprintf(stderr, "[heapdup]   slot %lu bytes: %lu live, %lu repeats\n", (unsigned long)((c + 1) * 8),
                         (unsigned long)live[c], (unsigned long)dups[c]);
}
#endif

extern "C" void* n64_vcalloc(size_t n, size_t size) {
    const size_t bytes = n * size;
    if (size && bytes / size != n) return nullptr;
#ifdef N64_HEAP_PROFILE
    init();
    void* p = s_size ? prof_alloc(bytes, charge_to((uint32_t)(uintptr_t)__builtin_return_address(0)))
                     : std::malloc(bytes);
#else
    void* p = n64_vmalloc(bytes);
#endif
    if (p) std::memset(p, 0, bytes);
    return p;
}

// Over-aligned allocations (rare): a large block with the payload moved up to
// the alignment; the gap in front becomes its own free block.
static void* vmalloc_aligned(size_t n, size_t align) {
#ifdef N64_HEAP_PROFILE
    init();
    if (s_size) return vmalloc_aligned_prof(n, align < 8 ? 8 : align, (uint32_t)(uintptr_t)__builtin_return_address(0));
#endif
    if (align <= 8) return n64_vmalloc(n);
    init();
    if (!s_size) return memalign(align, n);
    void* raw = large_alloc(static_cast<uint32_t>(n + align + kMinBlock));
    if (!raw) return nullptr;
    uintptr_t a = reinterpret_cast<uintptr_t>(raw);
    uintptr_t aligned = (a + align - 1) & ~(uintptr_t)(align - 1);
    if (aligned == a) { s_live += usable(raw); return raw; }
    while (aligned - a < kMinBlock) aligned += align;
    Block* b = block_of(raw);
    Block* nb = block_of(reinterpret_cast<void*>(aligned));
    uint32_t lead = static_cast<uint32_t>(aligned - a);
    nb->size_flags = (b->size() - lead) | kInUse;     // previous (lead) is free
    set_free(b, lead, b->size_flags & kPrevUse);
    nb->size_flags &= ~kPrevUse;
    bin_insert(b);
    s_live += usable(reinterpret_cast<void*>(aligned));
    return reinterpret_cast<void*>(aligned);
}

// ---------------------------------------------------------------- diagnostics
#include <cstdio>
#include <n64sys.h>
extern "C" void n64_vheap_report(size_t failed_request) {
    uint32_t small = 0, large = 0;
    for (uint32_t i = 0; i < s_top; ++i) (s_page_kind[i] == kLarge ? large : small)++;
    uint64_t free_large = 0;
    uint32_t free_blocks = 0;
    for (int i = 0; i < kBins; ++i)
        for (Block* b = s_bins[i]; b; b = b->next) { free_large += b->size(); ++free_blocks; }
    uint64_t free_small = 0;
    for (uint32_t i = 0; i < s_top; ++i) {
        const uint8_t kind = s_page_kind[i];
        if (kind != kLarge && kind != kUnused) free_small += (kPage / (kind * 8u) - s_used[i]) * (kind * 8u);
    }
    std::fprintf(stderr, "[vheap] request %u failed: %u/%u pages used (small %u, large %u); "
                 "free in large blocks %u KiB (%u blocks), in small slabs %u KiB\n",
                 (unsigned)failed_request, (unsigned)s_top, (unsigned)(s_size / kPage),
                 (unsigned)small, (unsigned)large, (unsigned)(free_large / 1024),
                 (unsigned)free_blocks, (unsigned)(free_small / 1024));
}

void n64_vheap_progress(uint32_t pages) {
    std::fprintf(stderr, "[vheap] %u MiB of virtual heap in use (%u KiB live) at %u s\n",
                 (unsigned)(pages * kPage >> 20), (unsigned)(s_live >> 10),
                 (unsigned)(get_ticks_ms() / 1000));
}

// ---------------------------------------------------------------- operator new
void* operator new(size_t n) {
#ifdef N64_HEAP_PROFILE
    init();
    void* p = s_size ? prof_alloc(n, (uint32_t)(uintptr_t)__builtin_return_address(0)) : std::malloc(n);
#else
    void* p = n64_vmalloc(n);
#endif
    if (!p) { n64_vheap_report(n); throw std::bad_alloc(); }
    return p;
}
void* operator new[](size_t n) { return operator new(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return n64_vmalloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return n64_vmalloc(n); }
void* operator new(size_t n, std::align_val_t a) {
    void* p = vmalloc_aligned(n, static_cast<size_t>(a));
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new[](size_t n, std::align_val_t a) { return operator new(n, a); }
void* operator new(size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return vmalloc_aligned(n, static_cast<size_t>(a)); }
void* operator new[](size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return vmalloc_aligned(n, static_cast<size_t>(a)); }

void operator delete(void* p) noexcept { n64_vfree(p); }
void operator delete[](void* p) noexcept { n64_vfree(p); }
void operator delete(void* p, size_t) noexcept { n64_vfree(p); }
void operator delete[](void* p, size_t) noexcept { n64_vfree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { n64_vfree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { n64_vfree(p); }
void operator delete(void* p, std::align_val_t) noexcept { n64_vfree(p); }
void operator delete[](void* p, std::align_val_t) noexcept { n64_vfree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { n64_vfree(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { n64_vfree(p); }

extern "C" void n64_render_try_lend(void) __attribute__((weak));
// Diagnostics: log the bytes in live allocations, with a label.
extern "C" void n64_vheap_mark(const char* what, int stage) {
    static int last = -1;
    std::fprintf(stderr, "[vheap] mark %s %d: %u KiB live, %u MiB reserved, at %u s\n", what, stage,
                 (unsigned)(s_live >> 10), (unsigned)(s_top * kPage >> 20), (unsigned)(get_ticks_ms() / 1000));
#ifdef N64_HEAP_PROFILE
    if (stage != last && stage == 105) heap_duplicates();
    if (stage != last && (stage == 105 || stage == 14)) n64_vheap_profile_dump(what);
#endif
    if (stage != last && n64_render_try_lend) n64_render_try_lend();
    if (stage != last && stage != 23) {                // 23: loading_stage::none (progress ticks)
        char why[48];
        std::snprintf(why, sizeof why, "before loading stage %d", stage);
        n64_pager_profile_dump(why);
    }
    last = stage;
}
extern "C" unsigned n64_vheap_live_kib(void) { return (unsigned)(s_live >> 10); }
