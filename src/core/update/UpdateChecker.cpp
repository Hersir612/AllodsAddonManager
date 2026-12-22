// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/update/UpdateChecker.h"

#include "core/ISourceProvider.h"
#include "core/Version.h"
#include "core/update/UpdateLauncher.h"
#include "core/update/UpdatePackage.h"

#include <QCoreApplication>
#include <QCoro/QCoroTask>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QScopeGuard>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <numeric>

namespace aam {

namespace {

constexpr auto kAutoUpdateKey = "updates/autoUpdate";
constexpr auto kLastCheckKey = "updates/lastCheck";
constexpr auto kReadyMarker = ".aam-ready";

// tdesktop cadence: a randomized 8–16h between background checks.
constexpr int kConstDelaySecs = 8 * 3600;
constexpr int kRandDelaySecs = 8 * 3600;

QString updatesBase()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
        .filePath(QStringLiteral("updates"));
}

enum class Feed { GitLab, GitHub };

[[nodiscard]] HttpRequest anonymousRequest(const QUrl &url)
{
    HttpRequest req;
    req.url = url;
    req.setHeader("User-Agent", "AllodsAddonManager");
    return req;
}

// The addon catalog deliberately filters out releases without a ZIP or PAK.
// Fetch the public application release independently of catalog caches and tokens.
[[nodiscard]] QCoro::Task<Result<ReleaseInfo>> mirrorRelease(IHttpClient *http, std::stop_token token)
{
    using namespace Qt::StringLiterals;
    auto req = anonymousRequest(QUrl(u"https://api.github.com/repos/Hersir612/AllodsAddonManager/releases/latest"_s));
    constexpr qint64 kReleaseLimit = 2LL * 1024 * 1024; // one release, including its notes
    req.maxResponseBytes = kReleaseLimit;
    const auto res = co_await http->get(req, token);
    if (!res)
        co_return std::unexpected(res.error());
    if (!res->ok())
        co_return std::unexpected(Error::http(res->status, u"GitHub HTTP %1"_s.arg(res->status)));

    const auto obj = QJsonDocument::fromJson(res->body).object();
    if (obj.value(u"draft"_s).toBool() || obj.value(u"prerelease"_s).toBool())
        co_return std::unexpected(Error::parse(QStringLiteral("Invalid release metadata")));
    ReleaseInfo release;
    release.version = obj.value(u"tag_name"_s).toString();
    for (const auto &item : obj.value(u"assets"_s).toArray()) {
        const auto asset = item.toObject();
        release.assets.append({.name = asset.value(u"name"_s).toString(),
                               .url = QUrl(asset.value(u"browser_download_url"_s).toString()),});
    }
    co_return release;
}

[[nodiscard]] QUrl packageUrl(Feed feed, const QString &version)
{
    using namespace Qt::StringLiterals;
    const auto base = feed == Feed::GitLab
        ? u"https://gitlab.timurlyashev.su/api/v4/projects/31/packages/generic/allods-addon-manager/%1/"_s
        : u"https://github.com/Hersir612/AllodsAddonManager/releases/download/v%1/"_s;
    return QUrl((base + u"allods-addon-manager-%1-windows-x64.aamupd"_s).arg(version));
}

[[nodiscard]] Result<UpdateContents> readPackage(const QString &path, const QString &version)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::unexpected(Error::io(file.errorString()));
    if (file.size() > UpdatePackage::kMaxPackageBytes)
        return std::unexpected(Error::integrity(QStringLiteral("Update package is too large")));
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError)
        return std::unexpected(Error::io(file.errorString()));
    auto contents = UpdatePackage::verifyAndUnpack(bytes);
    if (contents && contents->appVersion != version)
        return std::unexpected(Error::integrity(QStringLiteral("Update package version mismatch")));
    return contents;
}

} // namespace

