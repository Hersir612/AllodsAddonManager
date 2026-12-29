// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include "FakeHttpClient.h"
#include "core/HttpStatus.h"
#include "application/UpdateService.h"
#include "cli/Cli.h"
#include "core/TokenStore.h"
#include "providers/AlloderProvider.h"
#include "providers/ProviderRegistry.h"
#include "ui/CatalogCard.h"
#include "ui/CatalogRows.h"
#include "ui/CatalogService.h"

#include <QLabel>
#include <QTemporaryDir>

#include <algorithm>

namespace {
using namespace aam;
using namespace Qt::StringLiterals;

struct Client {
    FakeHttpClient http;
    TokenStore tokens{TokenStore::Backing::Memory};
    ProviderRegistry registry{http, tokens};
};

UpdateService::Target target(const QString &id)
{
    SourceRef ref;
    ref.type = SourceType::Alloder;
    ref.addonId = id;
    ref.host = u"alloder.ru"_s;
    return {.name = id, .ref = ref, .path = id};
}

bool showsLicense(const CatalogCard &card, const QString &text)
{
    return std::ranges::any_of(card.findChildren<QLabel *>(), [&text](const QLabel *label) {
        return !label->isHidden() && label->text().contains(text);
    });
}

TEST_CASE("Install options cannot be used as a profile path", "[alloder][cli]")
{
    const auto digest = QString(64, u'a');
    const auto flag = u"--accept-alloder-terms="_s + digest;
    const auto source = u"alloder:1"_s;
    const auto path = u"Game Folder/Addons"_s;
    for (const auto &args : {QStringList{source, path, flag}, QStringList{source, flag, path},
                             QStringList{u"--cp1251"_s, flag, source, path},}) {
        const auto options = cli::parseInstallOptions(args);
        REQUIRE(options.has_value());
        CHECK(options->input == source);
        CHECK(options->addonsRoot == path);
        CHECK(options->acceptedDigest == digest);
        CHECK(options->cp1251 == args.contains(u"--cp1251"_s));
    }
    CHECK(!cli::parseInstallOptions({source, flag}).has_value());
    CHECK(!cli::parseInstallOptions({source, path, flag, flag}).has_value());
    CHECK(!cli::parseInstallOptions({source, path, u"--accept-alloder-terms=bad"_s}).has_value());
    CHECK(!cli::parseInstallOptions({source, u"--unknown"_s}).has_value());
}

TEST_CASE("An invalid stored Alloder binding does not break its neighbours", "[alloder][versions]")
{
    Client client;
    for (const auto &id : {u"0"_s, u"007"_s, u"99999999999999"_s})
        CHECK(!client.registry.alloder().parseRef(u"alloder:"_s + id).has_value());
    client.http.on(u"/addons/info/1,3"_s, httpStatus::kOk, R"([{"id":1,"lastVersion":"2"},{"id":3,"lastVersion":"4"}])");
    std::vector<UpdateService::Target> rows{target(u"1"_s), target(u"007"_s), target(u"3"_s)};
    QMap<QString, QString> results;
    QCoro::waitFor(UpdateService::check(&client.registry, std::move(rows), {}, std::nullopt,
        [&results](const auto &row, const Result<ReleaseInfo> &reply) {
            results.insert(row.name, reply ? reply->version : QString());
        }));
    REQUIRE(results.size() == 3);
    CHECK(results.value(u"1"_s) == u"2"_s);
    CHECK(results.value(u"007"_s).isEmpty());
    CHECK(results.value(u"3"_s) == u"4"_s);
    CHECK(client.http.requested.size() == 1);
}

TEST_CASE("A rate-limited version request stops subsequent batches", "[alloder][versions]")
{
    Client client;
    client.http.on(u"/addons/info/"_s, httpStatus::kTooManyRequests, "{}");
    std::vector<UpdateService::Target> rows;
    constexpr int kBeyondOneBatch = 51;
    for (int i = 1; i <= kBeyondOneBatch; ++i)
        rows.push_back(target(QString::number(i)));
    int limited = 0;
    QCoro::waitFor(UpdateService::check(&client.registry, std::move(rows), {}, std::nullopt,
        [&limited](const auto &, const Result<ReleaseInfo> &reply) {
            if (!reply && reply.error().kind == Error::Kind::RateLimited)
                ++limited;
        }));
    CHECK(limited == kBeyondOneBatch);
    CHECK(client.http.requested.size() == 1);
}

TEST_CASE("The catalog reloads after a changed or missing version", "[alloder][catalog]")
{
    Client client;
    auto &source = client.registry.alloder();
    client.http.on(u"/addons?"_s, httpStatus::kOk, R"({"data":[{"id":1,"title":"Meter","version":"1"}]})");
    const auto before = QCoro::waitFor(source.search({}));
    REQUIRE(before.has_value());
    REQUIRE(before->size() == 1);
    client.http.rules.clear();
    SECTION("A new version is reported")
    {
        client.http.on(u"/addons/info/1"_s, httpStatus::kOk, R"([{"id":1,"lastVersion":"2"}])");
    }
    SECTION("The source dropped the ID")
    {
        client.http.on(u"/addons/info/1"_s, httpStatus::kOk, "[]");
    }
    client.http.on(u"/addons?"_s, httpStatus::kOk, R"({"data":[{"id":1,"title":"Meter","version":"2"}]})");
    REQUIRE(QCoro::waitFor(source.versions({u"1"_s})).has_value());
    const auto after = QCoro::waitFor(source.search({}));
    REQUIRE(after.has_value());
    REQUIRE(after->size() == 1);
    CHECK(after->front().latestVersion == u"2"_s);
    CHECK(client.http.requested.size() == 3);
}

TEST_CASE("Card and version lookups reconcile catalog membership", "[alloder][catalog]")
{
    Client client;
    auto &source = client.registry.alloder();
    client.http.on(u"/addons?"_s, httpStatus::kOk, R"({"data":[{"id":1,"title":"Meter","version":"1"}]})");
    const auto initial = QCoro::waitFor(source.search({}));
    REQUIRE(initial.has_value());
    REQUIRE(initial->size() == 1);
    const auto ref = initial->front().sourceRef;
    client.http.rules.clear();
    client.http.on(u"/addons?"_s, httpStatus::kOk, R"({"data":[{"id":2,"title":"Other","version":"2"}]})");
    client.http.on(u"/addons/1"_s, httpStatus::kNotFound, "{}");
    SECTION("The installation card is gone")
    {
        const auto result = QCoro::waitFor(source.fetchLatest(ref));
        REQUIRE(!result);
    }
    SECTION("The attribution card is gone")
    {
        const auto result = QCoro::waitFor(source.fetchDetails(ref));
        REQUIRE(!result);
    }
    SECTION("A checked ID appeared since the last catalog load")
    {
        client.http.on(u"/addons/info/2"_s, httpStatus::kOk, R"([{"id":2,"lastVersion":"2"}])");
        REQUIRE(QCoro::waitFor(source.versions({u"2"_s})).has_value());
    }
    const auto current = QCoro::waitFor(source.search({}));
    REQUIRE(current.has_value());
    REQUIRE(current->size() == 1);
    CHECK(current->front().sourceRef.addonId == u"2"_s);
    CHECK(client.http.requested.size() == 3);
}

TEST_CASE("Catalog attribution follows the selected ID and release", "[alloder][catalog][ui]")
{
    Client client;
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    AddonTableModel installed;
    OperationManager busy;
    CatalogService service(client.registry, client.http, &installed, &busy, tmp.path());
    CatalogCard card(nullptr);
    QObject::connect(&service, &CatalogService::catalogDetailsReady, &card, &CatalogCard::showDetails);

    AddonInfo first;
    first.name = u"Meter"_s;
    first.latestVersion = u"1"_s;
    first.sourceRef = target(u"1"_s).ref;
    first.author = u"Alice"_s;
    first.license = u"MIT"_s;
    auto other = first;
    other.sourceRef = target(u"2"_s).ref;
    other.author = u"Bob"_s;
    other.license = u"GPL"_s;
    auto rows = buildCatalogRows({first, other}, {});
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.front().sources.activate(other.sourceRef));
    rows.front().ambiguous = true; // Details are still available when installation is disabled.
    service.model()->setRows(rows);
    card.showRow(service.model()->rowAt(0));
    CHECK(showsLicense(card, u"GPL"_s));
    CHECK(showsLicense(card, u"Bob"_s));
    const AlloderNotice late{
        .title = first.name,
        .author = first.author,
        .license = first.license,
        .addonId = first.sourceRef.addonId,
    };
    card.showDetails(first.name, {}, {}, late);
    CHECK(!showsLicense(card, u"MIT"_s));
    client.http.on(u"/addons/2"_s, httpStatus::kOk, R"({"title":"Meter","version":"1","author":{"name":"Bob"},"license":"GPL"})");
    service.fetchCatalogDetails(0);
    REQUIRE(client.http.requested.size() == 1);
    CHECK(client.http.requested.first().endsWith(u"/addons/2"_s));
    service.fetchCatalogDetails(0);
    CHECK(client.http.requested.size() == 1);
    client.http.rules.clear();
    client.http.on(u"/addons/2"_s, httpStatus::kOk, R"({"title":"Meter","version":"2","author":{"name":"Bob"},"license":"BSD"})");
    rows.front().ambiguous = false;
    service.model()->setRows(rows);
    service.releaseChecked({.ref = other.sourceRef, .version = u"2"_s}, {});
    card.showRow(service.model()->rowAt(0));
    service.fetchCatalogDetails(0);
    CHECK(client.http.requested.size() == 2);
    CHECK(showsLicense(card, u"BSD"_s));
    CHECK(!showsLicense(card, u"GPL"_s));

    // The card can lag behind a more recent version check. Do not retain its license.
    service.releaseChecked({.ref = other.sourceRef, .version = u"3"_s}, {});
    card.showRow(service.model()->rowAt(0));
    service.fetchCatalogDetails(0);
    CHECK(!showsLicense(card, u"BSD"_s));
    client.http.rules.clear();
    client.http.on(u"/addons/2"_s, httpStatus::kOk, R"({"title":"Meter","version":"3","author":{"name":"Bob"},"license":"ISC"})");
    service.fetchCatalogDetails(0);
    CHECK(showsLicense(card, u"ISC"_s));
    CHECK(client.http.requested.size() == 4);
}
} // namespace
