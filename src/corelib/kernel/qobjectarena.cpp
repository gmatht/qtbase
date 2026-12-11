// qtbase/src/corelib/kernel/qobjectarena.cpp — the arena behind QObjectRef.
//
// See qobjectarena_p.h for the scheme and PLAN.md §15 for the measurements.

#include "qobjectarena_p.h"

#include <QtCore/qglobal.h>
#include <QtCore/qtenvironmentvariables.h>

#include <cstring>

#if defined(Q_OS_UNIX)
#  include <sys/mman.h>
#  include <unistd.h>
#  include <errno.h>
#endif

QT_BEGIN_NAMESPACE

namespace QtObjectArena {

QObject *QObjectRef::get() const noexcept
{
    return reinterpret_cast<QObject *>(static_cast<std::uintptr_t>(m_ref));
}

QObjectData *QObjectRef::dptr() const noexcept
{
    return reinterpret_cast<QObjectData *>(static_cast<std::uintptr_t>(m_ref));
}

QObjectRef::operator QObjectData *() const noexcept
{
    return dptr();
}

QObjectData *QObjectRef::operator->() const noexcept
{
    return dptr();
}

void QObjectRef::setFromRaw(const QObjectData *o) noexcept
{
    // Above 4 GiB: no ref can represent it. Refuse loudly rather than truncate.
    const auto address = reinterpret_cast<std::uintptr_t>(o);
    if (Q_UNLIKELY((address >> 32) != 0)) {
        qFatal("QtObjectArena: object at %p is above 4 GiB and cannot be referenced; "
               "QT_OBJECT_ARENA must be off or the arena incomplete.", o);
    }
    m_ref = static_cast<std::uint32_t>(address);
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

const bool g_allocationHooked = false;

bool allocationActive()
{
    // Only true once patch 0005 has redirected QObject::operator new. Keeping
    // this separate from reserve() means we can reserve, measure, and still
    // have every allocation go to glibc if the allocator is not hooked up.
    return g_allocationHooked && g_windowCount > 0;
}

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
Usage usage() { Usage u{}; u.exhausted = -1; return u; }

#endif

} // namespace QtObjectArena

QT_END_NAMESPACE
