// qtbase/src/corelib/kernel/q32vtable_p.h — 32-bit vtable offsets (step V1).
//
// A 32-bit vptr cannot be a drop-in replacement for the compiler's vptr: on
// x86-64 the Itanium ABI stores an 8-byte code address in the object and emits
// `mov (%rdi),%rax; call *(%rax)`. An offset needs a *different* call sequence:
//
//     movslq (%rdi), %rdx          ; the 32-bit vptr, sign-extended
//     call   *q32_vtableBase(,%rdx,8)
//
// which the compiler will not emit for a virtual call. V1 exists to measure
// whether a hand-rolled dispatch using exactly that sequence can match the
// compiler's, because that number decides whether the 8-byte QObject (V2) is
// worth building. bench/vtcalls models the loop; this header is the shape the
// real code would take.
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

#ifndef Q32VTABLE_P_H
#define Q32VTABLE_P_H

#include <QtCore/qglobal.h>

#include <cstdint>

QT_BEGIN_NAMESPACE

namespace QtObjectArena {

// A vtable offset: the address of a vtable minus the base below, as 32 bits.
// Signed, because multiple inheritance puts a secondary vtable *before* the
// primary one and the index has to be sign-extended.
struct VtableOffset
{
    int32_t v = 0;
};

static_assert(sizeof(VtableOffset) == 4, "a 32-bit vptr must be one word");
static_assert(alignof(VtableOffset) == 4);

// The base the offsets are relative to. A 4 GiB-aligned image (Qt32.md §27), so
// `base + offset` for a signed 32-bit offset is always representable.
Q_CORE_EXPORT extern uintptr_t q32_vtableBase;

Q_CORE_EXPORT void q32SetVtableBase(uintptr_t base) noexcept;

// What a vtable entry is: 8 bytes of code address. The *entries* stay 64-bit;
// only the vptr (a pointer to the table) becomes 4 bytes.
using VtEntry = void (*)(void *);

// One vtable. `entries` lives in the DSO's read-only data, aliased below 4 GiB
// if necessary (Qt32.md §27); `entries[0]` is the offset-to-top + RTTI pair in
// a real Itanium table, which is why slot numbers here start at 2.
struct Q32VTable
{
    VtEntry *entries;
};

// The one decode. Deliberately a function so a call site cannot silently keep a
// 64-bit copy of the ref (the failure mode that cost hours in V0).
Q_CORE_EXPORT VtEntry *q32VTable(const VtableOffset &off) noexcept;

// The call, in one place. `slot` is an index into the table; the first two words
// of an Itanium vtable are offset-to-top and typeinfo, so the first user virtual
// is slot 2.
template <typename R, typename T, typename... Args>
inline R q32CallVirtual(const T *obj, int slot, Args &&...args) noexcept
{
    VtEntry *const vt = q32VTable(*reinterpret_cast<const VtableOffset *>(obj));
    auto fn = reinterpret_cast<R (*)(void *, Args...)>(vt[slot]);
    return fn(const_cast<T *>(obj), static_cast<Args &&>(args)...);
}

} // namespace QtObjectArena

QT_END_NAMESPACE

#endif // Q32VTABLE_P_H
