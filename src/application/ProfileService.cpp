// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/ProfileService.h"
#include "application/AddonEncoding.h"

#include <QDir>

namespace aam::ProfileService {
using namespace Qt::StringLiterals;

Result<Context> current(const Database &db)
{
    const auto settings = db.readSettings({u"addonsRoot"_s, u"backupRoot"_s, u"autoAddonEncoding"_s, u"cp1251"_s});
    if (!settings)
        return std::unexpected(settings.error());
    const bool automatic = settings->value(u"autoAddonEncoding"_s) == u"1";
    const auto manual = settings->value(u"cp1251"_s) == u"0" ? EncodingMode::Utf8 : EncodingMode::Cp1251;
    const auto encoding = automatic ? AddonEncoding::resolve(EncodingMode::Automatic, AddonEncoding::detect())
                                    : AddonEncoding::resolve(manual, {});
    return Context{.id = db.profileId(), .root = settings->value(u"addonsRoot"_s),
                   .backupRoot = settings->value(u"backupRoot"_s),
                   .automatic = automatic, .encoding = encoding,};
}

Result<Context> select(Database &db, const QString &path, Selection selection)
{
    if (path.trimmed().isEmpty())
        return std::unexpected(Error::io(u"The Addons folder is not set"_s));
    if (const auto selected = db.selectProfile(QDir(path).absolutePath(), selection); !selected)
        return std::unexpected(selected.error());
    return current(db);
}
} // namespace aam::ProfileService
