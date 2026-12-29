// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/AlloderTerms.h"

#include "core/CHandle.h"
#include "core/Database.h"

#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDateTime>

#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>

#include <span>

namespace aam {
namespace {
using namespace Qt::StringLiterals;
// Bound the selected document to a title, body and edition within the HTML budget.
constexpr int kMaxNodes = 256;
constexpr auto kLimit = 1024 * 1024;
const auto kAccepted = u"alloderTermsAccepted"_s;
const auto kHash = u"alloderTermsHash"_s;
const auto kEdition = u"alloderTermsEdition"_s;
const auto kWhen = u"alloderTermsAcceptedAt"_s;

QString nodeText(const xmlNode *node)
{
    const CHandle<xmlChar, [](xmlChar *s) { xmlFree(s); }> bytes(xmlNodeGetContent(node));
    return bytes ? QString::fromUtf8(QByteArrayView(bytes.get())).simplified() : QString();
}
} // namespace

QUrl AlloderTerms::source()
{
    return QUrl(u"https://alloder.ru/terms"_s);
}

Result<AlloderTerms> AlloderTerms::parse(const QByteArray &html)
{
    const auto invalid = std::unexpected(Error::parse(u"Cannot read the current Alloder.ru agreement"_s));
    if (html.isEmpty() || html.size() > kLimit)
        return invalid;
    const CHandle<xmlDoc, xmlFreeDoc> document(
        htmlReadMemory(html.constData(), static_cast<int>(html.size()), nullptr, "UTF-8",
            static_cast<int>(static_cast<unsigned>(HTML_PARSE_NONET) | static_cast<unsigned>(HTML_PARSE_NOERROR)
                | static_cast<unsigned>(HTML_PARSE_NOWARNING))));
    if (!document)
        return invalid;
    const CHandle<xmlXPathContext, xmlXPathFreeContext> context(xmlXPathNewContext(document.get()));
    if (!context)
        return invalid;
    // Fail closed if a new layout carries text that the dialog would omit.
    static constexpr auto selector = [] {
        constexpr std::string_view xpath = "//main//h1 | //main//p | "
                                           "//main//text()[normalize-space() and not(ancestor::h1 or ancestor::p)]";
        std::array<xmlChar, xpath.size() + 1> bytes{};
        std::ranges::copy(xpath, bytes.begin());
        return bytes;
    }();
    const CHandle<xmlXPathObject, xmlXPathFreeObject> selection(
        xmlXPathEvalExpression(selector.data(), context.get()));
    if (!selection || !selection->nodesetval)
        return invalid;
    const auto &nodes = *selection->nodesetval;
    if (nodes.nodeNr < 3 || nodes.nodeNr > kMaxNodes)
        return invalid;
    QStringList paragraphs;
    for (const auto *node : std::span(nodes.nodeTab, static_cast<std::size_t>(nodes.nodeNr))) {
        if (node->type != XML_ELEMENT_NODE)
            return invalid;
        paragraphs << nodeText(node);
    }
    if (paragraphs.takeFirst() != u"Пользовательское соглашение")
        return invalid;
    const auto edition = paragraphs.takeLast();
    const auto prefix = u"Редакция от "_s;
    if (!edition.startsWith(prefix) || !QDate::fromString(edition.sliced(prefix.size()), u"dd.MM.yyyy").isValid())
        return invalid;
    const auto text = paragraphs.join(u"\n\n"_s);
    if (text.trimmed().isEmpty())
        return invalid;
    const auto hash = QCryptographicHash::hash((edition + u'\n' + text).toUtf8(), QCryptographicHash::Sha256);
    return AlloderTerms { .text = text, .edition = edition, .digest = QString::fromLatin1(hash.toHex()) };
}

QCoro::Task<Result<AlloderTerms>> AlloderTerms::fetch(IHttpClient *http, std::stop_token token)
{
    HttpRequest req;
    req.url = source();
    req.maxResponseBytes = kLimit;
    req.rejectRedirects = true;
    req.setHeader("User-Agent", "allods-addon-manager");
    req.setHeader("Cache-Control", "no-cache");
    const auto response = co_await http->get(std::move(req), token);
    if (!response)
        co_return std::unexpected(response.error());
    if (!response->ok())
        co_return std::unexpected(Error::http(response->status, u"Cannot load the current Alloder.ru agreement"_s));
    co_return parse(response->body);
}

namespace {
Result<bool> acceptedDocument(const Database &db, const QString &digest, const QString &edition)
{
    const auto values = db.readSettings({ kAccepted, kHash, kEdition, kWhen });
    if (!values)
        return std::unexpected(values.error());
    return !digest.isEmpty() && values->value(kAccepted) == u"1" && values->value(kHash) == digest
        && values->value(kEdition) == edition && !values->value(kWhen).isEmpty();
}
} // namespace

Result<bool> AlloderTerms::accepted(const Database &db) const
{
    return acceptedDocument(db, digest, edition);
}

Result<void> AlloderTerms::accept(Database &db) const
{
    return db.setSettings({
        { kAccepted, u"1"_s },
        { kHash, digest },
        { kEdition, edition },
        { kWhen, QDateTime::currentDateTimeUtc().toString(Qt::ISODate) },
    });
}

Result<void> AlloderTerms::revoke(Database &db)
{
    return db.setSettings({ { kAccepted, u"0"_s }, { kHash, u""_s }, { kEdition, u""_s }, { kWhen, u""_s } });
}

Result<AlloderApproval> AlloderApproval::check(const Database &db, const AlloderTerms &terms)
{
    AlloderApproval approval(db, terms);
    if (const auto valid = approval.verify(); !valid)
        return std::unexpected(valid.error());
    return approval;
}

Result<void> AlloderApproval::verify() const
{
    const auto accepted = acceptedDocument(m_db.get(), m_digest, m_edition);
    if (!accepted)
        return std::unexpected(accepted.error());
    if (!*accepted)
        return std::unexpected(Error::auth(u"Alloder.ru agreement required"_s));
    return {};
}
} // namespace aam
