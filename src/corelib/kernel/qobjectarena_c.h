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

// Defined in qobjectarena.cpp; declared here because d_func() consults it.
// (no arena-state query is exposed here: d_func() reaches the arena through
// QObjectRef::dptrIfArena(), so qobjectarena_c.h stays independent of it)

namespace QtObjectArena {

class QObjectRef
{
public:
    // Can this address be held in a ref? Testable without constructing anything,
    // so a caller can decide before it builds an object (a stack QObject, say).
    static bool isRepresentable(const QObject *self) noexcept
    {
        return (reinterpret_cast<std::uintptr_t>(self) >> 32) == 0;
    }

    // d_func() over a d-pointer: d_ptr is a ref, and its private is what
    // d_func() returns. Out of line like the other accessors, for the same
    // reason: an inline decode lets the optimiser keep a 64-bit copy across the
    // store. An ordinary d-pointer (an internal class of a QObject, or a d_ptr
    // inherited from a non-QObject base) is already its own private, which is
    // the pre-arena behaviour.
    static QObjectData *dptrOf(const QObjectRef &r) noexcept
    {
        return r.dptrIfArena();
    }

    // The plain cast for a d-pointer that is not a ref (an internal class of a
    // QObject, a d_ptr inherited from a non-QObject base, or the host tools'
    // copy of a Qt class): the d-pointer already is the private, which is the
    // pre-arena behaviour.
    static QObjectData *asPlain(const void *self) noexcept
    {
        return const_cast<QObjectData *>(static_cast<const QObjectData *>(self));
    }
    template <typename T> static QObjectData *dptrOf(const T &p) noexcept
    {
        // Type-eroded on purpose: the shapes (std::unique_ptr, QScopedPointer,
        // a raw pointer to a non-QObjectData private) are not convertible to
        // QObjectData*, and the value is returned to d_func() by its own cast.
        return asPlain(static_cast<const void *>(qGetPtrHelper(p)));
    }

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
    // qGetPtrHelper()->get() feeds d_func(), which wants the *private*. So get()
    // returns the private; object() returns the QObject.
    // get(): what qGetPtrHelper()->d_func() needs, i.e. the private.
    Q_CORE_EXPORT QObjectData *get() const noexcept;
    // object(): the QObject this ref names, i.e. the 32-bit value itself.
    Q_INLINE_TEMPLATE QObject *object() const noexcept
    {
        return reinterpret_cast<QObject *>(static_cast<std::uintptr_t>(m_ref));
    }
    // The QObject that owns this private. The ref only stores the QObject's
    // address, so for a caller-owned private (QThreadPrivate, ...) the object
    // is still reachable -- QObjectPrivate::q_func() goes through this.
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

    // For QObject's constructor: the ref names `self`. An address that a 32-bit
    // ref cannot represent is a hard error (see setFromRawCounted's definition):
    // there is no safe value to store, because a truncated address aliases an
    // arena object.
    Q_CORE_EXPORT void setFromRawCounted(const QObject *self) noexcept;

    // The bare 32-bit value. Used where a pointer's *identity* is all that is
    // needed and its width must match a field (the atomics in V4).
    std::uint32_t rawBits() const noexcept { return m_ref; }
    operator bool() const noexcept { return m_ref != 0; }

    // What a d-pointer has to return to d_func(): the *private*. For an arena
    // object that is the object's own address; a caller-owned private is found
    // by lookup. (get() is the QObject the ref names -- qGetPtrHelper calls it.)
    Q_CORE_EXPORT QObjectData *privData() const noexcept;

    // d_func()'s decode. With the arena on, d_ptr is a ref and its private is
    // what d_func() returns. With the arena off nothing was stored and d_ptr
    // stands where a plain d-pointer did, so d_func() gets the d-pointer itself
    // (pre-arena behaviour). Out of line on purpose: the decode must never be
    // inlined into a function that also stores to the ref, or the optimiser
    // keeps a 64-bit copy of the address across the store.
    Q_CORE_EXPORT QObjectData *dptrIfArena() const noexcept;

    // The same lookup for a raw QObject*: Q_DECLARE_PRIVATE expands in every
    // subclass' header, where the d-pointer's private is needed before any
    // QObjectRef method exists.
    Q_CORE_EXPORT static QObjectData *privateOf(const QObject *self) noexcept;
    Q_INLINE_TEMPLATE QObjectData *dptr() const noexcept { return privData(); }

    // `d_ptr->member` and moc's `QObject::d_ptr->metaObject` need this; it is
    // the same decode as dptr() and lives out of line for the same reason.
    Q_INLINE_TEMPLATE QObjectData *operator->() const noexcept { return privData(); }

    // A ref converts to QObjectData* (the private) for d_func(); the QObject it
    // names is object(). The conversion is deliberately not to QObject*, because
    // that made `d->parent == o` compare two different types.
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

// What Q_DECLARE_PRIVATE's d_func() resolves its d-pointer to: the private that
// belongs to the object the ref names (its own address for an arena object, the
// registered private for a caller-owned one). A d-pointer that is not a ref
// keeps its plain value.
#undef QT_OBJECT_ARENA_DPTR   // the plain-cast default from qtclasshelpermacros.h
#define QT_OBJECT_ARENA_DPTR(dptr) QtObjectArena::QObjectRef::dptrOf(dptr)

QT_END_NAMESPACE

#endif // QOBJECTARENA_C_H
