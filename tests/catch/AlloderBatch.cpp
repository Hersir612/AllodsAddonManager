// SPDX-License-Identifier: GPL-3.0-or-later
#include "FakeHttpClient.h"
#include "core/HttpStatus.h"
#include "TestZip.h"
#include "application/AlloderTerms.h"
#include "application/InstallService.h"
#include "core/AddonMatch.h"
#include "core/Database.h"
#include "core/InstalledScanner.h"
#include "ui/CatalogRows.h"
#include "ui/CatalogService.h"
#include "ui/InstalledRows.h"
#include "core/TokenStore.h"
#include "providers/AlloderProvider.h"
#include "providers/ProviderRegistry.h"
#include "ui/AddonTableModel.h"
#include "ui/AlloderDialog.h"
#include "ui/DescriptionBrowser.h"
#include "ui/InstallCoordinator.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>

#include <catch2/catch_test_macros.hpp>

#include <chrono>

namespace {
using namespace aam;
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

constexpr int kFirstId = 101;
constexpr int kSecondId = 102;
constexpr int kThirdId = 103;
constexpr int kDigestLength = 64;
constexpr auto kDialogPollInterval = 5ms;

QByteArray termsPage()
{
    return u"<main><h1>Пользовательское соглашение</h1><p>First text</p><p>Редакция от 25.12.2026</p></main>"_s
        .toUtf8();
}

struct Batch {
    QTemporaryDir tmp;
    const QString root = tmp.filePath(u"Addons"_s);
    FakeHttpClient http;
    TokenStore tokens{ TokenStore::Backing::Memory };
    ProviderRegistry registry{ http, tokens };
    Database db;
    AddonTableModel model;
    OperationManager busy;
    InstallCoordinator installer{ http, db, registry, &model, &busy, [this] { return root; },
        [] { return TextEncoding::Utf8; } };
    QStringList messages;
    QStringList notices;
    QList<bool> needsAcceptance;
    QTimer answer;
    bool cancel = false;

    Batch()
    {
        REQUIRE(tmp.isValid());
        REQUIRE(db.open(tmp.filePath(u"batch.db"_s)));
        http.on(AlloderTerms::source().toString(), httpStatus::kOk, termsPage());
        QObject::connect(&installer, &InstallCoordinator::status, &installer,
            [this](const QString& message) { messages.append(message); });
        QObject::connect(&answer, &QTimer::timeout, &answer, [this] { respond(); });
        answer.start(kDialogPollInterval);
    }

    void respond()
    {
        auto* dialog = qobject_cast<AlloderDialog*>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        if (const auto* licenses = dialog->findChild<DescriptionBrowser*>(u"alloderLicenses"_s))
            notices << licenses->toPlainText();
        auto* check = dialog->findChild<QCheckBox*>();
        needsAcceptance << (check != nullptr);
        if (check)
            check->setChecked(true);
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        if (!cancel && buttons) {
            for (auto* button : buttons->buttons()) {
                if (buttons->buttonRole(button) == QDialogButtonBox::AcceptRole && button->isEnabled()) {
                    button->click();
                    return;
                }
            }
        }
        dialog->reject();
    }

    void addRow(const QString& name, const SourceRef& ref, const QString& file, int status)
    {
        AddonRow row;
        auto& addon = row.installed;
        addon.name = name;
        addon.folderName = u"Папка-"_s + name;
        addon.path = root + u'/' + addon.folderName;
        addon.trackedVersion = u"1.0"_s;
        addon.sourceRef = ref;
        addon.managed = true;
        REQUIRE(QDir().mkpath(addon.path));
        QFile original(addon.path + u'/' + test::kManifestFile);
        REQUIRE(original.open(QIODevice::WriteOnly));
        const auto manifest = test::manifest(name);
        REQUIRE(original.write(manifest) == manifest.size());
        original.close();
        REQUIRE(db.upsert(addon));
        row.operation.phase = RowPhase::UpdateAvailable;
        row.sources.add({ .ref = ref, .version = u"2.0"_s });
        row.update.latestVersion = u"2.0"_s;
        row.update.hasUpdate = true;
        auto rows = model.rows();
        rows.append(row);
        model.setRows(std::move(rows));
        QByteArray bytes;
        if (status == httpStatus::kOk) {
            QFile zip(tmp.filePath(name + u".zip"_s));
            REQUIRE(test::makeZip(zip.fileName(), { { name + u'/' + test::kManifestFile, manifest } }));
            REQUIRE(zip.open(QIODevice::ReadOnly));
            bytes = zip.readAll();
        }
        http.on(file, status, bytes);
    }

