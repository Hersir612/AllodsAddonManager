// SPDX-License-Identifier: GPL-3.0-or-later
#include "cli/Cli.h"
#include "ui/SettingsKeys.h"
#include "core/AppPaths.h"
#include "core/Database.h"
#include "ui/AddonController.h"
#include "ui/AddonEncoding.h"
#include "ui/MainWindow.h"

#include <QApplication>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
#include <QMessageBox>
#include <QSettings>
#include <QStringList>
#include <QTextStream>
#include <QTimer>
#include <QTranslator>

#include <chrono>
#include <utility>

// Set by CMake; the fallback only serves a build made outside it.
#ifndef AAM_VERSION
#    define AAM_VERSION "0.0.0"
#endif

namespace {

// Resolve the UI language from the saved preference ("uiLanguage": system/en/ru;
// default: follow the OS locale) and install the matching translators. The
// app's own strings live in the embedded :/i18n/aam_ru.qm; qtbase_ru localizes
// the standard Qt dialog buttons (OK/Cancel/…). No-op for English.
void installTranslations()
{
    const QString pref = QSettings().value(aam::SettingsKeys::kUiLanguage,
                                            QString(aam::SettingsKeys::kLanguageSystem)).toString();
    bool russian = (pref == QLatin1String("ru"));
    if (pref == aam::SettingsKeys::kLanguageSystem || pref.isEmpty())
        russian = QLocale::system().language() == QLocale::Russian;
    if (!russian)
        return;

    auto *appTr = new QTranslator(qApp);
    if (appTr->load(QStringLiteral(":/i18n/aam_ru")))
        QCoreApplication::installTranslator(appTr);
    auto *qtTr = new QTranslator(qApp);
    if (qtTr->load(QStringLiteral("qtbase_ru"),
                   QLibraryInfo::path(QLibraryInfo::TranslationsPath)))
        QCoreApplication::installTranslator(qtTr);
}

// Debug: `--shot <out.png> [addonsRoot] [browse [query]]` renders the window to a
// PNG and exits (works under the offscreen platform plugin). Used for headless
// UI checks. `args` are the arguments after --shot.
int renderScreenshot(MainWindow &window, const QStringList &args)
{
    using namespace std::chrono_literals;
    constexpr int kUsageError = 2;
    if (args.isEmpty()) {
        QTextStream(stdout) << "usage: --shot <out.png> [addonsRoot] [browse [query]]\n";
        return kUsageError;
    }
    const QString& png = args.at(0);
    const qsizetype browse = args.indexOf(QStringLiteral("browse"));
    // For this run only: a screenshot must not change the user's saved folder.
    if (args.size() > 1 && browse != 1)
        window.controller()->useAddonsRootForThisRun(args.at(1));
    window.resize(1000, 640);
    window.show();
    if (browse >= 0) {
        window.showBrowseTab(args.value(browse + 1));
        // Once the catalog loads, select the first row so the detail pane shows.
        QObject::connect(window.controller()->browseModel(), &QAbstractItemModel::modelReset, &window,
                         [&window] { window.selectFirstBrowseRow(); });
    }
    // Browse needs a catalog round-trip (~5s) before there's anything to show.
    QTimer::singleShot(browse >= 0 ? 12s : 6s, &window, [&window, png] {
        window.grab().save(png);
        QApplication::quit();
    });
    return QApplication::exec();
}

} // namespace

int main(int argc, char **argv)
{
    // A headless command (--scan, --install, --make-update, …) runs and exits
    // without ever creating a GUI application.
    if (const auto code = aam::cli::runCommand(argc, argv))
        return std::to_underlying(*code);

    // Qt probes the file system for an "@2x" variant of every image a rich-text
    // document names when the screen is scaled — before asking the document for
    // the image, and so before DescriptionBrowser can answer with its stand-in. A
    // description naming a UNC path would make that probe an SMB connection. The
    // app ships no @2x images, so the probe is switched off outright.
    qputenv("QT_HIGHDPI_DISABLE_2X_IMAGE_LOADING", "1");
    const QApplication app(argc, argv);
    // The slug shared with the headless commands (QStandardPaths, QSettings);
    // the human-facing name is the display name / window title.
    aam::AppPaths::identifyApplication();
    QApplication::setApplicationDisplayName(QStringLiteral("Allods Addon Manager"));
    QApplication::setApplicationVersion(QStringLiteral(AAM_VERSION));
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/appicon.ico")));

    installTranslations(); // load the saved UI language before any widget is built

    const QStringList args = QApplication::arguments();
    const qsizetype shot = args.indexOf(QStringLiteral("--shot"));
    if (shot < 0) {
        aam::Database db;
        const auto ready = db.open(aam::AppPaths::databaseFile()).and_then([&db] {
            return aam::AddonEncoding::prepare(db, aam::AddonEncoding::detect());
        });
        if (!ready) {
            QMessageBox::critical(nullptr, QApplication::applicationDisplayName(), ready.error().message);
            return 1;
        }
        if (!*ready)
            return 0;
    }
    MainWindow window;
    if (shot >= 0)
        return renderScreenshot(window, args.mid(shot + 1));

    window.show();
    return QApplication::exec();
}