// Pick the signed package asset (.aamupd), preferring a platform-tagged one.
//
// Matched against the asset URL as well as its name — never the name alone. On
// GitLab an asset "name" is the link's DISPLAY LABEL, which the release UI lets
// you rewrite to arbitrary text ("Пакет автообновления") while the URL keeps the
// real filename. Keying off the label means one rename in the web UI silently
// stops every shipped client from finding its update — a break no later release
// can repair, because the old clients are the ones that can't see it. (Exactly
// this happened to the sibling AOUIEditor project at 0.14.0/0.15.0.)
std::optional<AssetInfo> UpdateChecker::pickPackage(const ReleaseInfo &rel)
{
    // How sure we are that a package is the Windows x64 one, the only platform
    // that can apply an update. Judged on whole words: "darwin" is not "win", and
    // a Linux package is x64 too.
    enum class Fit { Unknown, X64, Windows };
    const auto fitOf = [](const QString &probe) {
        const static QRegularExpression separators(QStringLiteral("[^a-z0-9]+"));
        const QStringList words = probe.split(separators, Qt::SkipEmptyParts);
        const auto has = [&words](std::initializer_list<QLatin1StringView> any) {
            return std::ranges::any_of(any, [&words](QLatin1StringView w) { return words.contains(w); });
        };
        using namespace Qt::StringLiterals;
        if (has({"win"_L1, "windows"_L1, "win32"_L1, "win64"_L1}))
            return Fit::Windows;
        if (has({"x64"_L1}) && !has({"linux"_L1, "darwin"_L1, "macos"_L1, "mac"_L1, "osx"_L1}))
            return Fit::X64;
        return Fit::Unknown;
    };

    std::optional<AssetInfo> best;
    Fit bestFit = Fit::Unknown;
    for (const auto &a : rel.assets) {
        // The platform is read off the file name only (label + last URL segment),
        // so a host or project path that happens to contain "win" says nothing.
        const QString probe = (a.name + QLatin1Char(' ') + a.url.fileName()).toLower();
        if (!probe.contains(QLatin1String(".aamupd")))
            continue;
        const Fit fit = fitOf(probe);
        if (!best || fit > bestFit) {
            best = a;
            bestFit = fit;
        }
    }
    return best;
}

UpdateChecker::UpdateChecker(IHttpClient &http, ISourceProvider &provider, QString repoInput,
                             QString currentVersion, QObject *parent)
    : QObject(parent)
    , m_http(http)
    , m_provider(provider)
    , m_repoInput(std::move(repoInput))
    , m_currentVersion(std::move(currentVersion))
{
}

QString UpdateChecker::stagedDir()
{
    return QDir(updatesBase()).filePath(QStringLiteral("ready"));
}

Result<void> UpdateChecker::applyStagedUpdate() const
{
    if (!hasStagedUpdate())
        return std::unexpected(Error::notFound(QStringLiteral("no update is staged")));
    const QString installDir = QCoreApplication::applicationDirPath();
    const QString exeName = QFileInfo(QCoreApplication::applicationFilePath()).fileName();
    return launchUpdaterAndQuit({.stagedDir = stagedDir(),
                                 .installDir = installDir,
                                 .exeName = exeName,
                                 .version = stagedVersion(),});
}

bool UpdateChecker::autoUpdateEnabled()
{
    return QSettings().value(QLatin1String(kAutoUpdateKey), true).toBool();
}

void UpdateChecker::setAutoUpdateEnabled(bool on)
{
    QSettings().setValue(QLatin1String(kAutoUpdateKey), on);
    if (!on && m_timer)
        m_timer->stop();
    // A previous check leaves the state at UpToDate or Failed. Both need
    // the same background cadence as Idle when the preference is re-enabled.
    if (on && m_state != State::ReadyToApply)
        startAuto();
}

QString UpdateChecker::stagedVersion()
{
    QFile f(QDir(stagedDir()).filePath(QLatin1String(kReadyMarker)));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll()).trimmed();
}

bool UpdateChecker::hasStagedUpdate() const
{
    const QString v = stagedVersion();
    if (v.isEmpty())
        return false;
    return Version(v).compare(Version(m_currentVersion)) == std::partial_ordering::greater;
}

void UpdateChecker::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged(s);
}

void UpdateChecker::fail(const Error &error)
{
    setState(State::Failed);
    emit failed(error);
    scheduleNext(); // a transient failure retries on the normal background cadence
}

void UpdateChecker::cancel()
{
    m_stop.request_stop();
    m_stop = std::stop_source();
}

