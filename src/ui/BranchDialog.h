// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "providers/GitLabProvider.h"
#include "application/OperationManager.h"

#include <QDialog>
#include <QMap>
#include <QSet>

#include <optional>
#include <stop_token>

class QComboBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QRadioButton;

namespace aam {

// Version picker for one GitLab addon: the latest release or a branch, with a
// per-dependency branch override when the branch carries an .aam.json. The
// single result is one validated InstallChoice — the SourceRef and the release
// preview the user confirmed, consistent by construction.
class BranchDialog : public QDialog {
    Q_OBJECT
public:
    BranchDialog(GitLabProvider &provider, SourceRef source, OperationManager *busy, QWidget *parent = nullptr);
    ~BranchDialog() override;
    BranchDialog(const BranchDialog &) = delete;
    BranchDialog &operator=(const BranchDialog &) = delete;
    BranchDialog(BranchDialog &&) = delete;
    BranchDialog &operator=(BranchDialog &&) = delete;

    // The install decision, or std::nullopt while the chosen variant is not
    // ready to install (preview missing, a dependency branch list still
    // loading). Never a sentinel: no value means "not ready".
    [[nodiscard]] std::optional<InstallChoice> choice() const;

private:
    void load();
    void populate(const Result<QList<GitLabProvider::Branch>> &result);
    void refresh();
    void addDependency(const Dependency &dep);
    void validate();

    // The source described by the current controls (old selection()): release
    // mode drops branch/path/dependency overrides, branch mode takes the branch
    // combo plus the dependency boxes set past "From configuration".
    [[nodiscard]] SourceRef currentSource() const;

    GitLabProvider &m_provider;
    OperationManager *m_busy;
    SourceRef m_source;
    QRadioButton *m_release;
    QRadioButton *m_branch;
    QComboBox *m_names;
    QFormLayout *m_dependencies;
    QLabel *m_status;
    QPushButton *m_install;
    QMap<QString, QComboBox *> m_overrides;
    QMap<QString, QString> m_dependencyBranches;
    // Dependency boxes the user touched: a late branch list must fill itself
    // around the user's explicit pick, not revert it.
    QSet<QComboBox *> m_userTouched;
    std::optional<ReleaseInfo> m_latest;
    std::optional<ReleaseInfo> m_preview;
    std::stop_source m_stop;
    std::stop_source m_lookup;
};

} // namespace aam
