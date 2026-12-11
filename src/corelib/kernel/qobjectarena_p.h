// qtbase/src/corelib/kernel/qobjectarena_p.h — 32-bit-compressed QObject refs.
//
// Model and measurements: PLAN.md §15, bench/multiwin.c, bench/pack.cpp.
//
// The scheme, in one paragraph: every QObject is bump-allocated inside one of a
// few arena windows, each wholly below 4 GiB, so the absolute address of every
// QObject fits in a uint32. That single fact gives us the whole design --
//
//     ref    = (uint32_t)(uintptr_t)p        assert p < 4 GiB when allocating
//     decode = (QObject *)(uintptr_t)ref     zero-extend, one mov, no add
//
// -- no base register, no index bits, no escape tag, and no cost on dereference.
// The only machinery is in the allocator, which picks a window: one compare
// against the current window's cursor, and a wrap to the next when it is full.
//
// This file is deliberately independent of qobject.h: the ref type is defined
// here so it can be unit-tested without touching any object layout.

#ifndef QOBJECTARENA_P_H
#define QOBJECTARENA_P_H

//
// W A R N I N G
// -------------
//
// This file is not part of the Qt API. It exists purely as an implementation
// detail of QtCore and may change from version to version without notice, or
// even be removed.
//
// We mean it.
//

//
// W A R N I N G
// -------------
//
// This file is not part of the Qt API. It exists for the convenience of
// internal use only. It may change without notice.
//

#include <QtCore/qtypes.h>

#include <cstddef>
#include <cstdint>

QT_BEGIN_NAMESPACE

class QObject;

namespace QtObjectArena {

// QObjectRef is one 32-bit word holding an absolute address below 4 GiB. It
// lives in qobjectarena_c.h so qobject.h / qobjectdefs.h can include it without
// pulling in the arena's API.
#include "qobjectarena_c.h"

// Off unless asked for (QT_OBJECT_ARENA=0). The whole scheme is invisible
// until this is true.
//
// NOTE: for the qtbase build these definitions must be found before any
// translation unit can call them -- hence the .cpp is compiled into
// QtCore, not into a plugin.
bool enabled();

// Returns true once the windows are reserved *and* QObject::operator new is
// wired to this arena (patch 0005). Until then allocate() is never called.
bool allocationActive();

/* ------------------------------------------------------------------------ */
/* The arena                                                                 */
/* ------------------------------------------------------------------------ */

struct Config
{
    // Windows are reserved lazily and filled in order. Every window must lie
    // wholly below 4 GiB, or refs stop being representable.
    static constexpr std::size_t WindowSize = std::size_t(1) << 30;   // 1 GiB
    static constexpr int MaxWindows = 3;                              // 3 GiB < 4 GiB
    static constexpr std::size_t Granularity = 16;                    // alignment
};

// Reserve every window we can claim below 4 GiB. Returns the number reserved.
// Safe to call more than once; later calls are no-ops.
int reserve();

// Release the windows. Only on QCoreApplication destruction, after every
// QObject is gone.
void release();

// Bump-allocate `size` bytes (16-byte granularity) from the current window,
// moving to the next window when it is full. Returns nullptr when every window
// is exhausted -- the caller then falls back to ::operator new.
void *allocate(std::size_t size);

// Set by patch 0005 when QObject::operator new is redirected to allocate().
// Lives in the namespace so a test can flip it; the shipped build reads false
// until that patch lands.
extern const bool g_allocationHooked;

// Free space, for tests and for the exhaustion path. `exhausted` is the first
// window that cannot fit a further request.
struct Usage { std::size_t committed, capacity; int exhausted; };
Usage usage();

} // namespace QtObjectArena

QT_END_NAMESPACE

#endif // QOBJECTARENA_P_H