    struct Status {
        int card = httpStatus::kOk;
        int file = httpStatus::kOk;
    };

    void add(int id, Status status)
    {
        const QString number = QString::number(id);
        const auto ref = registry.alloder().parseRef(u"alloder:"_s + number);
        REQUIRE(ref);
        const auto name = u"Addon"_s + number;
        const auto revision = QString(kDigestLength, u'a');
        const auto body
            = uR"({"id":%1,"title":"%2","version":"2.0","author":{"name":"Alice"},"license":"MIT","file":{"name":"%2.pak","revision":"%3"}})"_s;
        const auto path = u"/v1/alloder/addons/"_s + number;
        addRow(name, *ref, path + u"/download?revision="_s + revision + u"&tnc_read=true"_s, status.file);
        http.on(path, status.card, body.arg(number, name, revision).toUtf8());
    }

    void add(int id) { add(id, { }); }

    [[nodiscard]] InstalledAddon recorded(const QString& name) const
    {
        const auto found = db.get(name);
        REQUIRE(found);
        return *found;
    }

    void addGitHub()
    {
        SourceRef ref;
        ref.type = SourceType::GitHub;
        ref.host = u"github.com"_s;
        ref.owner = u"Bob"_s;
        ref.repo = u"Other"_s;
        http.on(u"Other/releases?"_s, httpStatus::kOk,
            R"([{"tag_name":"2.0","assets":[{"name":"Other.zip","browser_download_url":"https://example.test/Other.zip"}]}])");
        addRow(ref.repo, ref, u"https://example.test/Other.zip"_s, httpStatus::kOk);
    }

    void waitUntilIdle()
    {
        if (busy.isBusy()) {
            QEventLoop loop;
            QObject::connect(&busy, &OperationManager::busyChanged, &loop, [&loop](bool active) {
                if (!active)
                    loop.quit();
            });
            QTimer::singleShot(10s, &loop, &QEventLoop::quit);
            loop.exec();
        }
        REQUIRE(!busy.isBusy());
        REQUIRE(!messages.isEmpty());
    }

    void update()
    {
        installer.updateAll(busy.token());
        waitUntilIdle();
    }

    [[nodiscard]] QStringList downloads() const { return http.requested.filter(u"tnc_read=true"_s); }
};

TEST_CASE("Alloder rechecks the approved document between downloads", "[alloder][batch]")
{
    Batch batch;
    batch.add(kFirstId);
    batch.add(kSecondId);
    Database second;
    REQUIRE(second.open(batch.tmp.filePath(u"batch.db"_s)));
    bool changed = false;
    SECTION("Consent was withdrawn in a second window")
    {
        batch.http.duringDownload = [&] { changed = AlloderTerms::revoke(second).has_value(); };
    }
    SECTION("A different text was accepted under the same edition")
    {
        const auto terms = AlloderTerms::parse(termsPage().replace("First", "Second"));
        REQUIRE(terms);
        batch.http.duringDownload = [&, terms] { changed = terms->accept(second).has_value(); };
    }
    batch.update();
    REQUIRE(changed);
    REQUIRE(batch.downloads().size() == 1);
    CHECK(batch.downloads().first().contains(u"/101/"_s));
    CHECK(batch.recorded(u"Addon101"_s).trackedVersion == u"2.0"_s);
    CHECK(batch.recorded(u"Addon101"_s).revision == QString(kDigestLength, u'a'));
    CHECK(batch.recorded(u"Addon101"_s).folderName == u"Папка-Addon101"_s);
    CHECK(batch.recorded(u"Addon102"_s).trackedVersion == u"1.0"_s);
    CHECK(batch.model.rowAt(1)->operation.phase == RowPhase::Error);
    CHECK(!batch.model.rowAt(1)->operation.message.contains(u"401"_s));
    CHECK(batch.messages.last().contains(u"failed 1"_s));
}

TEST_CASE("Alloder card failures are counted separately from declined installations", "[alloder][batch]")
{
    Batch batch;
    batch.add(kFirstId);
    SECTION("A missing card leaves both other releases available")
    {
        batch.add(kSecondId, { .card = httpStatus::kNotFound });
        batch.add(kThirdId);
        batch.update();
        CHECK(batch.messages.last().contains(u"Updated 2 · skipped 0 · failed 1"_s));
        CHECK(batch.downloads().size() == 2);
        REQUIRE(batch.notices.size() == 1);
        CHECK(batch.notices.first().contains(u"Addon103"_s));
    }
    SECTION("A rate-limited card stops later card requests but keeps the first release")
    {
        batch.add(kSecondId, { .card = httpStatus::kTooManyRequests });
        batch.add(kThirdId);
        batch.update();
        CHECK(batch.messages.last().contains(u"Updated 1 · skipped 0 · failed 2"_s));
        CHECK(batch.downloads().size() == 1);
        CHECK(batch.http.requested.filter(u"/addons/103"_s).isEmpty());
    }
    REQUIRE(batch.notices.size() == 1);
    CHECK(batch.notices.first().contains(u"Addon101"_s));
    CHECK(batch.notices.first().contains(u"ID: 101"_s));
    CHECK(batch.notices.first().contains(u"File revision: "_s));
    CHECK(!batch.notices.first().contains(u"Addon102"_s));
    CHECK(batch.model.rowAt(1)->operation.phase == RowPhase::Error);
    CHECK(!batch.model.rowAt(1)->operation.message.isEmpty());
    CHECK(batch.recorded(u"Addon102"_s).trackedVersion == u"1.0"_s);
}

TEST_CASE("Declining Alloder leaves no consent and retries review the current agreement", "[alloder][batch]")
{
    Batch batch;
    batch.add(kFirstId, { .file = httpStatus::kUnauthorized });
    batch.cancel = true;
    batch.update();
    REQUIRE(batch.downloads().isEmpty());
    const auto terms = AlloderTerms::parse(termsPage());
    REQUIRE(terms);
    CHECK(!AlloderApproval::check(batch.db, *terms));
    batch.cancel = false;
    batch.update();
    REQUIRE(batch.downloads().size() == 1);
    CHECK(batch.model.rowAt(0)->operation.message.contains(u"401"_s));
    batch.update();
    CHECK(batch.http.requested.count(AlloderTerms::source().toString()) == 3);
    CHECK(batch.needsAcceptance == QList<bool>{ true, true, false });
    CHECK(batch.downloads().size() == 2);
    CHECK(batch.recorded(u"Addon101"_s).trackedVersion == u"1.0"_s);
}

TEST_CASE("Alloder service throttling preserves other sources and covers a manual retry", "[alloder][batch]")
{
    Batch batch;
    batch.add(kFirstId, { .file = httpStatus::kTooManyRequests });
    batch.add(kSecondId);
    batch.addGitHub();
    batch.update();
    REQUIRE(batch.downloads().size() == 1);
    CHECK(batch.model.rowAt(0)->operation.message.contains(u"429"_s));
    CHECK(batch.model.rowAt(1)->operation.phase == RowPhase::Error);
    CHECK(batch.recorded(u"Other"_s).trackedVersion == u"2.0"_s);
    batch.installer.reinstallRow(u"Addon102"_s, batch.busy.token());
    CHECK(batch.downloads().size() == 1);
    CHECK(batch.notices.size() == 1);
}

TEST_CASE("A cached request does not count towards a per-client download quota", "[alloder][batch]")
{
    Batch batch;
    constexpr int kBeyondOldLimit = 31;
    for (int id = kFirstId; id < kFirstId + kBeyondOldLimit; ++id)
        batch.add(id, { .file = httpStatus::kNotFound });
    batch.update();
    CHECK(batch.downloads().size() == kBeyondOldLimit);
    CHECK(batch.http.requested.count(AlloderTerms::source().toString()) == 1);

    InstallService::AlloderDownloads window;
    const InstallService::AlloderDownloads::Clock::time_point start{ };
    window.throttle(start);
    CHECK(!window.available(start + 59s));
    CHECK(window.available(start + 60s));
}

TEST_CASE("A stale file identity leaves the installed release intact", "[alloder][batch]")
{
    Batch batch;
    batch.add(kFirstId, { .file = httpStatus::kConflict });
    batch.update();
    REQUIRE(batch.downloads().size() == 1);
    CHECK(batch.recorded(u"Addon101"_s).trackedVersion == u"1.0"_s);
    CHECK(batch.recorded(u"Addon101"_s).revision.isEmpty());
    CHECK(batch.model.rowAt(0)->operation.message.contains(u"file changed"_s));
    CHECK(QFile::exists(batch.model.rowAt(0)->installed.path + u'/' + test::kManifestFile));
}

void withReplacedFile(Batch& batch, QChar revision)
{
    batch.add(kFirstId);
    batch.model.updateRow(u"Addon101"_s, [&](AddonRow& row) {
        row.installed.trackedVersion = u"2.0"_s;
        row.installed.revision = QString(kDigestLength, revision);
        REQUIRE(batch.db.upsert(row.installed));
        REQUIRE(row.sources.active() != nullptr);
        auto recent = *row.sources.active();
        recent.revision = QString(kDigestLength, u'b');
        recent.alloder = AlloderNotice{ .title = u"Addon101"_s,
            .author = u"Bob"_s,
            .license = u"MIT"_s,
            .addonId = u"101"_s,
            .revision = recent.revision, };
        row.sources.add(recent);
        row.update.hasUpdate = row.updateAvailable();
    });
}

TEST_CASE("A version-only check retains a known replacement and license", "[alloder][batch]")
{
    Batch batch;
    withReplacedFile(batch, u'c');
    REQUIRE(batch.model.rowAt(0)->update.hasUpdate);
    REQUIRE(batch.model.rowAt(0)->sources.active()->alloder.has_value());
    batch.http.on(u"/addons/info/101"_s, httpStatus::kOk, R"([{"id":101,"lastVersion":"2.0"}])");
    batch.installer.checkForUpdates(batch.busy.token(), InstallCoordinator::Check::Manual, u"Addon101"_s);
    CAPTURE(batch.http.requested.join(u","_s).toStdString());
    REQUIRE(!batch.busy.isBusy());
    CHECK(batch.model.rowAt(0)->operation.phase != RowPhase::UpToDate);
    CHECK(batch.model.rowAt(0)->update.hasUpdate);
    CHECK(batch.model.rowAt(0)->sources.active()->alloder.has_value());
}
TEST_CASE("An installed replacement remains current across a rescan", "[alloder][batch]")
{
    Batch batch;
    withReplacedFile(batch, u'c');
    bool rescanned = false;
    QObject::connect(&batch.installer, &InstallCoordinator::needsRescan, &batch.model, [&] {
        batch.model.setRows(buildInstalledRows(InstalledScanner::scan(batch.root), batch.db.all(), batch.model.rows()));
        rescanned = true;
    });
    batch.update();
    REQUIRE(batch.downloads().size() == 1);
    REQUIRE(rescanned);
    REQUIRE(batch.model.rowCount() == 1);
    const auto& row = *batch.model.rowAt(0);
    REQUIRE(row.installed.trackedVersion == u"2.0"_s);
    REQUIRE(row.installed.revision == QString(kDigestLength, u'a'));
    CAPTURE(row.installed.revision.toStdString(), row.sources.active()->revision.toStdString());
    CHECK(!row.update.hasUpdate);
    CHECK(row.operation.phase == RowPhase::UpToDate);
    CHECK(row.sources.active()->revision == row.installed.revision);
}

TEST_CASE("A catalog replacement supersedes earlier row failures and pending checks", "[alloder][batch]")
{
    Batch batch;
    withReplacedFile(batch, u'c');
    const auto ref = batch.model.rowAt(0)->source();
    bool rescanned = false;
    QEventLoop pending;
    QObject::connect(&batch.installer, &InstallCoordinator::needsRescan, &pending, [&] {
        batch.model.setRows(buildInstalledRows(InstalledScanner::scan(batch.root), batch.db.all(), batch.model.rows()));
        rescanned = true;
        pending.quit();
    });
    SECTION("The row previously failed")
    {
        batch.model.updateRow(u"Addon101"_s, [](AddonRow &row) {
            row.operation.phase = RowPhase::Error;
            row.operation.message = u"Previous failure"_s;
        });
        batch.installer.install(ref, batch.busy.token());
    }
    SECTION("A check started before the installation")
    {
        batch.http.on(u"/addons/info/101"_s, httpStatus::kOk,
            uR"([{"id":101,"lastVersion":"2.0","revision":"%1"}])"_s.arg(QString(kDigestLength, u'b')).toUtf8());
        batch.http.duringGet = [&] {
            if (!batch.http.requested.last().contains(u"/addons/info/"_s))
                return;
            batch.installer.install(ref, batch.busy.token());
            if (!rescanned) {
                QTimer::singleShot(10s, &pending, &QEventLoop::quit);
                pending.exec();
            }
        };
        batch.installer.checkForUpdates(batch.busy.token(), InstallCoordinator::Check::Manual, u"Addon101"_s);
        batch.http.duringGet = {};
    }
    batch.waitUntilIdle();
    REQUIRE(rescanned);
    REQUIRE(batch.model.rowCount() == 1);
    const auto &row = *batch.model.rowAt(0);
    REQUIRE(row.installed.revision == QString(kDigestLength, u'a'));
    CHECK(row.operation.phase == RowPhase::UpToDate);
    CHECK(row.operation.message.isEmpty());
    CHECK_FALSE(row.operation.checking);
    CHECK_FALSE(row.update.hasUpdate);
    CHECK(row.sources.active()->revision == row.installed.revision);
    batch.http.on(u"/addons/info/101"_s, httpStatus::kOk,
        uR"([{"id":101,"lastVersion":"2.0","revision":"%1"}])"_s.arg(QString(kDigestLength, u'b')).toUtf8());
    batch.installer.checkForUpdates(batch.busy.token(), InstallCoordinator::Check::Manual, u"Addon101"_s);
    CHECK(batch.model.rowAt(0)->update.hasUpdate);
}

TEST_CASE("Localized Alloder titles use a unique installed ID for replacements", "[alloder][catalog]")
{
    Batch batch;
    withReplacedFile(batch, u'c');
    AddonInfo info;
    info.name = u"Измеритель"_s;
    info.latestVersion = u"2.0"_s;
    info.sourceRef = batch.model.rowAt(0)->source();
    info.alloderRevision = QString(kDigestLength, u'b');
    auto installed = batch.model.rows();
    const auto rows = buildCatalogRows({info}, installed);
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().installed.name == u"Addon101"_s);
    CHECK(rows.front().operation.phase == RowPhase::UpdateAvailable);
    auto sibling = installed.front();
    sibling.installed.name = u"OtherComponent"_s;
    installed.append(sibling);
    const auto bundle = buildCatalogRows({info}, installed);
    REQUIRE(bundle.size() == 1);
    CHECK(bundle.front().operation.phase == RowPhase::NotInstalled);
}

TEST_CASE("Corrected author and license survive a cached detail lookup", "[alloder][catalog]")
{
    Batch batch;
    batch.add(kFirstId);
    CatalogService service(batch.registry, batch.http, &batch.model, &batch.busy, batch.tmp.path());
    AddonInfo info;
    info.name = u"Addon101"_s;
    info.latestVersion = u"2.0"_s;
    info.sourceRef = batch.model.rowAt(0)->source();
    info.alloderRevision = QString(kDigestLength, u'a');
    info.author = u"Old author"_s;
    service.model()->setRows(buildCatalogRows({info}, batch.model.rows()));
    AlloderNotice displayed;
    QObject::connect(&service, &CatalogService::catalogDetailsReady, &service,
        [&](const QString &, const QStringList &, const QString &, const AlloderNotice &notice) { displayed = notice; });
    service.fetchCatalogDetails(0);
    REQUIRE(displayed.license == u"MIT"_s);
    CHECK(service.model()->rowAt(0)->author() == u"Alice"_s);
    REQUIRE(service.model()->rowAt(0)->alloderOffer() != nullptr);
    auto corrected = *service.model()->rowAt(0)->alloderOffer();
    REQUIRE(corrected.alloder.has_value());
    corrected.alloder->author = u"Bob"_s;
    corrected.alloder->license = u"GPL"_s;
    service.releaseChecked(corrected, {});
    service.fetchCatalogDetails(0);
    CHECK(displayed.author == u"Bob"_s);
    CHECK(displayed.license == u"GPL"_s);
    CHECK(service.model()->rowAt(0)->author() == displayed.author);
    CHECK(batch.http.requested.size() == 1);
}

TEST_CASE("A version-only check keeps the license in the catalog", "[alloder][batch]")
{
    Batch batch;
    withReplacedFile(batch, u'c');
    CatalogService service(batch.registry, batch.http, &batch.model, &batch.busy, batch.tmp.path());
    QObject::connect(&batch.installer, &InstallCoordinator::releaseChecked, &service, &CatalogService::releaseChecked);
    batch.http.on(u"/addons?page"_s, httpStatus::kOk,
        uR"({"data":[{"id":101,"title":"Addon101","version":"2.0","author":{"name":"Bob"},"license":"MIT","file":{"name":"A.pak","revision":"%1"}}]})"_s
            .arg(QString(kDigestLength, u'b'))
            .toUtf8());
    batch.http.on(u"/addons/info/101"_s, httpStatus::kOk, R"([{"id":101,"lastVersion":"2.0"}])");
    service.loadCatalog(u"Addon101"_s);
    const auto* initial = service.model()->findByName(u"Addon101"_s);
    REQUIRE(initial != nullptr);
    REQUIRE(initial->update.hasUpdate);
    REQUIRE(initial->alloderOffer() != nullptr);
    REQUIRE(initial->alloderOffer()->alloder.has_value());
    REQUIRE(initial->alloderOffer()->alloder->license == u"MIT"_s);
    batch.installer.checkForUpdates(batch.busy.token(), InstallCoordinator::Check::Manual, u"Addon101"_s);
    const auto* now = service.model()->findByName(u"Addon101"_s);
    REQUIRE(now != nullptr);
    CHECK(now->update.hasUpdate);
    REQUIRE(now->alloderOffer() != nullptr);
    CHECK(now->alloderOffer()->alloder.has_value());
    service.syncInstalled();
    now = service.model()->findByName(u"Addon101"_s);
    REQUIRE(now != nullptr);
    REQUIRE(now->alloderOffer() != nullptr);
    REQUIRE(now->alloderOffer()->alloder.has_value());
    CHECK(now->alloderOffer()->alloder->license == u"MIT"_s);
}

TEST_CASE("Encoded archive names match installed folders", "[alloder][catalog]")
{
    Batch batch;
    batch.http.on(u"/addons?page"_s, httpStatus::kOk,
        uR"({"data":[{"id":101,"title":"Измеритель","version":"2.0","author":{"name":"Bob"},"license":"MIT","file":{"name":"Universe%20Meter_9_ddbbccaa.pak","revision":"%1"}}]})"_s
            .arg(QString(kDigestLength, u'b'))
            .toUtf8());
    const auto offers = QCoro::waitFor(batch.registry.alloder().search({ }));
    REQUIRE(offers);
    REQUIRE(offers->size() == 1);
    auto previous = *offers;
    previous.front().fileName = QUrl(u"https://example.test/Universe%20Meter_9_ddbbccaa.pak"_s).fileName();
    REQUIRE(AddonMatch::match(u"UniverseMeter"_s, u"UniverseMeter"_s, { }, previous));
    CAPTURE(offers->front().fileName.toStdString());
    CHECK(AddonMatch::match(u"UniverseMeter"_s, u"UniverseMeter"_s, { }, *offers));
}
TEST_CASE("The selected source keeps its author after a reupload", "[alloder][catalog]")
{
    Batch batch;
    CatalogService service(batch.registry, batch.http, &batch.model, &batch.busy, batch.tmp.path());
    AddonInfo first;
    first.name = u"Meter"_s;
    first.latestVersion = u"1"_s;
    const auto firstRef = batch.registry.alloder().parseRef(u"alloder:1"_s);
    REQUIRE(firstRef);
    first.sourceRef = *firstRef;
    first.author = u"Alice"_s;
    first.license = u"MIT"_s;
    first.alloderRevision = QString(kDigestLength, u'a');
    auto other = first;
    const auto otherRef = batch.registry.alloder().parseRef(u"alloder:2"_s);
    REQUIRE(otherRef);
    other.sourceRef = *otherRef;
    other.author = u"Bob"_s;
    other.license = u"GPL"_s;
    other.alloderRevision = QString(kDigestLength, u'b');
    auto rows = buildCatalogRows({ first, other }, { });
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.front().sources.activate(other.sourceRef));
    service.model()->setRows(rows);
    REQUIRE(service.model()->rowAt(0)->author() == u"Bob"_s);
    service.releaseChecked({ .ref = other.sourceRef, .version = u"1"_s, .revision = QString(kDigestLength, u'c') }, { });
    const auto* current = service.model()->rowAt(0);
    REQUIRE(current != nullptr);
    REQUIRE(current->source() == other.sourceRef);
    REQUIRE(current->alloderOffer() != nullptr);
    REQUIRE(current->alloderOffer()->alloder);
    const auto &notice = *current->alloderOffer()->alloder;
    CHECK(notice.licenseState == LicenseState::Pending);
    CHECK(AlloderDialog::licenseText(notice).contains(u"Details unavailable"_s));
    CAPTURE(current->author().toStdString());
    CHECK(current->author() == u"Bob"_s);
}
} // namespace
