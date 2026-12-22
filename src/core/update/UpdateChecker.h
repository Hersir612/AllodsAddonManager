// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/Http.h"
#include "core/Types.h"

#include <QCoro/QCoroTask>
#include <QObject>
#include <QString>

#include <expected>
#include <optional>
#include <stop_token>

class QTimer;

namespace aam {

class ISourceProvider;
struct UpdateContents;

// Self-update for the addon manager itself — the Telegram Desktop mechanism ported
// to this codebase. GitLab is primary, with GitHub Releases as a backup. It
// reads the latest release, and if a newer version exists, downloads the signed
// `.aamupd` package, verifies it against the embedded Ed25519 key, and stages the
// new files. Applying the staged update (swap + relaunch) is a separate, platform
// specific step (Windows: a helper exe; see UpdateLauncher).
//
// Nothing is ever applied automatically: a verified, staged update surfaces as
// ReadyToApply and waits for the user to restart.
class UpdateChecker : public QObject {
    Q_OBJECT
public:
    enum class State { Idle, Checking, UpToDate, Downloading, ReadyToApply, Failed };
    Q_ENUM(State)

    // `provider` is the (already-resolved) source provider that understands the
    // self-repo `repoInput` (a URL or the `gitlab:host/path` shorthand). Injecting
    // the provider keeps core/ free of any dependency on providers/.
    // `currentVersion` is the version of the running build.
    explicit UpdateChecker(IHttpClient &http, ISourceProvider &provider,
                           QString repoInput, QString currentVersion, QObject *parent = nullptr);

    [[nodiscard]] State state() const { return m_state; }
    [[nodiscard]] bool isBusy() const noexcept;
    [[nodiscard]] const QString &availableVersion() const noexcept { return m_availableVersion; }

    // Persisted auto-update preference (QSettings). Default: enabled.
    [[nodiscard]] static bool autoUpdateEnabled();
    void setAutoUpdateEnabled(bool on);

    // True when a verified update is staged in updates/ready and is newer than the
    // running build — call this once at startup to surface a pending update from a
    // previous session.
    [[nodiscard]] bool hasStagedUpdate() const;
    [[nodiscard]] static QString stagedVersion();

    // Absolute path of the staged-update directory (updates/ready).
    static QString stagedDir();

    // Pick the signed package asset out of a release. Public (and static) so the
    // test suite can pin the selection rules — getting this wrong breaks
    // auto-update for every already-shipped client, which no later release can fix.
    [[nodiscard]] static std::optional<AssetInfo> pickPackage(const ReleaseInfo &rel);

    // Apply the staged update now: hand off to the helper (swap + relaunch) and
    // quit. An error if nothing is staged or the helper could not be started.
    [[nodiscard]] Result<void> applyStagedUpdate() const;

public slots:
    // User-initiated or scheduled check. If a newer release is found it is
    // downloaded + verified + staged, ending in ReadyToApply (or UpToDate/Failed).
    void checkNow();

    // Arm the randomized background timer (tdesktop cadence: ~8–16h). Honors the
    // auto-update preference; a disabled preference makes this a no-op.
    void startAuto();

    void cancel();
    void stopForShutdown();

signals:
    void stateChanged(UpdateChecker::State state);
    void updateAvailable(const QString &version); // newer release found, before download
    void progress(qint64 received, qint64 total);
    void upToDate();
    void readyToApply(const QString &version);    // staged + verified, restart to apply
    void failed(const Error &error);

private:
    QCoro::Task<void> run(std::stop_token token);
    [[nodiscard]] QCoro::Task<Result<void>> download(HttpRequest request, QString version, std::stop_token token);
    void setState(State s);
    void fail(const Error &error);
    void scheduleNext();
    void finishCheck();

    // Write the verified package contents into a fresh updates/ready directory,
    // writing the version marker file last so a crash mid-write leaves no marker.
    [[nodiscard]] static Result<void> writeStaged(const UpdateContents &contents);

    IHttpClient &m_http;
    ISourceProvider &m_provider;
    QString m_repoInput;
    QString m_currentVersion;
    State m_state = State::Idle;
    QString m_availableVersion;
    QTimer *m_timer = nullptr;
    std::stop_source m_stop;
};

} // namespace aam
