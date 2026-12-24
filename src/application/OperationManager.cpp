// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/OperationManager.h"

#include <algorithm>

namespace aam {
void OperationManager::cancel()
{
    shutdown();
    m_stop = std::stop_source();
}

bool OperationManager::acquire(const QStringList &keys, const QString &folder)
{
    if (keys.isEmpty() || (folder.isEmpty() && mutating()) || m_folders.contains(QString())
        || m_folders.contains(folder)
        || std::ranges::any_of(keys, [this](const QString &key) { return m_keys.contains(key); }))
        return false;
    m_folders.insert(folder);
    for (const auto &key : keys)
        m_keys.insert(key);
    return true;
}

void OperationManager::release(const QStringList &keys, const QString &folder)
{
    for (const auto &key : keys)
        m_keys.remove(key);
    m_folders.remove(folder);
}
} // namespace aam
