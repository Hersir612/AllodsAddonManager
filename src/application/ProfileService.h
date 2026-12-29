// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Database.h"

namespace aam::ProfileService {
using Selection = ProfileSelection;

struct Context {
    qint64 id = 0;
    QString root;
    QString backupRoot;
    bool automatic = false;
    TextEncoding encoding = TextEncoding::Cp1251;
};

[[nodiscard]] Result<Context> savePreferences(Database &db, SettingsBatch shared, const Database::ProfileEdit &edit);
[[nodiscard]] Result<Context> current(const Database &db);
[[nodiscard]] Result<Context> select(Database &db, const QString &path, Selection selection);
} // namespace aam::ProfileService
