// qtbase/src/corelib/kernel/qobjectarena_c.h — the 32-bit QObject ref.
//
// Split out of qobjectarena_p.h so that private headers (qobject.h,
// qobjectdefs.h) can include it without pulling in the arena's API, and so
// syncqt sees a private header where QtCore code needs one.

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

#ifndef QOBJECTARENA_C_H
#define QOBJECTARENA_C_H

#include <QtCore/qtypes.h>

#include <cstddef>
#include <cstdint>

QT_BEGIN_NAMESPACE

class QObject;
class QObjectData;

namespace QtObjectArena {

class QObjectRef
{
public:
    QObjectRef() = default;
    QObjectRef(std::nullptr_t) noexcept {}
    // The one constructor that actually stores: a full-width integer, so an
    // address above 4 GiB is a narrowing error rather than a silent truncation.
    Q_INLINE_TEMPLATE QObjectRef(std::uintptr_t address) noexcept
        : m_ref(static_cast<std::uint32_t>(address))
    {
        Q_ASSERT((address >> 32) == 0);
    }
    // Deliberately not implicit from QObject*: a silent truncation is the one
    // failure this scheme must never have, so conversions go through fromRaw().

    // Takes void* so both QObject* and QObjectData* convert without needing a
    // complete type here.
    // Not noexcept: a narrowing conversion in the initialiser below is a hard
    // error, and that is the check we want. (Passing a QObjectData* would
    // truncate silently here -- see the deleted QObject* constructor; callers
    // that know the address is below 4 GiB cast through QObject* first.)
    // Out of line, and therefore not inlinable. That is the point: when these
    // were inline templates, a call site in a TU where QObject is incomplete
    // still compiled, and GCC silently truncated the address to 32 bits
    // (writing 0x5556c180 for 0x55555556c180). An out-of-line call is forced
    // through a complete QObject and a real 64-bit argument.
    static Q_CORE_EXPORT QObjectRef fromRaw(const QObjectData *o) noexcept;

    // The ref stores the private object's address. When the caller has a
    // QObject* (a parent, or `this`), the private sits at the QObject's address
    // only for objects created as `new QObjectPrivate` -- which is the case
    // patch 0005 guarantees.
    static Q_CORE_EXPORT QObjectRef fromRaw(const QObject *o) noexcept;

    // Q_DECLARE_PRIVATE's qGetPtrHelper() looks for a noexcept get().
    //
    // get(), dptr() and operator-> are deliberately OUT OF LINE. GCC at -O3
    // keeps them as real calls, which is what pins the ref to 32 bits: an
    // inline form let the optimiser keep a 64-bit copy across the store and
    // `d_ptr->q_ptr = this` then wrote the *parent* slot instead. The cost is
    // a call per d() in an unoptimised path; an optimised one calls once.
    Q_CORE_EXPORT QObject *get() const noexcept;
    // Implicit conversion both ways keeps existing `parent = p` / `if (parent)`
    // / `QObject *q = d->parent` code working while the field stays 4 bytes.
    Q_CORE_EXPORT QObjectRef &operator=(QObject *p) noexcept;

    // The setter the constructor uses: one instruction pair (mov edi -> [rax+8])
    // in the callers, which is the whole point of a 32-bit ref.
    // Inline, and deliberately so: this is the hot path in every QObject
    // constructor. It writes the low 32 bits of the address; a caller passes a
    // full 64-bit pointer, so the narrowing is explicit here and nowhere else.
    // Out of line: an inline form made GCC keep the ref in 64-bit form across
    // the store, and `d_ptr->q_ptr` then wrote the *parent* slot. See the
    // comment on get()/dptr() below.
    Q_CORE_EXPORT void setFromRaw(const QObjectData *o) noexcept;
    operator bool() const noexcept { return m_ref != 0; }

    Q_CORE_EXPORT QObjectData *dptr() const noexcept;
    // `d_ptr->member` and moc's `QObject::d_ptr->metaObject` need this; it is
    // the same decode as dptr() and lives out of line for the same reason.
    Q_CORE_EXPORT QObjectData *operator->() const noexcept;

    // The 32-bit ref converts to the 32-bit *pointer* QObjectData*, never to
    // QObject*: a ref holds a private object's address. Callers that need the
    // QObject use .get(). (An implicit QObject* conversion made `d->parent == o`
    // compare through two different types, and GCC silently used the integer
    // value of the ref instead of decoding it.)
    Q_CORE_EXPORT operator QObjectData *() const noexcept;
    operator const QObjectData *() const noexcept { return dptr(); }
    std::uint32_t debugRef() const noexcept { return m_ref; }
    bool operator==(std::nullptr_t) const noexcept { return m_ref == 0; }
    bool operator!=(std::nullptr_t) const noexcept { return m_ref != 0; }

private:
    std::uint32_t m_ref = 0;
};

static_assert(sizeof(QObjectRef) == 4, "QObjectRef must be exactly one word");
static_assert(alignof(QObjectRef) == 4, "QObjectRef must be 4-byte aligned");

} // namespace QtObjectArena


QT_END_NAMESPACE

#endif // QOBJECTARENA_C_H
