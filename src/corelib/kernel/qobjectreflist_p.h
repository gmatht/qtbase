// qtbase/src/corelib/kernel/qobjectreflist_p.h — a QObject child list stored as
// 32-bit refs (step V3).
//
// QObjectData::children is a QList<QObject*> today: an 8-byte slot per child.
// This type stores 4-byte QtObjectArena::QObjectRef slots behind the same public
// face:
//
//     for (QObject *c : obj->children())        // iterates QObject*
//     obj->children().at(i) / [i] / size()      // reads QObject*
//     obj->children().isEmpty()
//
// The element *view* is QObject*; the storage is 4 bytes. That is the whole point
// of the type: the call sites keep their syntax, so V3 is a mechanical rewrite of
// the storage rather than a rewrite of every reader (Qt32.md §30.3).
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

#ifndef QOBJECTREFLIST_P_H
#define QOBJECTREFLIST_P_H

#include <QtCore/qlist.h>
#include <QtCore/qglobal.h>

#include "qobjectarena_p.h"

QT_BEGIN_NAMESPACE

class QObject;

namespace QtObjectArena {

// The storage type. Deliberately a bare struct with no ctors, so QList can hold
// it contiguously and `sizeof == 4` is load-bearing.
using QObjectRefSlot = QObjectRef;

/*!
    A list of QObject children held as 32-bit refs.

    The public surface mirrors the parts of QList<QObject*> that QObject and
    QtCore use. Conversion to QObject* happens on read (a zero-extending load),
    so a range-for yields QObject* and `at()` returns QObject*.
*/
class QObjectRefList
{
public:
    QObjectRefList() = default;
    QObjectRefList(const QObjectRefList &) = default;
    QObjectRefList &operator=(const QObjectRefList &) = default;

    // ---- size / emptiness -------------------------------------------------
    qsizetype size() const noexcept { return m_data.size(); }
    qsizetype count() const noexcept { return m_data.size(); }
    bool isEmpty() const noexcept { return m_data.isEmpty(); }
    void clear() { m_data.clear(); }
    bool empty() const noexcept { return m_data.isEmpty(); }

    // ---- element access ----------------------------------------------------
    QObject *at(qsizetype i) const { return m_data.at(i).object(); }
    QObject *operator[](qsizetype i) const { return m_data.at(i).object(); }
    QObject *first() const { return m_data.first().object(); }
    QObject *last() const { return m_data.last().object(); }

    // ---- mutation ----------------------------------------------------------
    void append(QObject *o) { m_data.append(QObjectRef::fromRaw(o)); }
    void push_back(QObject *o) { append(o); }
    void prepend(QObject *o) { m_data.prepend(QObjectRef::fromRaw(o)); }
    void insert(qsizetype i, QObject *o) { m_data.insert(i, QObjectRef::fromRaw(o)); }
    void removeAt(qsizetype i) { m_data.removeAt(i); }
    bool removeOne(QObject *o)
    {
        const qsizetype i = indexOf(o);
        if (i < 0)
            return false;
        m_data.removeAt(i);
        return true;
    }
    void removeAll(QObject *o)
    {
        for (qsizetype i = m_data.size(); i-- > 0;)
            if (m_data.at(i).object() == o)
                m_data.removeAt(i);
    }
    QObject *takeFirst()
    {
        if (m_data.isEmpty())
            return nullptr;
        QObject *o = m_data.first().object();
        m_data.removeFirst();
        return o;
    }

    // ---- search ------------------------------------------------------------
    qsizetype indexOf(QObject *o) const
    {
        for (qsizetype i = 0; i < m_data.size(); ++i)
            if (m_data.at(i).object() == o)
                return i;
        return -1;
    }
    bool contains(QObject *o) const { return indexOf(o) >= 0; }

    // ---- iteration ---------------------------------------------------------
    // A thin iterator over the 4-byte storage that yields QObject*. This is what
    // keeps `for (QObject *c : children())` compiling unchanged.
    class const_iterator
    {
    public:
        const_iterator() = default;
        explicit const_iterator(const QObjectRefSlot *p) : m_p(p) {}
        QObject *operator*() const { return m_p->object(); }
        const_iterator &operator++() { ++m_p; return *this; }
        const_iterator operator++(int) { const_iterator c = *this; ++m_p; return c; }
        bool operator==(const const_iterator &o) const { return m_p == o.m_p; }
        bool operator!=(const const_iterator &o) const { return m_p != o.m_p; }
    private:
        const QObjectRefSlot *m_p = nullptr;
    };
    using iterator = const_iterator;

    const_iterator begin() const { return const_iterator(m_data.constData()); }
    const_iterator end() const { return const_iterator(m_data.constData() + m_data.size()); }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }

    // Escape hatch for the few places that genuinely want the refs (the arena
    // does not; tests do).
    const QList<QObjectRefSlot> &refs() const noexcept { return m_data; }

private:
    QList<QObjectRefSlot> m_data;
};

static_assert(sizeof(QObjectRef) == 4, "a child slot must be 4 bytes");

} // namespace QtObjectArena

QT_END_NAMESPACE

#endif // QOBJECTREFLIST_P_H
