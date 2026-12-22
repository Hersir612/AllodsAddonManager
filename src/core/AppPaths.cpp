// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AppPaths.h"

#include <QCoreApplication>
#include <QDir>
#include <QStandardPaths>

namespace aam::AppPaths {

void identifyApplication()
{
    QCoreApplication::setOrganizationName(kAppName);
    QCoreApplication::setApplicationName(kAppName);
}

QString databaseFile()
{
    const QDir dir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));
    dir.mkpath(QStringLiteral(".")); // the database layer does not create directories
    return dir.filePath(QStringLiteral("addons.db"));
}

} // namespace aam::AppPaths
