#include "txn.h"
#include <vector>
#include <algorithm>
#include <cstring>
#include <cstdint>
#include "log.h"

namespace txn {
namespace {
constexpr uintptr_t kPage = 0x1000;
constexpr size_t kMaxSaved = 8192;  // 32 MB of copies per transaction at most

struct Range { uintptr_t lo, hi; };
struct Reservation { uintptr_t base; SIZE_T size; };

CRITICAL_SECTION g_lock;
std::vector<Reservation> g_vallocs;  // VirtualAlloc reservations made by the game
std::vector<HANDLE> g_heaps;         // heaps the game created
std::vector<Range> g_ranges;         // committed read/write ranges to protect (page aligned, sorted)

volatile LONG g_active = 0;
bool g_keep = false;
const char* g_keepWhy = nullptr;
uint8_t* g_saveMem = nullptr;        // kMaxSaved pages
uintptr_t* g_saveAddr = nullptr;
volatile LONG g_saved = 0;
std::vector<uintptr_t> g_hotCh[2];
std::vector<uintptr_t>* g_hotp = &g_hotCh[0];
#define g_hot (*g_hotp)
std::vector<uintptr_t> g_nextHot;
int g_txnCount = 0;
// Undo log from Record(): pre-images of the pages a stretch of the game's frame wrote.
uint8_t* g_undoMem = nullptr;
uintptr_t* g_undoAddr = nullptr;
LONG g_undoCount = 0;
bool g_undoValid = false;
uint8_t* g_swapMem = nullptr;  // current contents while the undo log is applied
bool g_undoApplied = false;
std::vector<uint8_t> g_changed;
int g_hotCount = 0;

bool InRanges(uintptr_t a) {
    // binary search over sorted ranges
    size_t lo = 0, hi = g_ranges.size();
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (a < g_ranges[m].lo) hi = m;
        else if (a >= g_ranges[m].hi) lo = m + 1;
        else return true;
    }
    return false;
}

void Unprotect() {
    DWORD old;
    for (const Range& r : g_ranges) VirtualProtect(reinterpret_cast<void*>(r.lo), r.hi - r.lo, PAGE_READWRITE, &old);
}

LONG CALLBACK OnFault(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!g_active) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t page = er->ExceptionInformation[1] & ~(kPage - 1);
    if (!InRanges(page)) return EXCEPTION_CONTINUE_SEARCH;
    EnterCriticalSection(&g_lock);
    // Another thread may have handled this page already.
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery(reinterpret_cast<void*>(page), &mi, sizeof mi) && (mi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY))) {
        LeaveCriticalSection(&g_lock);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    DWORD old;
    if (g_saved < LONG(kMaxSaved)) {
        memcpy(g_saveMem + size_t(g_saved) * kPage, reinterpret_cast<void*>(page), kPage);
        g_saveAddr[g_saved] = page;
        ++g_saved;
        VirtualProtect(reinterpret_cast<void*>(page), kPage, PAGE_READWRITE, &old);
    } else {
        // Out of room: give up the rollback for this transaction.
        g_keep = true;
        g_keepWhy = "wrote too much memory";
        Unprotect();
        InterlockedExchange(&g_active, 0);
    }
    LeaveCriticalSection(&g_lock);
    return EXCEPTION_CONTINUE_EXECUTION;
}

void AddCommitted(std::vector<Range>& out, uintptr_t base, SIZE_T size) {
    uintptr_t a = base, end = base + size;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mi, sizeof mi)) break;
        uintptr_t lo = uintptr_t(mi.BaseAddress), hi = lo + mi.RegionSize;
        if (hi > end) hi = end;
        if (mi.State == MEM_COMMIT && (mi.Protect == PAGE_READWRITE || mi.Protect == PAGE_WRITECOPY)) out.push_back({lo, hi});
        if (hi <= a) break;
        a = hi;
    }
}
}  // namespace

