// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Deployment.h"

#include "core/AddonDescParser.h"
#include "core/ArchiveIo.h"
#include "core/FolderName.h"
#include "core/FsUtil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QStringConverter>
#include <QXmlStreamReader>

#include <algorithm>

namespace aam {
using namespace Qt::StringLiterals;

QJsonObject toObject(const QMap<QString, QString> &values)
{
    QJsonObject object;
    for (const auto &[key, value] : values.asKeyValueRange())
        object.insert(key, value);
    return object;
}

Result<QMap<QString, QString>> readStringMap(const QJsonValue &value, const qsizetype maxEntries)
{
    QMap<QString, QString> values;
    if (value.isUndefined())
        return values;
    if (!value.isObject())
        return std::unexpected(Error::parse(QStringLiteral("expected a JSON object of strings")));
    const QJsonObject object = value.toObject();
    if (object.size() > maxEntries)
        return std::unexpected(Error::parse(QStringLiteral("too many entries")));
    for (const auto &[key, entry] : object.asKeyValueRange()) {
        if (key.isEmpty() || !entry.isString() || entry.toString().isEmpty())
            return std::unexpected(Error::parse(QStringLiteral("invalid entry")));
        values.insert(key.toString(), entry.toString());
    }
    return values;
}

bool validCommit(const QString &id)
{
    static const QRegularExpression hex(u"\\A[0-9a-f]{40}(?:[0-9a-f]{24})?\\z"_s);
    return hex.match(id).hasMatch();
}

namespace {
constexpr int kMaxPaths = 256;
constexpr int kMaxRules = 64;

enum class AllowEmpty { No, Yes };

[[nodiscard]] auto invalid(const QString &field)
{
    return std::unexpected(Error::parse(u"Invalid .aam.json field: "_s + field));
}

[[nodiscard]] Result<QStringList> paths(const QJsonValue &value, QStringView field, AllowEmpty allowEmpty)
{
    if (!value.isUndefined()
        && (!value.isArray() || (allowEmpty == AllowEmpty::No && value.toArray().isEmpty())
            || value.toArray().size() > kMaxPaths))
        return invalid(field.toString());
    QStringList result;
    for (const auto &entry : value.toArray()) {
        const auto path = entry.toString();
        if (!(field == u"exclude" && path == u"**/tests") && !isSafeRelativePath(path))
            return invalid(field.toString());
        if (result.contains(path, Qt::CaseInsensitive))
            return invalid(field.toString());
        result.append(path);
    }
    return result;
}

[[nodiscard]] bool under(const QString &path, const QString &prefix)
{
    return path == prefix || path.startsWith(prefix + u'/');
}

[[nodiscard]] Result<void> readDependencies(const QJsonObject &obj, DeploymentManifest &result)
{
    const auto deps = obj.value(u"dependencies");
    if ((!deps.isUndefined() && !deps.isArray()) || deps.toArray().size() > kMaxDependencies)
        return invalid(u"dependencies"_s);
    QSet<QString> projects;
    // Reserve all destinations across both dependency copies and generated resources.
    QSet<QString> outputs;
    for (const auto &file : result.generate.keys())
        outputs.insert(file.toCaseFolded());
    for (const auto &item : deps.toArray()) {
        const auto dep = item.toObject();
        const auto files = paths(dep.value(u"files"), u"files", AllowEmpty::No);
        const auto project = dep.value(u"project").toString();
        const auto pin = dep.value(u"commit").toString();
        const auto target = dep.value(u"destination").toString();
        if (!files || files->isEmpty() || !validCommit(pin) || !isSafeRelativePath(project)
            || !isSafeRelativePath(target) || projects.contains(project.toCaseFolded()))
            return invalid(u"dependency"_s);
        projects.insert(project.toCaseFolded());
        for (const auto &file : *files) {
            const auto key = (target + u'/' + file).toCaseFolded();
            if (outputs.contains(key))
                return invalid(key);
            outputs.insert(key);
        }
        result.dependencies.append({.project = project, .commit = pin, .destination = target, .files = *files});
    }
    return {};
}

[[nodiscard]] Result<void> readResources(const QJsonObject &obj, DeploymentManifest &result)
{
    QSet<QString> outputs;
    const auto generate = obj.value(u"generate");
    if ((!generate.isUndefined() && !generate.isArray()) || generate.toArray().size() > kMaxRules)
        return invalid(u"generate"_s);
    for (const auto &item : generate.toArray()) {
        const auto gen = item.toObject();
        const auto file = gen.value(u"file").toString();
        const auto encoding = gen.value(u"encoding").toString();
        const auto content = gen.value(u"content");
        if (!isSafeRelativePath(file) || !file.endsWith(u".txt") || !content.isString()
            || outputs.contains(file.toCaseFolded()))
            return invalid(u"generate.file / content"_s);
        outputs.insert(file.toCaseFolded());
        if (encoding == u"utf16le-bom") {
            QStringEncoder encoder(QStringConverter::Utf16LE, QStringConverter::Flag::WriteBom);
            result.generate.insert(file, encoder(content.toString()));
        } else if (encoding == u"utf8") {
            result.generate.insert(file, content.toString().toUtf8());
        } else {
            return invalid(u"generate.encoding"_s);
        }
    }
    return {};
}

[[nodiscard]] Result<void> readStamps(const QJsonObject &obj, DeploymentManifest &result)
{
    const auto stamp = obj.value(u"versionStamp");
    const auto manifest = stamp.toObject().value(u"manifest");
    const auto lua = stamp.toObject().value(u"lua");
    if ((!stamp.isUndefined() && !stamp.isObject()) || (!manifest.isUndefined() && !manifest.isBool())
        || (!lua.isUndefined() && !lua.isArray()) || lua.toArray().size() > kMaxRules)
        return invalid(u"versionStamp"_s);
    result.stampManifest = manifest.toBool();
    for (const auto &item : lua.toArray()) {
        const auto file = item.toObject().value(u"file").toString();
        const auto assignment = item.toObject().value(u"assignment").toString();
        static const QRegularExpression identifier(u"\\A(?:local )?[a-zA-Z_]\\w*(?:\\.\\w+)*\\z"_s);
        if (!isSafeRelativePath(file) || !file.endsWith(u".lua") || result.assignments.contains(file)
            || !identifier.match(assignment).hasMatch())
            return invalid(u"versionStamp.lua"_s);
        result.assignments.insert(file, assignment);
    }
    return {};
}

} // namespace

bool DeploymentManifest::includes(const QString &path) const
{
    if (path == u".aam.json")
        return false;
    for (const auto &prefix : exclude) {
        if (prefix == u"**/tests" ? path.split(u'/').contains(u"tests"_s) : under(path, prefix))
            return false;
    }
    return include.isEmpty() || std::ranges::any_of(include, [&](const auto &prefix) { return under(path, prefix); });
}

Result<DeploymentManifest> DeploymentManifest::parse(const QByteArray &json)
{
    if (json.size() > ArchiveIo::kMaxManifestBytes)
        return invalid(u"size"_s);
    const auto obj = QJsonDocument::fromJson(json).object();
    if (obj.value(u"schemaVersion").toInt() != 1)
        return invalid(u"schemaVersion"_s);
    DeploymentManifest result;
    result.name = obj.value(u"name").toString();
    result.addonDir = obj.value(u"addonDir").toString();
    if (!FolderName::parse(result.name) || (result.addonDir != u"." && !isSafeRelativePath(result.addonDir)))
        return invalid(u"name / addonDir"_s);
    const auto included = paths(obj.value(u"include"), u"include", AllowEmpty::No);
    const auto excluded = paths(obj.value(u"exclude"), u"exclude", AllowEmpty::Yes);
    if (!included || !excluded)
        return invalid(u"include / exclude"_s);
    result.include = *included;
    result.exclude = *excluded;
    if (!result.includes(QString(AddonDescParser::kManifestFileName)))
        return invalid(u"missing AddonDesc"_s);

    for (const auto parseFields : {readResources, readDependencies, readStamps})
        if (auto parsed = parseFields(obj, result); !parsed)
            return std::unexpected(parsed.error());
    return result;
}

namespace {
[[nodiscard]] Result<void> vendor(const Dependency &dep, const BranchStage &stage, ArchiveIo::ExtractBudget &budget)
{
    auto reader = ArchiveIo::openRead(stage.downloads.value(dep.project));
    if (!reader)
        return std::unexpected(reader.error());
    auto *archive = reader->get();
    QStringList missing = dep.files;
    struct archive_entry *entry = nullptr;
    for (int count = 0; ; ++count) {
        if (stage.token.stop_requested())
            return std::unexpected(Error::cancelled());
        const auto next = ArchiveIo::nextEntry(archive, entry);
        if (!next)
            return std::unexpected(next.error());
        if (!*next)
            break;
        if (count >= ArchiveIo::kMaxEntries)
            return std::unexpected(Error::parse(u"Too many dependency entries"_s));
        const auto name = ArchiveIo::entryName(entry);
        const auto file = name.section(u'/', 1);
        if (!dep.files.contains(file))
            continue;
        const auto path = stage.directory + u'/' + dep.destination + u'/' + file;
        if (!missing.removeOne(file) || archive_entry_filetype(entry) != AE_IFREG || QFileInfo::exists(path)
            || !QDir().mkpath(QFileInfo(path).absolutePath()))
            return std::unexpected(Error::io(u"Cannot install dependency file: "_s + file));
        if (auto written = ArchiveIo::extractEntry(archive, path, budget); !written)
            return written;
    }
    if (!missing.isEmpty())
        return std::unexpected(Error::parse(dep.project + u" missing "_s + missing.join(u", "_s)));
    return {};
}

[[nodiscard]] Result<QString> readText(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > ArchiveIo::kMaxManifestBytes)
        return std::unexpected(Error::io(u"Cannot read version file: "_s + path));
    const auto data = file.read(ArchiveIo::kMaxManifestBytes + 1);
    if (file.error() != QFileDevice::NoError || data.size() > ArchiveIo::kMaxManifestBytes || !data.isValidUtf8())
        return std::unexpected(Error::parse(u"Invalid UTF-8 version file: "_s + path));
    return QString::fromUtf8(data);
}

[[nodiscard]] Result<void> stampLua(const QString &path, const QString &version, const QRegularExpression &pattern)
{
    auto text = readText(path);
    if (!text)
        return std::unexpected(text.error());
    auto matches = pattern.globalMatch(*text);
    if (!matches.hasNext())
        return std::unexpected(Error::parse(u"Missing version assignment: "_s + path));
    const auto match = matches.next();
    if (matches.hasNext())
        return std::unexpected(Error::parse(u"Ambiguous version assignment: "_s + path));
    text->replace(match.capturedStart(1), match.capturedLength(1), version);
    return FsUtil::writeFileAtomic(path, text->toUtf8());
}

[[nodiscard]] Result<void> stampDescriptor(const QString &path, const QString &version)
{
    auto text = readText(path);
    if (!text)
        return std::unexpected(text.error());
    QXmlStreamReader xml(*text);
    QStringList stack;
    QList<std::pair<qsizetype, qsizetype>> spans;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement()) {
            stack.removeLast();
        } else if (xml.isStartElement()) {
            stack.append(xml.name().toString());
            if (stack != QStringList{u"UIAddon"_s, u"Version"_s}
                && stack != QStringList{u"UIAddon"_s, u"userAddonInfo"_s, u"version"_s})
                continue;
            const auto start = xml.characterOffset();
            xml.readElementText();
            const auto end = text->lastIndexOf(u'<', xml.characterOffset() - 1);
            if (end < start)
                return std::unexpected(Error::parse(u"Invalid version element"_s));
            spans.prepend({start, end - start});
            stack.removeLast();
        }
    }
    if (xml.hasError() || spans.isEmpty())
        return std::unexpected(Error::parse(u"Invalid version descriptor: "_s + path));
    for (const auto &[offset, size] : std::as_const(spans))
        text->replace(offset, size, version);
    return FsUtil::writeFileAtomic(path, text->toUtf8());
}

