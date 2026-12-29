// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/AlloderTerms.h"
#include "core/Types.h"

#include <QDialog>

namespace aam {
class AlloderDialog : public QDialog
{
    Q_OBJECT
public:
    // The settings view has no install candidates.
    AlloderDialog(
        const AlloderTerms &terms, const QList<AlloderNotice> &notices, bool accepted, QWidget *parent = nullptr);
    [[nodiscard]] static QString licenseText(const AlloderNotice &notice);
};
} // namespace aam
