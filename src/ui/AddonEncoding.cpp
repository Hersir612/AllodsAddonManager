// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonEncoding.h"

#include "core/Database.h"
#include "ui/SettingsKeys.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QSettings>
#include <QVariant>
#include <QVBoxLayout>

namespace aam::AddonEncoding {
using namespace Qt::StringLiterals;

std::optional<TextEncoding> fromCodePage(QStringView codePage)
{
    if (codePage == u"1251")
        return TextEncoding::Cp1251;
    if (codePage == u"65001")
        return TextEncoding::Utf8;
    return {};
}

std::optional<TextEncoding> detect()
{
#ifdef Q_OS_WIN
    // AAM itself opts in to UTF-8 via activeCodePage. Read the system ACP
    // independently of the process code page, including under Wine.
    const QSettings pages(u"HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Nls\\CodePage"_s,
                          QSettings::NativeFormat);
    return fromCodePage(pages.value(u"ACP"_s).toString().trimmed());
#else
    // A native Linux locale does not tell us the game's Wine code page.
    return {};
#endif
}

TextEncoding resolve(EncodingMode mode, std::optional<TextEncoding> detected)
{
    if (mode == EncodingMode::Automatic)
        return detected.value_or(TextEncoding::Cp1251);
    return mode == EncodingMode::Utf8 ? TextEncoding::Utf8 : TextEncoding::Cp1251;
}

namespace {
struct StoredEncoding {
    EncodingMode mode = EncodingMode::Cp1251;
    QString legacy;
};

[[nodiscard]] Result<StoredEncoding> readEncoding(const Database &db)
{
    const auto stored = db.readSettings({SettingsKeys::kAutoEncoding, SettingsKeys::kCp1251});
    if (!stored)
        return std::unexpected(stored.error());
    const auto legacy = stored->value(SettingsKeys::kCp1251);
    const auto manual = legacy == u"0" ? EncodingMode::Utf8 : EncodingMode::Cp1251;
    const auto mode = stored->value(SettingsKeys::kAutoEncoding) == u"1" ? EncodingMode::Automatic : manual;
    return StoredEncoding{.mode = mode, .legacy = legacy};
}

// Keep the effective encoding readable by older AAM versions.
[[nodiscard]] QString legacyValue(EncodingMode mode, std::optional<TextEncoding> detected)
{
    return resolve(mode, detected) == TextEncoding::Cp1251 ? u"1"_s : u"0"_s;
}
} // namespace

Result<EncodingMode> load(const Database &db)
{
    return readEncoding(db).transform([](const StoredEncoding &stored) { return stored.mode; });
}

SettingsBatch settings(EncodingMode mode, std::optional<TextEncoding> detected)
{
    return {{SettingsKeys::kAutoEncoding, mode == EncodingMode::Automatic ? u"1"_s : u"0"_s},
            {SettingsKeys::kCp1251, legacyValue(mode, detected)},};
}

Result<void> save(Database &db, EncodingMode mode, std::optional<TextEncoding> detected)
{
    return db.setSettings(settings(mode, detected));
}

namespace {
[[nodiscard]] std::optional<EncodingMode> chooseEncoding()
{
    QDialog dialog;
    dialog.setWindowTitle(QCoreApplication::translate("AddonEncoding", "Addon encoding"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *label = new QLabel(QCoreApplication::translate(
        "AddonEncoding", "AAM could not detect the encoding for Russian addon text.\n"
                         "Choose Windows-1251 unless your game uses UTF-8.\n"
                         "You can change this later in Settings."), &dialog);
    layout->addWidget(label);
    auto *choice = new QComboBox(&dialog);
    choice->addItem(u"Windows-1251 (CP1251)"_s, QVariant::fromValue(EncodingMode::Cp1251));
    choice->addItem(u"UTF-8"_s, QVariant::fromValue(EncodingMode::Utf8));
    layout->addWidget(choice);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return {};
    return choice->currentData().value<EncodingMode>();
}
} // namespace

Result<bool> prepare(Database &db, std::optional<TextEncoding> detected)
{
    // An empty DB can also be left by cancelling the first launch or using
    // the CLI. A prior GUI session may only have saved window geometry.
    const auto existing = db.hasProfileData();
    if (!existing)
        return std::unexpected(existing.error());
    if (*existing || QSettings().contains(SettingsKeys::kWindowGeometry)) {
        const auto stored = readEncoding(db);
        if (!stored)
            return std::unexpected(stored.error());
        if (stored->legacy == legacyValue(stored->mode, detected))
            return true;
        return save(db, stored->mode, detected).transform([] { return true; });
    }
    const auto mode = detected ? std::optional(EncodingMode::Automatic) : chooseEncoding();
    if (!mode)
        return false;
    return save(db, *mode, detected).transform([] { return true; });
}

} // namespace aam::AddonEncoding