[[nodiscard]] Result<void> verifyScripts(const QString &descriptor, const BranchStage &stage)
{
    QFile file(descriptor);
    if (!file.open(QIODevice::ReadOnly))
        return std::unexpected(Error::io(file.errorString()));
    QXmlStreamReader xml(&file);
    bool scripts = false;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.name() == u"ScriptFileRefs")
            scripts = xml.isStartElement();
        if (!scripts || !xml.isStartElement() || xml.name() != u"Item")
            continue;
        const auto path = xml.attributes().value(u"href").toString().replace(u'\\', u'/');
        if (path.endsWith(u".lua", Qt::CaseInsensitive) && !path.startsWith(u'/')
            && (!isSafeRelativePath(path) || !QFileInfo(stage.directory + u'/' + path).isFile()))
            return std::unexpected(Error::parse(u"Missing or invalid script: "_s + path));
    }
    if (xml.hasError())
        return std::unexpected(Error::parse(xml.errorString()));
    return {};
}

[[nodiscard]] Result<void> finalizeBranch(const QString &descriptor, const BranchStage &stage, bool stamp)
{
    if (stamp) {
        if (auto stamped = stampDescriptor(descriptor, stage.version); !stamped)
            return stamped;
        if (AddonDescParser::parseFile(descriptor).version != stage.version)
            return std::unexpected(Error::parse(u"Version stamp failed"_s));
    }
    return verifyScripts(descriptor, stage);
}

