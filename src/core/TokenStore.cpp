// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/TokenStore.h"

#include "core/FsUtil.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#ifdef AAM_HAVE_QTKEYCHAIN
#include <qt6keychain/keychain.h>
#endif

namespace aam {

namespace {
#ifdef AAM_HAVE_QTKEYCHAIN
constexpr QLatin1StringView kService("allods-addon-manager");

// QtKeychain jobs are async; we drive them with a local event loop so the
// TokenStore interface stays synchronous. On a host without a secret service
// the job finishes quickly with an error and we fall back to the file.
QString keychainRead(const QString &key)
{
    QKeychain::ReadPasswordJob job{QLatin1String(kService)};
    job.setAutoDelete(false);
    job.setKey(key);
    QEventLoop loop;
    QObject::connect(&job, &QKeychain::Job::finished, &loop, &QEventLoop::quit);
    job.start();
    loop.exec();
    return job.error() == QKeychain::NoError ? job.textData() : QString();
}

bool keychainWrite(const QString &key, const QString &value)
{
    QKeychain::WritePasswordJob job{QLatin1String(kService)};
    job.setAutoDelete(false);
    job.setKey(key);
    job.setTextData(value);
    QEventLoop loop;
    QObject::connect(&job, &QKeychain::Job::finished, &loop, &QEventLoop::quit);
    job.start();
    loop.exec();
    return job.error() == QKeychain::NoError;
}

void keychainDelete(const QString &key)
{
    QKeychain::DeletePasswordJob job{QLatin1String(kService)};
    job.setAutoDelete(false);
    job.setKey(key);
    QEventLoop loop;
    QObject::connect(&job, &QKeychain::Job::finished, &loop, &QEventLoop::quit);
    job.start();
    loop.exec();
}
#else
QString keychainRead(const QString & /*key*/) { return {}; }
bool keychainWrite(const QString & /*key*/, const QString & /*value*/) { return false; }
void keychainDelete(const QString & /*key*/) {}
#endif

QJsonObject readIndex(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

Result<void> writeIndex(const QString &path, const QJsonObject &obj)
{
    // Without a keychain this file holds the tokens themselves.
    return FsUtil::writeSecretFile(path, QJsonDocument(obj).toJson(QJsonDocument::Indented));
}
} // namespace

TokenStore::TokenStore(Backing backing)
    : m_backing(backing)
{
    if (m_backing == Backing::OsStore)
        load();
}

QString TokenStore::filePath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(dir).filePath(QStringLiteral("tokens.json"));
}

QString TokenStore::token(const QString &host) const
{
    return m_tokens.value(host);
}

bool TokenStore::hasToken(const QString &host) const
{
    return !m_tokens.value(host).isEmpty();
}

Result<void> TokenStore::setToken(const QString &host, const QString &token)
{
    if (m_tokens.value(host) == token)
        return {}; // nothing to change; spares a keychain round-trip per untouched field

    if (m_backing == Backing::Memory) {
        if (token.isEmpty())
            m_tokens.remove(host);
        else
            m_tokens.insert(host, token);
        return {};
    }

    QJsonObject index = readIndex(filePath());

    if (token.isEmpty()) {
        keychainDelete(host);
        index.remove(host);
    } else if (keychainWrite(host, token)) {
        QJsonObject marker; // token lives in the keychain, not in the file
        marker.insert(QStringLiteral("keychain"), true);
        index.insert(host, marker);
    } else {
        index.insert(host, token); // fallback: plaintext in the 0600 file
    }
    if (auto e = writeIndex(filePath(), index); !e)
        return e; // not stored: keep the in-memory view equal to what is on disk

    if (token.isEmpty())
        m_tokens.remove(host);
    else
        m_tokens.insert(host, token);
    return {};
}

void TokenStore::load()
{
    const QJsonObject index = readIndex(filePath());
    for (auto it = index.constBegin(); it != index.constEnd(); ++it) {
        const QJsonValue v = it.value();
        if (v.isObject() && v.toObject().value(QStringLiteral("keychain")).toBool()) {
            const QString t = keychainRead(it.key());
            if (!t.isEmpty())
                m_tokens.insert(it.key(), t);
        } else if (v.isString() && !v.toString().isEmpty()) {
            m_tokens.insert(it.key(), v.toString());
        }
    }
}

} // namespace aam
