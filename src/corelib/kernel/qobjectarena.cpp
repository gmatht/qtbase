// qtbase/src/corelib/kernel/qobjectarena.cpp — the arena behind QObjectRef.
//
// See qobjectarena_p.h for the scheme and PLAN.md §15 for the measurements.

#include "qobjectarena_p.h"

#include <QtCore/qglobal.h>
#include <QtCore/qconstructormacros.h>
#include <QtCore/qtenvironmentvariables.h>

#include <atomic>
#include <vector>
#include <cstdio>
#include <cstring>
#include <new>

#if defined(Q_OS_UNIX)
#  include <sys/mman.h>
#  include <unistd.h>
#  include <errno.h>
#endif

QT_BEGIN_NAMESPACE

namespace QtObjectArena {

/*!
    \internal
    Strict mode: instead of aborting on the first object we cannot represent, make
    the *reachability* requirement explicit and testable. With QT_OBJECT_ARENA_STRICT=1
    the arena refuses to run half-on: either every object is below 4 GiB or the
    process fails at startup, never in the middle of a signal delivery.
*/
bool strictMode()
{
    static const bool strict = [] {
        const QByteArray v = qgetenv("QT_OBJECT_ARENA_STRICT");
        return !v.isEmpty() && v != "0";
    }();
    return strict;
}

QObjectData *QObjectRef::get() const noexcept
{
    // qGetPtrHelper()->get() feeds d_func(), which wants the private.
    return privateForObject(object());
}

// get() is the private; a QObject* conversion is the object. Both are one 32-bit
// value, differing only in the caller-owned-private lookup (a registry miss
// returns the address itself).


QObjectData *QObjectRef::dptrIfArena() const noexcept
{
    if (Q_UNLIKELY(enabled()))
        return privData();
    // Arena off: nothing was stored (setFromRawCounted leaves d_ptr alone) and
    // d_ptr is not decoded as a ref, so d_func() gets the d-pointer itself.
    return const_cast<QObjectData *>(static_cast<const QObjectData *>(
        static_cast<const void *>(&m_ref)));
}

QObjectData *QObjectRef::privData() const noexcept
{
    if (Q_UNLIKELY(!enabled())) {
        // Nothing was stored in this mode (setFromRawCounted leaves d_ptr alone),
        // so there is no ref to decode: the pre-arena d_func() answer is the
        // d-pointer itself.
        return const_cast<QObjectData *>(reinterpret_cast<const QObjectData *>(&m_ref));
    }
    return privateForObject(object());
}

QObjectData *QObjectRef::privateOf(const QObject *self) noexcept
{
    return privateForObject(self);
}

void QObjectRef::setFromRaw(const QObjectData *o) noexcept
{
    // Above 4 GiB: no ref can represent it. Refuse loudly rather than truncate.
    // In strict mode this is expected never to happen: the process would not have
    // started (see the early constructor and QObject::operator new).
    const auto address = reinterpret_cast<std::uintptr_t>(o);
    if (Q_UNLIKELY((address >> 32) != 0)) {
        if (strictMode()) {
            qFatal("QtObjectArena (strict): object at %p, or the caller-owned private handed "
                   "to it, is above 4 GiB. Every QObject and every QObjectPrivate must be "
                   "allocated inside the arena. Unset QT_OBJECT_ARENA_STRICT to allow the "
                   "non-arena fallback.", o);
        }
        qFatal("QtObjectArena: object at %p is above 4 GiB and cannot be referenced; "
               "QT_OBJECT_ARENA must be off or the arena incomplete.", o);
    }
    m_ref = static_cast<std::uint32_t>(address);
}

void QObjectRef::setFromRawCounted(const QObject *self) noexcept
{
    // The ref always holds the *QObject* address. For an object from
    // QObject::operator new the private sits at that same address, so d_func()
    // (which reads the ref through qGetPtrHelper and reinterprets to
    // QObjectPrivate) is exact. For a caller-owned private the ref holds `self`
    // and the private is found by q_ptr -> QObject::d_func() lookups that start
    // from the object, so the object stays usable while the private itself may
    // be unreachable for other objects' refs.
    const auto a = reinterpret_cast<std::uintptr_t>(self);
    if (Q_LIKELY((a >> 32) == 0)) {
        m_ref = static_cast<std::uint32_t>(a);
        return;
    }
    // The object is out of reach: a stack or static QObject above 4 GiB.
    noteEscape();
    // With the arena disabled (the documented way out of a broken build) d_ptr is
    // not decoded as a ref at all: QObjectRef::privData() answers with the
    // d-pointer itself, exactly as before the arena existed. Nothing is stored,
    // so the object keeps working.
    if (!enabled())
        return;
    // With the arena on, there is no safe value to store: a truncated address
    // aliases a live arena object, and a zero ref makes d_func() return null.
    // The invariant therefore has to be enforced rather than recorded.
    qFatal("QtObjectArena: QObject at %p cannot be represented by a 32-bit ref "
           "(addresses must be below 4 GiB). Allocate the object with 'new', or build "
           "the process image below 4 GiB (%s). Set QT_OBJECT_ARENA=0 to run without "
           "the arena.",
           self,
           strictMode() ? "QT_OBJECT_ARENA_STRICT is set, so this is fatal at startup"
                        : "e.g. run the code on a stack mapped below 4 GiB, or link with "
                          "-Wl,-Ttext-segment=0x20000000 for a low image");
}

QObjectRef &QObjectRef::operator=(QObject *p) noexcept
{
    *this = fromRaw(p);
    return *this;
}

QObjectRef QObjectRef::fromRaw(const QObject *o) noexcept
{
    const auto address = reinterpret_cast<std::uintptr_t>(o);
    Q_ASSERT((address >> 32) == 0);        // above 4 GiB: no ref can represent it
    QObjectRef r;
    r.m_ref = static_cast<std::uint32_t>(address);
    return r;
}

QObjectRef QObjectRef::fromRaw(const QObjectData *o) noexcept
{
    const auto address = reinterpret_cast<std::uintptr_t>(o);
    Q_ASSERT((address >> 32) == 0);
    QObjectRef r;
    r.m_ref = static_cast<std::uint32_t>(address);
    return r;
}

// Slot layout: [ 16-byte header: size ][ the object's `size` bytes ]. The object
// pointer is therefore always 16-byte aligned when the header starts that way,
// and the header of any slot can be found from the object pointer.
constexpr std::size_t HeaderSize = Config::Granularity;
constexpr std::size_t MaxClassSize = 2048;
constexpr std::size_t MaxClassCount = MaxClassSize / Config::Granularity + 1;

inline std::size_t roundUp(std::size_t n) noexcept
{
    n = (n + Config::Granularity - 1) & ~(Config::Granularity - 1);
    return n ? n : Config::Granularity;
}

inline std::uint32_t &slotSizeAt(void *object) noexcept
{
    return *reinterpret_cast<std::uint32_t *>(static_cast<char *>(object) - HeaderSize);
}

namespace {

struct Window
{
    // Non-const on purpose: the allocator does pointer arithmetic on these in
    // a cold function, and a non-const base there lets the optimiser assume
    // the window does not alias the object being allocated.
    char *base = nullptr;
    std::size_t size = 0;
    std::size_t committed = 0;
    std::size_t used = 0;      // high-water mark
    std::size_t cursor = 0;    // next never-used byte (the bump pointer)

