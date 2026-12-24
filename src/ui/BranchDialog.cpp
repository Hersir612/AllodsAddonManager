// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/BranchDialog.h"

#include <QComboBox>
#include <QCompleter>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>

namespace aam {
using namespace Qt::StringLiterals;

BranchDialog::BranchDialog(GitLabProvider &provider, SourceRef source, OperationManager *busy, QWidget *parent)
    : QDialog(parent)
    , m_provider(provider)
    , m_busy(busy)
    , m_source(std::move(source))
    , m_release(new QRadioButton(tr("Latest release"), this))
    , m_branch(new QRadioButton(tr("GitLab branch"), this))
    , m_names(new QComboBox(this))
    , m_dependencies(new QFormLayout)
    , m_status(new QLabel(this))
{
    m_dependencyBranches = m_source.dependencyBranches;
    Q_ASSERT(busy != nullptr);
    setWindowTitle(tr("Choose version — %1").arg(m_source.projectId));
    setMinimumWidth(440);
    auto *layout = new QVBoxLayout(this);
    m_release->setEnabled(false);
    layout->addWidget(m_release);
    layout->addWidget(m_branch);
    m_names->setObjectName(u"branchNames"_s);
    m_names->setEditable(true);
    m_names->setInsertPolicy(QComboBox::NoInsert);
    m_names->completer()->setFilterMode(Qt::MatchContains);
    m_names->setEnabled(false);
    layout->addWidget(m_names);
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    m_status->setText(tr("Loading branches…"));
    layout->addWidget(m_status);
    layout->addLayout(m_dependencies);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    m_install = buttons->addButton(tr("Install"), QDialogButtonBox::AcceptRole);
    m_install->setEnabled(false);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    load();
}

BranchDialog::~BranchDialog()
{
    m_lookup.request_stop();
    m_stop.request_stop();
}

void BranchDialog::load()
{
    auto release = m_source;
    release.branch.clear();
    release.dependencyBranches.clear();
    release.pathFilter.clear();
    // The busy scope rides in the continuation's frame (moved into the
    // callback): it ends exactly when the coroutine frame unwinds after the
    // callback — on every exit path, including early returns and a window
    // close that waits on busy before quitting. QCoro's context watcher
    // already skips delivery after destruction; self double-checks.
    auto scope = std::make_unique<BusyScope>(m_busy);
    const QPointer<BranchDialog> self(this);
    QCoro::connect(m_provider.fetchLatest(release, m_stop.get_token()), this,
                   [this, self, busy = std::move(scope)](Result<ReleaseInfo> info) {
        Q_UNUSED(busy);
        if (!self || m_stop.stop_requested())
            return;
        if (info && info->pickArchive(m_source.assetPattern)) {
            m_latest = std::move(*info);
            m_release->setText(tr("Latest release (%1)").arg(m_latest->version));
            m_release->setEnabled(true);
        } else {
            m_release->setText(tr("No release available"));
            if (!info)
                m_release->setToolTip(info.error().message);
        }
        auto listScope = std::make_unique<BusyScope>(m_busy);
        const auto token = m_stop.get_token();
        QCoro::connect(m_provider.branches(m_source, token), this,
                       [this, self, listBusy = std::move(listScope), token](Result<QList<GitLabProvider::Branch>> result) {
            Q_UNUSED(listBusy);
            if (!self || token.stop_requested())
                return;
            populate(result);
        });
    });
}

void BranchDialog::populate(const Result<QList<GitLabProvider::Branch>> &result)
{
    if (m_stop.stop_requested())
        return;
    if (result) {
        for (const auto &branch : *result) {
            if (branch.primary)
                m_names->insertItem(0, branch.name);
            else
                m_names->addItem(branch.name);
            const int index = branch.primary ? 0 : m_names->count() - 1;
            m_names->setItemData(index, branch.commit.left(8) + u" · "_s + branch.title, Qt::ToolTipRole);
            if (branch.primary) {
                auto font = m_names->font();
                font.setBold(true);
                m_names->setItemData(index, font, Qt::FontRole);
            }
        }
        m_names->setCurrentIndex(m_source.branch.isEmpty() ? 0 : m_names->findText(m_source.branch));
        if (!m_source.branch.isEmpty() && m_names->currentIndex() < 0)
            m_names->setEditText(m_source.branch);
    } else if (!m_source.branch.isEmpty()) {
        m_names->setEditText(m_source.branch);
    }
    if (m_latest && m_source.branch.isEmpty())
        m_release->setChecked(true);
    else
        m_branch->setChecked(true);
    connect(m_branch, &QRadioButton::toggled, this, &BranchDialog::refresh);
    connect(m_names, &QComboBox::currentTextChanged, this, &BranchDialog::refresh);
    refresh();
    if (!result)
        m_status->setText(result.error().message);
}

void BranchDialog::refresh()
{
    m_lookup.request_stop();
    m_lookup = std::stop_source();
    for (const auto &[project, box] : m_overrides.asKeyValueRange()) {
        m_userTouched.remove(box);
        if (box->currentIndex() > 0)
            m_dependencyBranches.insert(project, box->currentText());
        else if (box->currentIndex() == 0)
            m_dependencyBranches.remove(project);
    }
    m_overrides.clear();
    while (m_dependencies->rowCount() > 0)
        m_dependencies->removeRow(0);
    m_names->setEnabled(m_branch->isChecked());
    m_preview.reset();
    validate();
    if (m_release->isChecked() && m_latest) {
        m_status->setText(m_latest->version);
        return;
    }
    const QString branchText = m_names->currentText();
    const bool explicitBranch = !m_source.branch.isEmpty() && branchText == m_source.branch;
    if (m_names->findText(branchText) < 0 && !explicitBranch) {
        m_status->setText(tr("Select an existing branch."));
        return;
    }
    m_status->setText(tr("Checking branch…"));
    auto scope = std::make_unique<BusyScope>(m_busy);
    const QPointer<BranchDialog> self(this);
    const auto token = m_lookup.get_token();
    QCoro::connect(m_provider.fetchLatest(currentSource(), token), this,
                   [this, self, busy = std::move(scope), token](Result<ReleaseInfo> info) {
        Q_UNUSED(busy);
        if (!self || token.stop_requested())
            return;
        if (!info) {
            m_status->setText(info.error().message);
            return;
        }
        m_preview = std::move(*info);
        m_status->setText(m_preview->version + u" · "_s + m_preview->changelog);
        if (m_preview->deployment && m_preview->deployment->manifest)
            for (const auto &dep : m_preview->deployment->manifest->dependencies)
                addDependency(dep);
        validate();
    });
}

void BranchDialog::addDependency(const Dependency &dep)
{
    auto *box = new QComboBox(this);
    box->addItem(tr("From configuration (%1)").arg(dep.commit.left(8)));
    const auto previous = m_dependencyBranches.value(dep.project);
    if (!previous.isEmpty())
        box->setCurrentIndex(-1);
    m_overrides.insert(dep.project, box);
    auto *label = new QLabel(this);
    label->setTextFormat(Qt::PlainText);
    label->setText(dep.project);
    m_dependencies->addRow(label, box);
    connect(box, &QComboBox::currentIndexChanged, this, &BranchDialog::validate);
    // Only a user interaction marks the box: a programmatic setCurrentIndex
    // while a branch list fills in must not count as a choice.
    connect(box, &QComboBox::activated, this, [this, box](int) { m_userTouched.insert(box); });
    auto project = m_source;
    project.projectId = dep.project;
    auto scope = std::make_unique<BusyScope>(m_busy);
    const QPointer<BranchDialog> self(this);
    const auto token = m_lookup.get_token();
    QCoro::connect(m_provider.branches(project, token), this,
                   [this, self, busy = std::move(scope), box, previous, token](Result<QList<GitLabProvider::Branch>> result) {
        Q_UNUSED(busy);
        if (!self || token.stop_requested())
            return;
        if (result) {
            for (const auto &branch : std::as_const(*result))
                box->addItem(branch.name, branch.commit);
        } else {
            box->setToolTip(result.error().message);
        }
        if (!previous.isEmpty() && !m_userTouched.contains(box)) {
            box->setCurrentIndex(box->findText(previous));
            if (box->currentIndex() < 0)
                m_status->setText(tr("Dependency branch unavailable. Choose a revision."));
        }
        validate();
    });
}

void BranchDialog::validate()
{
    // One readiness check: the Install button and choice() can never disagree.
    m_install->setEnabled(choice().has_value());
}

SourceRef BranchDialog::currentSource() const
{
    auto ref = m_source;
    ref.dependencyBranches.clear();
    if (m_release->isChecked()) {
        ref.branch.clear();
        ref.pathFilter.clear();
    } else {
        ref.branch = m_names->currentText();
        for (const auto &[project, box] : m_overrides.asKeyValueRange())
            if (box->currentIndex() > 0)
                ref.dependencyBranches.insert(project, box->currentText());
    }
    return ref;
}

std::optional<InstallChoice> BranchDialog::choice() const
{
    if (m_release->isChecked())
        return m_latest ? std::optional(InstallChoice{.ref = currentSource(), .preview = *m_latest}) : std::nullopt;
    if (!m_preview)
        return std::nullopt;
    // Same readiness rule as validate(): every dependency box must have decided.
    const auto decided = [](const QComboBox *box) { return box->currentIndex() >= 0; };
    if (!std::ranges::all_of(m_overrides, decided))
        return std::nullopt;
    auto info = *m_preview;
    if (info.deployment) {
        QMap<QString, QString> configured;
        if (info.deployment->manifest)
            for (const auto &dep : info.deployment->manifest->dependencies)
                configured.insert(dep.project, dep.commit);
        for (const auto &[project, box] : m_overrides.asKeyValueRange()) {
            const auto it = info.deployment->dependencies.find(project);
            if (it == info.deployment->dependencies.end())
                continue;
            const QString commit = box->currentIndex() > 0 ? box->currentData().toString() : configured.value(project);
            if (commit.isEmpty())
                continue;
            it.value().revision = commit;
            QUrlQuery query(it.value().archive);
            query.removeQueryItem(u"sha"_s);
            query.addQueryItem(u"sha"_s, commit);
            it.value().archive.setQuery(query);
        }
    }
    return InstallChoice{.ref = currentSource(), .preview = std::move(info)};
}

} // namespace aam