void Install() {
    InitializeCriticalSection(&g_lock);
    g_vallocs.reserve(256);
    AddVectoredExceptionHandler(1, OnFault);
}

void NoteVirtualAlloc(void* p, SIZE_T n, DWORD type) {
    if (!p) return;
    EnterCriticalSection(&g_lock);
    if (type & MEM_RESERVE) {
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(p, &mi, sizeof mi)) {
            uintptr_t base = uintptr_t(mi.AllocationBase);
            bool known = false;
            for (auto& r : g_vallocs)
                if (r.base == base) { known = true; break; }
            if (!known) g_vallocs.push_back({base, (n + 0xFFFF) & ~SIZE_T(0xFFFF)});
        }
    }
    LeaveCriticalSection(&g_lock);
}

void NoteVirtualFree(void* p, DWORD type) {
    if (!(type & MEM_RELEASE)) return;
    EnterCriticalSection(&g_lock);
    uintptr_t b = uintptr_t(p);
    g_vallocs.erase(std::remove_if(g_vallocs.begin(), g_vallocs.end(), [b](const Reservation& r) { return r.base == b; }),
                    g_vallocs.end());
    LeaveCriticalSection(&g_lock);
}

void NoteHeapCreate(HANDLE h) {
    if (!h) return;
    EnterCriticalSection(&g_lock);
    if (std::find(g_heaps.begin(), g_heaps.end(), h) == g_heaps.end()) g_heaps.push_back(h);
    LeaveCriticalSection(&g_lock);
}

