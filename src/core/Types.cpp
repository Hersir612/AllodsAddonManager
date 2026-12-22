// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Types.h"

#include "core/FolderName.h"

#include <QJsonValue>
#include <QRegularExpression>

namespace aam {

QString sourceTypeName(SourceType t)
{
    switch (t) {
    case SourceType::GitHub:  return QStringLiteral("GitHub");
    case SourceType::GitLab:  return QStringLiteral("GitLab");
    case SourceType::Alloder: return QStringLiteral("alloder.ru");
    case SourceType::Unknown: break;
    }
    return QStringLiteral("Unknown");
}

SourceType sourceTypeFromString(const QString &s)
{
    if (s.compare(QLatin1String("GitHub"), Qt::CaseInsensitive) == 0)
        return SourceType::GitHub;
    if (s.compare(QLatin1String("GitLab"), Qt::CaseInsensitive) == 0)
        return SourceType::GitLab;
    if (s.compare(QLatin1String("Alloder"), Qt::CaseInsensitive) == 0
        || s.compare(QLatin1String("alloder.ru"), Qt::CaseInsensitive) == 0)
        return SourceType::Alloder;
    return SourceType::Unknown;
}

QString SourceRef::displayId() const
{
    switch (type) {
    case SourceType::GitHub:
        return owner + QLatin1Char('/') + repo;
    case SourceType::GitLab:
        return host + QLatin1Char('#') + projectId
            + (branch.isEmpty() ? QString() : (QLatin1Char(':') + branch));
    case SourceType::Alloder:
        return QStringLiteral("alloder#") + addonId;
    case SourceType::Unknown:
        break;
    }
    return QStringLiteral("(unknown)");
}

QJsonObject SourceRef::toJson() const
{
    QJsonObject o;
    o.insert(QStringLiteral("type"), sourceTypeName(type));
    const auto put = [&o](const QString &k, const QString &v) {
        if (!v.isEmpty())
            o.insert(k, v);
    };
    put(QStringLiteral("host"), host);
    put(QStringLiteral("owner"), owner);
    put(QStringLiteral("repo"), repo);
    put(QStringLiteral("projectId"), projectId);
    put(QStringLiteral("addonId"), addonId);
    put(QStringLiteral("branch"), branch);
    put(QStringLiteral("pathFilter"), pathFilter);
    put(QStringLiteral("assetPattern"), assetPattern);
    if (!dependencyBranches.isEmpty())
        o.insert(QStringLiteral("dependencyBranches"), toObject(dependencyBranches));
    return o;
}

Result<SourceRef> SourceRef::fromJson(const QJsonObject &o)
{
    const QJsonValue typeValue = o.value(QStringLiteral("type"));
    if (!typeValue.isString())
        return std::unexpected(Error::parse(QStringLiteral("source type must be a string")));
    const SourceType type = sourceTypeFromString(typeValue.toString());
    if (type == SourceType::Unknown)
        return std::unexpected(Error::parse(QStringLiteral("unknown source type")));

    SourceRef r;
    r.type = type;
    r.host = o.value(QStringLiteral("host")).toString();
    r.owner = o.value(QStringLiteral("owner")).toString();
    r.repo = o.value(QStringLiteral("repo")).toString();
    r.projectId = o.value(QStringLiteral("projectId")).toString();
    r.addonId = o.value(QStringLiteral("addonId")).toString();
    r.branch = o.value(QStringLiteral("branch")).toString();
    if (r.branch.size() > kMaxBranchNameLength)
        return std::unexpected(Error::parse(QStringLiteral("branch name is too long")));
    r.pathFilter = o.value(QStringLiteral("pathFilter")).toString();
    r.assetPattern = o.value(QStringLiteral("assetPattern")).toString();
    const auto branches = readStringMap(o.value(QStringLiteral("dependencyBranches")), kMaxDependencies);
    if (!branches)
        return std::unexpected(branches.error());
    for (const auto &[project, branch] : branches->asKeyValueRange()) {
        // The key is a repository path ("group/lib") and must stay one.
        if (!isSafeRelativePath(project) || branch.size() > kMaxBranchNameLength)
            return std::unexpected(Error::parse(QStringLiteral("invalid dependencyBranches")));
        r.dependencyBranches.insert(project, branch);
    }
    return r;
}

std::optional<AssetInfo> ReleaseInfo::pickArchive(const QString &pattern, TextEncoding encoding) const
{
    if (assets.isEmpty())
        return std::nullopt;

    const auto endsArchive = [](const QString &n) {
        return n.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)
            || n.endsWith(QLatin1String(".pak"), Qt::CaseInsensitive);
    };
    // An asset "name" is only a filename on GitHub/alloder. On GitLab it is the
    // release link's DISPLAY LABEL, which the maintainer can rename to anything
    // ("Архив аддона") while the URL keeps the real filename — so check the URL
    // path as well.
    const auto looksArchive = [&endsArchive](const AssetInfo &a) {
        return endsArchive(a.name) || endsArchive(a.url.path());
    };

    const QRegularExpression wildcard(QRegularExpression::wildcardToRegularExpression(pattern),
                                      QRegularExpression::CaseInsensitiveOption);
    // Some releases label the UTF-8 build, others label the Windows-1251 build.
    // Use the unlabelled archive before falling back to the opposite encoding.
    static const QRegularExpression utf8(QStringLiteral(R"((?:^|[^a-z0-9])utf[-_ ]?8(?![a-z0-9]))"),
                                         QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression cp1251(QStringLiteral(R"((?:^|[^a-z0-9])(?:cp|win|windows)[-_ ]?1251(?![a-z0-9]))"),
                                           QRegularExpression::CaseInsensitiveOption);
    const AssetInfo *best = nullptr;
    int bestRank = -1;
    for (const auto &a : assets) {
        if (!looksArchive(a))
            continue;
        const auto matches = [&a](const QRegularExpression &rx) {
            return rx.match(a.name).hasMatch() || rx.match(a.url.fileName()).hasMatch();
        };
        const bool preferred = matches(encoding == TextEncoding::Utf8 ? utf8 : cp1251);
        const bool opposite = matches(encoding == TextEncoding::Utf8 ? cp1251 : utf8);
        int rank = opposite ? 0 : 1;
        if (preferred) {
            rank = 2;
        }
        if (!pattern.isEmpty() && (matches(wildcard) || wildcard.match(a.url.path()).hasMatch()))
            rank += 3;
        if (rank > bestRank) {
            best = &a;
            bestRank = rank;
        }
    }
    if (best)
        return *best;
    return std::nullopt;
}

} // namespace aam