void UpdateChecker::stopForShutdown()
{
    if (m_timer)
        m_timer->stop();
    m_stop.request_stop();
}

bool UpdateChecker::isBusy() const noexcept
{
    return m_state == State::Checking || m_state == State::Downloading;
}

void UpdateChecker::checkNow()
{
    if (isBusy() || m_stop.stop_requested())
        return;
    QCoro::connect(run(m_stop.get_token()), this, [] {});
}

void UpdateChecker::startAuto()
{
    if (!autoUpdateEnabled())
        return;
    if (!m_timer) {
        m_timer = new QTimer(this);
        m_timer->setSingleShot(true);
        connect(m_timer, &QTimer::timeout, this, &UpdateChecker::checkNow);
    }
    scheduleNext();
}

void UpdateChecker::scheduleNext()
{
    if (!m_timer || m_stop.stop_requested() || !autoUpdateEnabled())
        return;
    // `last` is read back from the settings file and may be anything; saturate
    // rather than overflow, then treat an implausible answer as "overdue".
    const qint64 last = QSettings().value(QLatin1String(kLastCheckKey), 0).toLongLong();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const int interval = kConstDelaySecs + QRandomGenerator::global()->bounded(kRandDelaySecs);
    qint64 dueInSecs = std::saturating_sub(std::saturating_add(last, qint64{interval}), now);
    if (dueInSecs < 0 || dueInSecs > kConstDelaySecs + kRandDelaySecs)
        dueInSecs = 5; // overdue (or a tampered clock) → check shortly after launch
    // dueInSecs is now within [0, 16 h], far below what a millisecond timer holds.
    m_timer->start(std::chrono::seconds(dueInSecs));
}

