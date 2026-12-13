// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#pragma once

#include <QDialog>
#include <functional>
#include <nlohmann/json_fwd.hpp>

class QLabel;
class QPlainTextEdit;
class QPushButton;

namespace codexui::codex {
    class ObservationDialog final : public QDialog {
    public:
        ObservationDialog(const nlohmann::json& settings, std::function<void(nlohmann::json)> submit, QWidget* parent);
        void present(const nlohmann::json& status, bool canControl, const QString& preview);

    private:
        QWidget* settingsForm;
        QLabel* state;
        QPlainTextEdit* content;
        QPushButton* enable;
        QPushButton* disable;
        QPushButton* suspend;
        QPushButton* resume;
    };
} // namespace codexui::codex
