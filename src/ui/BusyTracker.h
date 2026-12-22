// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QPointer>

namespace aam {

// Reference-counted "an operation is running" flag, shared by the controller and
// its coordinators so a single global busy indicator reflects work from any of
// them. Emits busyChanged(true) on the first begin() and busyChanged(false) when
// the last concurrent operation ends.
class BusyTracker : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    [[nodiscard]] bool isBusy() const noexcept { return m_active > 0; }

    void begin()
    {
        if (++m_active == 1)
            emit busyChanged(true);
    }
    void end()
    {
        if (--m_active == 0)
            emit busyChanged(false);
    }

signals:
    void busyChanged(bool busy);

private:
    int m_active = 0;
};

// RAII bracket for a busy operation. Lives in the coroutine's frame, so it spans
// suspension points and unwinds on every co_return path.
class BusyScope {
public:
    explicit BusyScope(BusyTracker *t) : m_t(t) { m_t->begin(); }
    ~BusyScope() { if (m_t) m_t->end(); }
    BusyScope(const BusyScope &) = delete("brackets exactly one busy operation");
    BusyScope &operator=(const BusyScope &) = delete("brackets exactly one busy operation");
    BusyScope(BusyScope &&) = delete("brackets exactly one busy operation");
    BusyScope &operator=(BusyScope &&) = delete("brackets exactly one busy operation");

private:
    QPointer<BusyTracker> m_t;
};

} // namespace aam
