// qtbase/src/corelib/kernel/q32vtable.cpp — the 32-bit vtable base and decode.

#include "q32vtable_p.h"

QT_BEGIN_NAMESPACE

namespace QtObjectArena {

uintptr_t q32_vtableBase = 0;

void q32SetVtableBase(uintptr_t base) noexcept
{
    // Offsets are signed 32-bit, so the base must be 4 GiB-aligned for
    // base + offset to stay inside one slot (Qt32.md §17).
    Q_ASSERT((base & 0xffffffffu) == 0);
    q32_vtableBase = base;
}

VtEntry *q32VTable(const VtableOffset &off) noexcept
{
    return reinterpret_cast<VtEntry *>(q32_vtableBase + static_cast<intptr_t>(off.v));
}

} // namespace QtObjectArena

QT_END_NAMESPACE