void Refresh() {
    std::vector<Range> r;
    // The game's data section (image .data incl. bss): 0x4ad000-0x635b28, page rounded.
    AddCommitted(r, 0x4ad000, 0x636000 - 0x4ad000);
    // The game's memory pool: one GlobalAlloc block, base [0x597e30], end [0x597e20].
    uintptr_t pb = *reinterpret_cast<uintptr_t*>(0x597e30), pe = *reinterpret_cast<uintptr_t*>(0x597e20);
    if (pb && pe > pb) {
        uintptr_t lo = (pb + kPage - 1) & ~(kPage - 1), hi = pe & ~(kPage - 1);
        if (hi > lo) AddCommitted(r, lo, hi - lo);
    }
    EnterCriticalSection(&g_lock);
    std::vector<Reservation> va = g_vallocs;
    std::vector<HANDLE> heaps = g_heaps;
    LeaveCriticalSection(&g_lock);
    HANDLE crt = *reinterpret_cast<HANDLE*>(0x634b0c);  // the game's C runtime heap
    if (crt && std::find(heaps.begin(), heaps.end(), crt) == heaps.end()) heaps.push_back(crt);
    for (const Reservation& v : va) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(reinterpret_cast<void*>(v.base), &mi, sizeof mi) || uintptr_t(mi.AllocationBase) != v.base) continue;
        AddCommitted(r, v.base, v.size);
    }
    // Heaps: every segment's committed pages (walked every couple of seconds; segments rarely change).
    static int walkCountdown = 0;
    static std::vector<Range> heapRanges;
    if (--walkCountdown <= 0) {
    walkCountdown = 60;
    heapRanges.clear();
    std::vector<Range>& hr = heapRanges;
    for (HANDLE h : heaps) {
        if (!HeapLock(h)) continue;
        PROCESS_HEAP_ENTRY e = {};
        std::vector<Range> regions;
        std::vector<Range> big;
        while (HeapWalk(h, &e)) {
            if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) && e.cbData >= 0x10000) {
                uintptr_t lo = (uintptr_t(e.lpData)) & ~(kPage - 1), hi = (uintptr_t(e.lpData) + e.cbData + kPage - 1) & ~(kPage - 1);
                big.push_back({lo, hi});
            }
            if (e.wFlags & PROCESS_HEAP_REGION) {
                uintptr_t lo = uintptr_t(e.Region.lpFirstBlock) & ~(kPage - 1);
                uintptr_t hi = uintptr_t(e.Region.lpLastBlock);
                MEMORY_BASIC_INFORMATION mi;
                if (VirtualQuery(e.lpData, &mi, sizeof mi)) {
                    uintptr_t ab = uintptr_t(mi.AllocationBase);
                    if (lo < ab) lo = ab;
                }
                if (hi > lo) { hr.push_back({lo, hi}); regions.push_back({lo, hi}); }
            }
        }
        HeapUnlock(h);
        // Large blocks live in their own allocations outside the heap's segments.
        for (const Range& b : big) {
            bool inside = false;
            for (const Range& g : regions)
                if (b.lo >= g.lo && b.lo < g.hi) { inside = true; break; }
            if (!inside) hr.push_back(b);
        }
    }
    }
    for (const Range& h : heapRanges) AddCommitted(r, h.lo, h.hi - h.lo);
    std::sort(r.begin(), r.end(), [](const Range& a, const Range& b) { return a.lo < b.lo; });
    // merge
    std::vector<Range> m;
    for (const Range& x : r) {
        if (!m.empty() && x.lo <= m.back().hi) m.back().hi = std::max(m.back().hi, x.hi);
        else m.push_back(x);
    }
    g_ranges.swap(m);
    if (!g_saveMem) {
        g_saveMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxSaved * kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_saveAddr = static_cast<uintptr_t*>(VirtualAlloc(nullptr, kMaxSaved * sizeof(uintptr_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_undoMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxSaved * kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_undoAddr = static_cast<uintptr_t*>(VirtualAlloc(nullptr, kMaxSaved * sizeof(uintptr_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_swapMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxSaved * kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_nextHot.reserve(kMaxSaved);
        g_hotCh[0].reserve(kMaxSaved);
        g_hotCh[1].reserve(kMaxSaved);
    }
}

size_t ProtectedBytes() {
    size_t n = 0;
    for (const Range& r : g_ranges) n += r.hi - r.lo;
    return n;
}

bool Active() { return g_active != 0; }

bool Begin(int channel) {
    if (!g_saveMem || !g_undoMem || !g_swapMem || g_ranges.empty() || g_active) return false;
    g_hotp = &g_hotCh[channel & 1];
    g_keep = false;
    g_keepWhy = nullptr;
    g_saved = 0;
    g_nextHot.clear();
    DWORD old;
    // Pages written last time are copied up front and left writable (saves a fault each).
    g_hotCount = 0;
    for (uintptr_t p : g_hot) {
        if (!InRanges(p) || g_saved >= LONG(kMaxSaved)) continue;
        memcpy(g_saveMem + size_t(g_saved) * kPage, reinterpret_cast<void*>(p), kPage);
        g_saveAddr[g_saved++] = p;
        ++g_hotCount;
    }
    InterlockedExchange(&g_active, 1);
    for (const Range& r : g_ranges) VirtualProtect(reinterpret_cast<void*>(r.lo), r.hi - r.lo, PAGE_READONLY, &old);
    // Re-open the hot pages, coalescing runs.
    std::sort(g_hot.begin(), g_hot.end());
    for (size_t i = 0; i < g_hot.size();) {
        size_t j = i + 1;
        while (j < g_hot.size() && g_hot[j] == g_hot[j - 1] + kPage) ++j;
        if (InRanges(g_hot[i])) VirtualProtect(reinterpret_cast<void*>(g_hot[i]), (j - i) * kPage, PAGE_READWRITE, &old);
        i = j;
    }
    return true;
}

void Keep(const char* why) {
    EnterCriticalSection(&g_lock);
    if (g_active) {
        g_keep = true;
        g_keepWhy = why;
        InterlockedExchange(&g_active, 0);
        Unprotect();
    } else if (!g_keep && g_saved) {
        // already ended by overflow; nothing to do
    }
    LeaveCriticalSection(&g_lock);
}

Result End() {
    Result res = {false, 0, g_hotCount, nullptr};
    EnterCriticalSection(&g_lock);
    bool wasActive = g_active != 0;
    InterlockedExchange(&g_active, 0);
    if (wasActive) Unprotect();
    res.pages = int(g_saved);
    g_changed.assign(size_t(g_hotCount), 0);
    for (int i = 0; i < g_hotCount && i < g_saved; ++i)
        g_changed[i] = memcmp(reinterpret_cast<void*>(g_saveAddr[i]), g_saveMem + size_t(i) * kPage, kPage) != 0;
    if (!g_keep) {
        for (LONG i = g_saved - 1; i >= 0; --i)
            memcpy(reinterpret_cast<void*>(g_saveAddr[i]), g_saveMem + size_t(i) * kPage, kPage);
        res.rolledBack = true;
    } else {
        res.keptWhy = g_keepWhy;
    }
    // Next time's hot pages: the ones that faulted, plus pre-copied ones that actually changed.
    g_nextHot.clear();
    bool prune = (++g_txnCount & 31) == 0;  // drop pre-copied pages that stopped changing now and then
    for (LONG i = 0; i < g_saved; ++i) {
        if (prune && i < g_hotCount && !g_changed[size_t(i)]) continue;
        g_nextHot.push_back(g_saveAddr[i]);
    }
    g_hot.swap(g_nextHot);
    g_saved = 0;
    LeaveCriticalSection(&g_lock);
    return res;
}
bool EndRecord(const char** why) {
    EnterCriticalSection(&g_lock);
    bool wasActive = g_active != 0;
    InterlockedExchange(&g_active, 0);
    if (wasActive) Unprotect();
    bool ok = !g_keep;
    if (why) *why = g_keepWhy;
    // Hot bookkeeping as in End (nothing is restored: the frame's writes stand).
    g_changed.assign(size_t(g_hotCount), 0);
    for (int i = 0; i < g_hotCount && i < g_saved; ++i)
        g_changed[i] = memcmp(reinterpret_cast<void*>(g_saveAddr[i]), g_saveMem + size_t(i) * kPage, kPage) != 0;
    g_nextHot.clear();
    bool prune = (++g_txnCount & 31) == 0;
    for (LONG i = 0; i < g_saved; ++i) {
        if (prune && i < g_hotCount && !g_changed[size_t(i)]) continue;
        g_nextHot.push_back(g_saveAddr[i]);
    }
    g_hot.swap(g_nextHot);
    if (ok) {
        // The copies become the undo log (swap buffers rather than copy).
        std::swap(g_saveMem, g_undoMem);
        std::swap(g_saveAddr, g_undoAddr);
        g_undoCount = g_saved;
    }
    g_undoValid = ok;
    g_saved = 0;
    LeaveCriticalSection(&g_lock);
    return ok;
}

bool HaveUndo() { return g_undoValid && g_undoCount > 0; }
int UndoPages() { return g_undoValid ? int(g_undoCount) : 0; }

void ApplyUndo() {
    if (!HaveUndo() || g_undoApplied) return;
    for (LONG i = 0; i < g_undoCount; ++i) {
        void* p = reinterpret_cast<void*>(g_undoAddr[i]);
        memcpy(g_swapMem + size_t(i) * kPage, p, kPage);
        memcpy(p, g_undoMem + size_t(i) * kPage, kPage);
    }
    g_undoApplied = true;
}

void RevertUndo() {
    if (!g_undoApplied) return;
    for (LONG i = 0; i < g_undoCount; ++i)
        memcpy(reinterpret_cast<void*>(g_undoAddr[i]), g_swapMem + size_t(i) * kPage, kPage);
    g_undoApplied = false;
}

void DropUndo() { g_undoValid = false; g_undoCount = 0; }
}  // namespace txn