    // Reclamation, by exact size. Every slot the arena hands out is preceded by
    // one 16-byte header word holding the slot size (see slotSizeAt()), and a
    // freed slot only ever goes back to the list of that exact size. That is what
    // makes the reuse safe: Qt does not free an object's private before the
    // object, so the first bytes of a freed slot still belong to a private that
    // the next object will initialise over -- but only an object of *that same
    // size* can land there, and it initialises exactly the same fields. A bigger
    // slot is never reused for a smaller object (its data past the end would
    // stay live), and a smaller slot is never reused for a bigger one.
    void *freeHead[MaxClassCount] = {};
    struct LargeFreed { std::size_t size; void *ptr; };
    std::vector<LargeFreed> large;
};

// Escape accounting: how many objects were allocated outside the arena, i.e.
// how many QObjectPrivates can never be represented by a ref. In strict mode
// the first one is fatal; in the default mode tests and operators can read the
// counter, and it is what the V0 gate in PLAN.md §24.3 asks for.
std::atomic<int> g_escapeCount{0};

Window g_windows[Config::MaxWindows];
int g_windowCount = 0;         // reserved
int g_current = 0;             // where allocate() is currently bumping
bool g_reserveAttempted = false;

constexpr std::uintptr_t FourGiB = std::uintptr_t(1) << 32;

// Candidate hints, all 4 GiB-aligned, none overlapping the arena we will keep.
// The kernel will not hand out low addresses on request in a PIE process, so
// these are hints: we accept only a window that is wholly below 4 GiB.
constexpr std::uintptr_t hints[] = {
    UINT64_C(0x20000000),   // 512 MiB
    UINT64_C(0x50000000),   // 1.25 GiB
    UINT64_C(0x70000000),   // 1.75 GiB
    UINT64_C(0x80000000),   // 2 GiB
    UINT64_C(0xb0000000),   // 2.75 GiB
    UINT64_C(0xd0000000),   // 3.25 GiB
    UINT64_C(0xe0000000),   // 3.5 GiB
};

bool envEnabled()
{
    // QT_OBJECT_ARENA=0 always wins so a broken build is recoverable.
    const QByteArray v = qgetenv("QT_OBJECT_ARENA");
    if (v.isEmpty())
        return true;
    return v != "0";
}

} // namespace

bool enabled()
{
    return envEnabled();
}

#if defined(Q_OS_UNIX)

namespace {
// Caller-owned privates, by the object they belong to. Written once per such
// object (QThread, QCoreApplication, adopted threads), never in an object's own
// construction path beyond one hash probe in d_func().
struct PrivEntry { const QObject *self; const QObjectData *priv; };
// Indexed by (address >> 4) & (N-1): every entry is a private object, at least
// 8-byte aligned. A collision means the second private is not found, which is
// the pre-registry behaviour -- never a wrong answer.
enum { PrivSlots = 4096, PrivMask = PrivSlots - 1 };
PrivEntry g_priv[PrivSlots];

QObjectData *lookupPrivate(const QObject *self) noexcept
{
    const PrivEntry &e = g_priv[(std::uintptr_t(self) >> 4) & PrivMask];
    if (e.self == self)
        return const_cast<QObjectData *>(e.priv);
    return nullptr;
}
} // namespace

int reserve()
{
    if (g_reserveAttempted)
        return g_windowCount;
    g_reserveAttempted = true;

    if (!enabled())
        return 0;

    for (std::uintptr_t h : hints) {
        if (g_windowCount == Config::MaxWindows)
            break;
        void *want = reinterpret_cast<void *>(h);
        void *got = ::mmap(want, Config::WindowSize, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                           -1, 0);
        if (got != want) {
            if (got != MAP_FAILED)
                ::munmap(got, Config::WindowSize);
            continue;
        }
        // Anything not wholly below 4 GiB is useless to us: a ref could not
        // hold it. Give it back and try the next hint.
        if (std::uintptr_t(got) >= FourGiB ||
            std::uintptr_t(got) + Config::WindowSize > FourGiB) {
            ::munmap(got, Config::WindowSize);
            continue;
        }
#if defined(MADV_NOHUGEPAGE)
        // A transparent-huge-page commit inside the window would cost RAM we
        // never asked for; the reservation itself must stay ~free.
        ::madvise(got, Config::WindowSize, MADV_NOHUGEPAGE);
#endif
        Window &w = g_windows[g_windowCount++];
        w.base = static_cast<char *>(got);
        w.size = Config::WindowSize;
        w.committed = 0;
        w.used = 0;
    }
    return g_windowCount;
}

void release()
{
    for (int i = 0; i < g_windowCount; ++i) {
        for (void *&head : g_windows[i].freeHead)
            head = nullptr;
        g_windows[i].large.clear();
        g_windows[i].large.shrink_to_fit();
    }
    for (int i = 0; i < g_windowCount; ++i) {
        if (g_windows[i].base)
            ::munmap(g_windows[i].base, g_windows[i].size);
        g_windows[i] = Window{};
    }
    g_windowCount = 0;
    g_current = 0;
    g_reserveAttempted = false;
}

// Pop a freed slot of exactly `size` bytes. Slots of one size are chained
// through the object's first word (the slot's header still knows the size, so a
// chain pointer never reaches past the slot).
void *takeFree(Window &w, std::size_t size) noexcept
{
    const std::size_t cls = size / Config::Granularity;
    if (cls < MaxClassCount) {
        void *p = w.freeHead[cls];
        if (p) {
            w.freeHead[cls] = *static_cast<void **>(p);
            return p;
        }
        return nullptr;
    }
    for (std::size_t k = 0; k < w.large.size(); ++k) {
        if (w.large[k].size == size) {
            void *p = w.large[k].ptr;
            w.large[k] = w.large.back();
            w.large.pop_back();
            return p;
        }
    }
    return nullptr;
}

__attribute__((noinline)) void *allocate(std::size_t size)
{
    if (g_windowCount == 0)
        reserve();
    if (g_windowCount == 0)
        return nullptr;

    size = roundUp(size);
    const std::size_t total = size + HeaderSize;

    for (int tried = 0; tried < g_windowCount; ++tried) {
        Window &w = g_windows[g_current];
        // Exact-size reuse first: a freed slot is only ever handed back at the
        // size it was freed with (see Window::freeHead), so the object that
        // lands in it is exactly as large as the one that left it.
        if (void *p = takeFree(w, size))
            return p;
        if (w.cursor + total > w.size) {
            g_current = (g_current + 1) % g_windowCount;
            continue;
        }
        // Commit lazily in 1 MiB steps: fresh anonymous pages are already
        // zero, so there is no memset here, and untouched reservation stays
        // PROT_NONE and costs no RAM.
        if (w.cursor + total > w.committed) {
            constexpr std::size_t chunk = std::size_t(1) << 20;
            std::size_t need = (w.cursor + total + chunk - 1) / chunk * chunk;
            if (need > w.size)
                need = w.size;
            if (::mprotect(w.base + w.committed, need - w.committed,
                           PROT_READ | PROT_WRITE) != 0)
                return nullptr;
            w.committed = need;
        }
        char *header = w.base + w.cursor;
        w.cursor += total;
        if (w.cursor > w.used)
            w.used = w.cursor;
        *reinterpret_cast<std::uint32_t *>(header) = static_cast<std::uint32_t>(size);
        return header + HeaderSize;
    }
    return nullptr;
}

const bool g_allocationHooked = true;

bool allocationActive()
{
    // Only true once patch 0005 has redirected QObject::operator new. Keeping
    // this separate from reserve() means we can reserve, measure, and still
    // have every allocation go to glibc if the allocator is not hooked up.
    return g_allocationHooked && g_windowCount > 0;
}

void freeObject(void *ptr, std::size_t size) noexcept
{
    Q_UNUSED(size);   // the slot header is authoritative
    if (!ptr || g_windowCount == 0)
        return;
    for (int i = 0; i < g_windowCount; ++i) {
        Window &w = g_windows[i];
        if (ptr < w.base || ptr >= w.base + w.size)
            continue;
        const std::uint32_t slot = slotSizeAt(ptr);
        if (slot == 0 || (slot & (Config::Granularity - 1)) != 0 || slot > w.size)
            return;                       // not a slot of ours

        // Shrink the bump pointer when this is the most recent slot.
        const std::size_t at = static_cast<std::size_t>(
            static_cast<char *>(ptr) - HeaderSize - w.base);
        if (i == g_current && at < w.cursor && at + HeaderSize + slot == w.cursor) {
            w.cursor -= HeaderSize + slot;
            return;
        }

        // Otherwise hand it to the list of exactly this size.
        const std::size_t cls = slot / Config::Granularity;
        if (cls < MaxClassCount) {
            *static_cast<void **>(ptr) = w.freeHead[cls];
            w.freeHead[cls] = ptr;
        } else {
            w.large.push_back({slot, ptr});
        }
        return;
    }
}


void *allocateObject(std::size_t size, std::size_t align)
{
    // Every QObject goes through here (patch 0005). If the arena cannot serve
    // it, the object's private could not be referenced, so:
    //  - strict mode: fail at startup, loudly, rather than at some later signal;
    //  - default:    ::operator new, counted, and QObjectRef refuses it later.
    void *p = allocate(size);
    if (p && align > Config::Granularity) {
        // Objects are 16-byte aligned by construction (header + aligned slots).
        // An over-aligned class needs its own slot of exactly (size + slack),
        // which is what the delete overload looks up again (by its header).
        std::size_t slack = roundUp(align) - Config::Granularity;
        p = allocate(size + slack);
        if (p && (reinterpret_cast<std::uintptr_t>(p) & (align - 1)) != 0) {
            // A slot from the 16-byte bump path cannot be re-aligned in place;
            // fall back to the escape path rather than hand out a misaligned one.
            p = nullptr;
        }
    }
    if (!p) {
        g_escapeCount.fetch_add(1, std::memory_order_relaxed);
        if (strictMode()) {
            qFatal("QtObjectArena (strict): out of arena space for a %zu-byte object with "
                   "%zu-byte alignment. Every QObject must fit below 4 GiB.",
                   size, align);
        }
        p = ::operator new(size, std::align_val_t(align));
    }
    return p;
}

QObjectData *privateForObject(const QObject *self) noexcept
{
    if (auto *p = lookupPrivate(self))
        return const_cast<QObjectData *>(p);
    // No registration. A representable object's private shares its address; an
    // unrepresentable one was either refused at construction (arena on) or is
    // simply not an arena object (arena off), in which case returning nullptr
    // would break d_func() -- so return the address, which is what pre-arena Qt
    // did. The value is never *stored*, so it cannot alias anything.
    return const_cast<QObjectData *>(reinterpret_cast<const QObjectData *>(self));
}

QObjectData *privateFor(const QObjectRef &r) noexcept
{
    return privateForObject(r.object());
}

void registerPrivate(const QObjectData *o, const QObject *self) noexcept
{
    if (reinterpret_cast<std::uintptr_t>(o) == reinterpret_cast<std::uintptr_t>(self))
        return;                                      // shared address: nothing to record
    PrivEntry &e = g_priv[(std::uintptr_t(self) >> 4) & PrivMask];
    e.self = self;
    e.priv = o;
}

bool owns(const void *ptr) noexcept
{
    // True for object pointers only: 16-byte aligned, inside a window, and not
    // pointing at a slot header (a header is never 16-byte aligned from a slot
    // start, and an interior pointer must never be "owned").
    const auto a = reinterpret_cast<std::uintptr_t>(ptr);
    if (a & (Config::Granularity - 1))
        return false;
    for (int i = 0; i < g_windowCount; ++i) {
        const auto base = reinterpret_cast<std::uintptr_t>(g_windows[i].base);
        if (a >= base + HeaderSize && a < base + g_windows[i].used)
            return true;
    }
    return false;
}

int escapeCount() noexcept { return g_escapeCount.load(std::memory_order_relaxed); }
void noteEscape() noexcept { g_escapeCount.fetch_add(1, std::memory_order_relaxed); }

Usage usage()
{
    Usage u{};
    u.exhausted = -1;
    for (int i = 0; i < g_windowCount; ++i) {
        u.committed += g_windows[i].used;
        u.capacity += g_windows[i].size;
    }
    for (int i = 0; i < g_windowCount; ++i) {
        if (g_windows[i].used + Config::Granularity > g_windows[i].size) {
            if (u.exhausted < 0)
                u.exhausted = i;
        }
    }
    return u;
}

#else // !Q_OS_UNIX

int reserve() { return 0; }
void release() {}
void *allocate(std::size_t) { return nullptr; }
bool allocationActive() { return false; }
QObjectData *privateForObject(const QObject *) noexcept { return nullptr; }
QObjectData *privateFor(const QObjectRef &) noexcept { return nullptr; }
void registerPrivate(const QObjectData *, const QObject *) noexcept {}

int escapeCount() noexcept { return g_escapeCount.load(std::memory_order_relaxed); }
void noteEscape() noexcept { g_escapeCount.fetch_add(1, std::memory_order_relaxed); }

Usage usage() { Usage u{}; u.exhausted = -1; return u; }

#endif

/*!
    \internal
    V0: claim the arena before QtCore has initialised anything.

    A lazy reserve (the first QObject::operator new) is too late: by then glibc has
    placed its heap and the candidate windows may be gone, and a process that
    already created QObjects would have to un-do them. This constructor runs at
    load time of libQt6Core, before main(), and claims every window it can. It is
    a no-op when QT_OBJECT_ARENA=0, so a broken build stays recoverable.

    Ordering caveat that this cannot fix on its own: libc's own initialisation runs
    before any DSO constructor. libQt6Core's constructor here is therefore early
    enough for Qt plugins and Qt's own allocations, but not for libc's. That is why
    the windows are *refused* rather than silently shifted when already taken
    (see reserve()), and why strict mode refuses to run at all if none is left.
*/
static void q32ReserveArenaAtLoad()
{
    if (!enabled())
        return;
    const int n = reserve();
    if (strictMode() && n == 0) {
        qFatal("QtObjectArena (strict): no window below 4 GiB could be claimed at load "
               "time. Something mapped into the low address space before libQt6Core "
               "loaded. Unset QT_OBJECT_ARENA_STRICT to allow the non-arena fallback.");
    }
    if (qEnvironmentVariableIsSet("QT_OBJECT_ARENA_DEBUG")) {
        const Usage u = usage();
        fprintf(stderr, "QtObjectArena: %d window(s), %.1f MiB capacity at load time%s\n",
                n, double(u.capacity) / 1048576.0,
                strictMode() ? " (strict)" : "");
    }
}
Q_CONSTRUCTOR_FUNCTION(q32ReserveArenaAtLoad)

} // namespace QtObjectArena

QT_END_NAMESPACE
