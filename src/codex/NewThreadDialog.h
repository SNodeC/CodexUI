// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#ifndef CODEXUI_CODEX_NEWTHREADDIALOG_H
#define CODEXUI_CODEX_NEWTHREADDIALOG_H

#include "codex/FileSelectionDialog.h"
#include "codex/ui/UiStyle.h"

#include <QString>
#include <optional>
#include <qcontainerfwd.h>
#include <qlist.h>
#include <string>

class QWidget;

class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

namespace codexui::codex {

struct NewThreadDraft {
  QString workspace;
  QString name;
  QString baseInstructions;
  QString developerInstructions;
  bool ephemeral = false;
  std::string projectId{};
  std::string sectionId{};
  std::optional<QString> resumeBaseInstructions{};
  std::optional<QString> resumeDeveloperInstructions{};
};

class NewThreadDialog final : public UiStyle::ScrollFormDialog {
public:
    enum class Purpose { Create, Fork, Resume, ChangeInstructions };

    explicit NewThreadDialog(QString initialWorkspace, QWidget* parent = nullptr);
    NewThreadDialog(NewThreadDraft initialDraft,
                    Purpose purpose,
                    QWidget* parent = nullptr,
                    QStringList workspaceChoices = {},
                    FileSelectionDialog::Access filesystem = {});

    [[nodiscard]] NewThreadDraft draft() const;
    void loadInstructions(std::optional<QString> current, QString error, bool unsaved);

private:
    void acceptDraft();

    QLineEdit* workspace = nullptr;
    QLineEdit* name = nullptr;
    QPlainTextEdit* baseInstructions = nullptr;
    QPlainTextEdit* developerInstructions = nullptr;
    QCheckBox* ephemeral = nullptr;
    QCheckBox* replaceBase = nullptr;
    QCheckBox* replaceDeveloper = nullptr;
    QPushButton* create = nullptr;
    QLabel* errorLabel = nullptr;
};

} // namespace codexui::codex

#endif // CODEXUI_CODEX_NEWTHREADDIALOG_H
