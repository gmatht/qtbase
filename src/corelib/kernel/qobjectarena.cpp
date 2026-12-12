// qtbase/src/corelib/kernel/qobjectarena.cpp — the arena behind QObjectRef.
//
// See qobjectarena_p.h for the scheme and PLAN.md §15 for the measurements.

#include "qobjectarena_p.h"

#include <QtCore/qglobal.h>
#include <QtCore/qconstructormacros.h>
#include <QtCore/qtenvironmentvariables.h>

#include <atomic>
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


QObjectData *QObjectRef::privData() const noexcept
{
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
    // The object itself is out of reach (a stack or static QObject). Count it;
    // strict mode makes it a startup failure. The ref is left at 0 -- deliberately
    // not a truncated address: a truncation would look like a valid arena object
    // and point into the arena, which is precisely the aliasing this design must
    // never produce (the object is then "unrepresentable", and d_func() says so).
    noteEscape();
    if (strictMode()) {
        qFatal("QtObjectArena (strict): QObject at %p is above 4 GiB. Every QObject must be "
               "allocated with QObject::operator new, or built on a below-4-GiB stack.",
               self);
    }
    m_ref = 0;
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

namespace {

struct Window
{
    char *base = nullptr;
    std::size_t size = 0;
    std::size_t committed = 0;
    std::size_t used = 0;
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
        if (g_windows[i].base)
            ::munmap(g_windows[i].base, g_windows[i].size);
        g_windows[i] = Window{};
    }
    g_windowCount = 0;
    g_current = 0;
    g_reserveAttempted = false;
}

void *allocate(std::size_t size)
{
    if (g_windowCount == 0)
        reserve();
    if (g_windowCount == 0)
        return nullptr;

    size = (size + Config::Granularity - 1) & ~(Config::Granularity - 1);
    if (size == 0)
        size = Config::Granularity;

    for (int tried = 0; tried < g_windowCount; ++tried) {
        Window &w = g_windows[g_current];
        if (w.used + size > w.size) {
            g_current = (g_current + 1) % g_windowCount;
            continue;
        }
        // Commit lazily in 1 MiB steps: fresh anonymous pages are already
        // zero, so there is no memset here, and untouched reservation stays
        // PROT_NONE and costs no RAM.
        if (w.used + size > w.committed) {
            constexpr std::size_t chunk = std::size_t(1) << 20;
            std::size_t need = (w.used + size + chunk - 1) / chunk * chunk;
            if (need > w.size)
                need = w.size;
            if (::mprotect(w.base + w.committed, need - w.committed,
                           PROT_READ | PROT_WRITE) != 0)
                return nullptr;
            w.committed = need;
        }
        void *p = w.base + w.used;
        w.used += size;
        return p;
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

void *allocateObject(std::size_t size, std::size_t align)
{
    // Every QObject goes through here (patch 0005). If the arena cannot serve
    // it, the object's private could not be referenced, so:
    //  - strict mode: fail at startup, loudly, rather than at some later signal;
    //  - default:    ::operator new, counted, and QObjectRef refuses it later.
    void *p = allocate(size);
    if (p && align > Config::Granularity) {
        // The arena bump pointer is 16-byte aligned; a 32-byte-aligned class (or
        // an over-aligned derived class) needs its own slot.
        std::size_t slack = align - Config::Granularity;
        p = nullptr;                       // request a fresh aligned slice instead
        void *raw = allocate(size + slack);
        if (raw)
            p = reinterpret_cast<void *>(
                (reinterpret_cast<std::uintptr_t>(raw) + align - 1) & ~(align - 1));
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
    // No registration. If the object lives outside the arena it is not
    // representable anyway; the ref holds its address and we can only return
    // the address itself (the pre-V0 behaviour).
    if (reinterpret_cast<std::uintptr_t>(self) < (std::uintptr_t(1) << 32))
        return const_cast<QObjectData *>(reinterpret_cast<const QObjectData *>(self));
    return nullptr;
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
    const auto a = reinterpret_cast<std::uintptr_t>(ptr);
    for (int i = 0; i < g_windowCount; ++i) {
        const auto base = reinterpret_cast<std::uintptr_t>(g_windows[i].base);
        if (a >= base && a < base + g_windows[i].used)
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