[[nodiscard]] Result<void> assemble(const DeploymentManifest &config, const BranchStage &stage,
                                    const QString &descriptor)
{
    for (const auto &path : config.include)
        if (!QFileInfo::exists(stage.directory + u'/' + path))
            return std::unexpected(Error::parse(u"Missing required path: "_s + path));
    ArchiveIo::ExtractBudget budget;
    for (const auto &dep : config.dependencies)
        if (auto result = vendor(dep, stage, budget); !result)
            return result;
    for (const auto &[file, data] : config.generate.asKeyValueRange()) {
        const auto path = stage.directory + u'/' + file;
        if (!QDir().mkpath(QFileInfo(path).absolutePath()))
            return std::unexpected(Error::io(u"Cannot create directory for "_s + file));
        if (auto written = FsUtil::writeFileAtomic(path, data); !written)
            return written;
    }
    for (const auto &[file, key] : config.assignments.asKeyValueRange()) {
        const QRegularExpression pattern(uR"rx((?m)^[ \t]*%1[ \t]*=[ \t]*"([^"\r\n]*)")rx"_s.arg(QRegularExpression::escape(key)));
        if (auto stamped = stampLua(stage.directory + u'/' + file, stage.version, pattern); !stamped)
            return stamped;
    }
    return finalizeBranch(descriptor, stage, config.stampManifest);
}

} // namespace

Result<void> finishBranch(const DeploymentPlan &plan, const BranchStage &stage)
{
    const auto descriptor = stage.directory + u'/' + QString(AddonDescParser::kManifestFileName);
    const auto info = AddonDescParser::parseFile(descriptor);
    const bool meter = stage.name.compare(u"ModernDamageMeter", Qt::CaseInsensitive) == 0;
    if (meter && !plan.manifest)
        return std::unexpected(Error::parse(u"ModernDamageMeter requires .aam.json in the selected branch"_s));
    if (plan.manifest) {
        const auto &config = *plan.manifest;
        if (info.name != config.name)
            return std::unexpected(Error::parse(u"AddonDesc does not match .aam.json"_s));
        return assemble(config, stage, descriptor);
    }
    const bool legacy = stage.name == u"ModernUI" || stage.name == u"ModernBossMod"
        || stage.name == u"ModernScrollingBattleText";
    if (legacy) {
        const auto state = stage.directory + u"/Scripts/Core/State.lua"_s;
        const auto globals = stage.directory + u"/Scripts/Globals.lua"_s;
        static const QRegularExpression oldVersion(
            uR"rx((?m)^[ \t]*(?:Global\(\s*"ADDON_VERSION"\s*,\s*|(?:local VERSION|E\.VERSION)\s*=\s*)"([^"\r\n]*)")rx"_s);
        if (auto stamped = stampLua(QFileInfo::exists(state) ? state : globals, stage.version, oldVersion); !stamped)
            return stamped;
    }
    return finalizeBranch(descriptor, stage, legacy);
}

} // namespace aam