QCoro::Task<Result<void>> UpdateChecker::download(HttpRequest request, QString version, std::stop_token token)
{
    const QPointer<UpdateChecker> self(this);
    m_availableVersion = version;
    emit updateAvailable(version);
    if (!self || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    setState(State::Downloading);
    if (!self || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!QDir().mkpath(updatesBase()))
        co_return std::unexpected(Error::io(QStringLiteral("Cannot create the update directory")));
    const QString part = QDir(updatesBase()).filePath(QStringLiteral("download.part"));
    const auto cleanup = qScopeGuard([&part] { QFile::remove(part); });
    const auto res = co_await m_http.download(
        std::move(request), part,
        [self](qint64 received, qint64 total) {
            if (self)
                emit self->progress(received, total);
        }, token);
    if (!self || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!res)
        co_return std::unexpected(res.error());
    if (!res->ok())
        co_return std::unexpected(Error::http(res->status, QStringLiteral("Download failed (HTTP %1)").arg(res->status)));

    const auto contents = readPackage(part, version);
    if (!contents)
        co_return std::unexpected(contents.error());
    co_return writeStaged(*contents);
}

namespace {

struct Candidate {
    QString version;
    QUrl url;
};

// An empty candidate is an authoritative "up to date". A mirror may be
// newer than the primary but must never hide an already announced update.
[[nodiscard]] Result<std::optional<Candidate>> selectUpdate(
    Feed feed, Result<ReleaseInfo> release, const Version &installed, std::optional<Version> &minimum)
{
    static const QRegularExpression stable(QStringLiteral(R"(^v[0-9]{1,9}\.[0-9]{1,9}\.[0-9]{1,9}\z)"));
    if (!release)
        return std::unexpected(release.error());
    if (!stable.match(release->version).hasMatch())
        return std::unexpected(Error::parse(QStringLiteral("Invalid release metadata")));
    const QString version = release->version.mid(1);
    const Version offered(version);
    if (minimum && offered.compare(*minimum) == std::partial_ordering::less)
        return std::unexpected(Error::notFound(QStringLiteral("Mirror is behind GitLab")));
    if (offered.compare(installed) != std::partial_ordering::greater)
        return std::nullopt;

    minimum = offered;
    const auto expected = packageUrl(feed, version);
    release->assets.removeIf([&expected](const AssetInfo &a) { return a.url != expected; });
    if (!UpdateChecker::pickPackage(*release))
        return std::unexpected(Error::notFound(QStringLiteral("Missing Windows update")));
    return Candidate{.version = version, .url = expected};
}

[[nodiscard]] bool retryDownload(Feed feed, Error::Kind kind)
{
    return feed == Feed::GitLab && (kind == Error::Kind::Network || kind == Error::Kind::Http);
}

} // namespace

void UpdateChecker::finishCheck()
{
    if (hasStagedUpdate()) {
        setState(State::ReadyToApply);
        return;
    }
    setState(State::UpToDate);
    emit upToDate();
    scheduleNext();
}

QCoro::Task<void> UpdateChecker::run(std::stop_token token)
{
    const QPointer<UpdateChecker> self(this);
    const auto ref = m_provider.parseRef(m_repoInput);
    if (!ref) {
        fail(ref.error());
        co_return;
    }
    QSettings().setValue(QLatin1String(kLastCheckKey), QDateTime::currentSecsSinceEpoch());
    const Version installed(hasStagedUpdate() ? stagedVersion() : m_currentVersion);
    const auto stopped = [&self, &token] { return !self || token.stop_requested(); };
    std::optional<Version> minimum;
    for (const auto feed : {Feed::GitLab, Feed::GitHub}) {
        setState(State::Checking);
        if (stopped())
            break;
        const bool primary = feed == Feed::GitLab;
        auto task = primary ? m_provider.fetchLatest(*ref, token) : mirrorRelease(&m_http, token);
        auto release = co_await task;
        if (stopped())
            break;
        const auto candidate = selectUpdate(feed, std::move(release), installed, minimum);
        if (!candidate) {
            if (primary)
                continue;
            fail(candidate.error());
            co_return;
        }
        if (!*candidate) {
            finishCheck();
            co_return;
        }
        const auto &update = **candidate;
        const auto result = co_await download(anonymousRequest(update.url), update.version, token);
        if (stopped())
            break;
        if (result) {
            setState(State::ReadyToApply);
            emit readyToApply(update.version);
            co_return;
        }
        if (!retryDownload(feed, result.error().kind)) {
            fail(result.error());
            co_return;
        }
    }
    if (self) {
        setState(State::Idle);
        scheduleNext();
    }
}

Result<void> UpdateChecker::writeStaged(const UpdateContents &contents)
{
    const QString dir = stagedDir();
    QDir d(dir);
    // Files left over from an earlier staged version would be applied together
    // with this one under the new marker.
    if (d.exists() && !d.removeRecursively())
        return std::unexpected(Error::io(QStringLiteral("cannot clear the previous staged update")));
    if (!QDir().mkpath(dir))
        return std::unexpected(Error::io(QStringLiteral("cannot create staging dir")));

    for (const auto &f : contents.files) {
        // f.path was validated when the package was unpacked (isSafeRelativePath).
        const QString dest = d.filePath(f.path);
        if (!QDir().mkpath(QFileInfo(dest).absolutePath())) {
            d.removeRecursively();
            return std::unexpected(Error::io(QStringLiteral("mkpath failed for %1").arg(f.path)));
        }
        // Checked for a short write AND flushed, like the marker below: QFile
        // buffers, so a full disk shows up at flush time. A file lost here with
        // the marker still written would be applied as a complete update.
        QFile out(dest);
        if (!out.open(QIODevice::WriteOnly) || out.write(f.data) != f.data.size() || !out.flush()) {
            d.removeRecursively();
            return std::unexpected(Error::io(QStringLiteral("write failed for %1").arg(f.path)));
        }
    }

    // Marker LAST: its presence means the staged tree is complete. The write must
    // be checked for a SHORT write, not just a negative return — a truncated or
    // empty marker reads back as "no staged version", so the update would be
    // silently forgotten while writeStaged() reported success. Flush explicitly:
    // QFile buffers, so a full disk surfaces at flush time, not at write time.
    const QByteArray version = contents.appVersion.toUtf8();
    QFile marker(d.filePath(QLatin1String(kReadyMarker)));
    if (!marker.open(QIODevice::WriteOnly) || marker.write(version) != version.size()
        || !marker.flush()) {
        d.removeRecursively();
        return std::unexpected(Error::io(QStringLiteral("cannot write ready marker")));
    }
    return {};
}

} // namespace aam
