// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "providers/Catalog.h"

#include <QDialog>
#include <optional>

class QCheckBox;
class QTabWidget;
class QFormLayout;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;

namespace aam {

class AddonController;

// Addons folder, per-host tokens (GitHub Bearer + one GitLab host's
// PRIVATE-TOKEN), and the addon encoding preference. Applies straight to the
// controller / TokenStore on accept.
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    explicit SettingsDialog(AddonController *controller, QWidget *parent = nullptr);

private:
    // One tab each; the constructor only assembles them.
    QWidget *buildGeneralPage();
    void addProfileControls(QFormLayout *layout);
    void removeProfile();
    QWidget *buildSourcesPage();
    QWidget *buildCloudPage();
    QWidget *buildUpdatesPage();

    void browseForFolder();
    void browseForGameFolder();    // pick the game dir; derive the addons path from it
    void browseForBackupFolder();  // pick where backups are written
    void updateRemoteFields();     // show/hide cloud fields for the chosen provider
    [[nodiscard]] bool validFields();
    [[nodiscard]] std::optional<bool> selectClient();
    [[nodiscard]] std::optional<CatalogSettings::InvalidAuthors> authorPolicy(const CatalogSettings &config);
    void apply();
    bool applyPreferences(const CatalogSettings &config, bool existingProfile, CatalogSettings::InvalidAuthors policy);

    AddonController *m_controller;
    QTabWidget *m_tabs = nullptr;
    QLabel *m_problem = nullptr;
    QFormLayout *m_cloud = nullptr;
    QComboBox *m_language = nullptr;
    QLineEdit *m_profileName = nullptr;
    QLineEdit *m_path = nullptr;
    QLineEdit *m_backupPath = nullptr;
    QComboBox *m_remoteKind = nullptr;
    QLabel *m_remoteUrlLabel = nullptr;
    QLineEdit *m_remoteUrl = nullptr;
    QLineEdit *m_remoteUser = nullptr;
    QLineEdit *m_remotePassword = nullptr;
    QLineEdit *m_remoteDir = nullptr;
    QListWidget *m_authors = nullptr;
    QLineEdit *m_githubToken = nullptr;
    QLineEdit *m_gitlabHost = nullptr;
    QLineEdit *m_gitlabToken = nullptr;
    QLineEdit *m_gitlabNamespace = nullptr;
    QCheckBox *m_branchPicker = nullptr;
    QComboBox *m_addonEncoding = nullptr;
    QCheckBox *m_autoUpdate = nullptr;
    QLabel *m_updateStatus = nullptr;
};

} // namespace aam
