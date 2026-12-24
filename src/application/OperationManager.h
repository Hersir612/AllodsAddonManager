// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <stop_token>

namespace aam {

// Reference-counted "an operation is running" flag, shared by the controller and
// its coordinators so a single global busy indicator reflects work from any of
// them. Emits busyChanged(true) on the first begin() and busyChanged(false) when
// the last concurrent operation ends.
class OperationManager : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    [[nodiscard]] bool isBusy() const noexcept { return m_active > 0; }

    [[nodiscard]] std::stop_token token() const { return m_stop.get_token(); }
    void cancel();
    void shutdown() { m_stop.request_stop(); }
    [[nodiscard]] bool mutating() const { return !m_keys.isEmpty(); }
    // A restore or an install without a known destination is exclusive.
    [[nodiscard]] bool acquire(const QStringList &keys, const QString &folder = {});
    void release(const QStringList &keys, const QString &folder = {});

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
    QSet<QString> m_keys;
    QSet<QString> m_folders;
    std::stop_source m_stop;
};

// RAII bracket for a busy operation. Lives in the coroutine's frame, so it spans
// suspension points and unwinds on every co_return path.
class BusyScope {
public:
    explicit BusyScope(OperationManager *t) : m_t(t) { m_t->begin(); }
    ~BusyScope() { if (m_t) m_t->end(); }
    BusyScope(const BusyScope &) = delete("brackets exactly one busy operation");
    BusyScope &operator=(const BusyScope &) = delete("brackets exactly one busy operation");
    BusyScope(BusyScope &&) = delete("brackets exactly one busy operation");
    BusyScope &operator=(BusyScope &&) = delete("brackets exactly one busy operation");

private:
    QPointer<OperationManager> m_t;
};

} // namespace aam
