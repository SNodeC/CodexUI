// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#ifndef CODEXUI_CODEX_CONNECTIONDIALOG_H
#define CODEXUI_CODEX_CONNECTIONDIALOG_H

#include <QDialog>
#include <nlohmann/json.hpp>

class QWidget;

class QComboBox;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QSpinBox;
class QPushButton;

namespace codexui::codex {

class ConnectionDialog final : public QDialog {
public:
  explicit ConnectionDialog(nlohmann::json settings, QWidget *parent = nullptr);

  [[nodiscard]] nlohmann::json selection() const;

private:
  [[nodiscard]] nlohmann::json selectedEntry() const;
  void loadTransport();
  void acceptSelection();

  nlohmann::json settings;
  QFormLayout *form = nullptr;
  QComboBox *transport = nullptr;
  QLineEdit *command = nullptr;
  QDoubleSpinBox *termTimeout = nullptr;
  QDoubleSpinBox *killTimeout = nullptr;
  QLineEdit *sni = nullptr;
  QLineEdit *address = nullptr;
  QPushButton* browse = nullptr;
  QSpinBox *port = nullptr;
  QLineEdit *webSocketPath = nullptr;
  QLabel *addressLabel = nullptr;
  QLabel *portLabel = nullptr;
  QLabel *tlsNotice = nullptr;
  QLabel *errorLabel = nullptr;
};

} // namespace codexui::codex

#endif // CODEXUI_CODEX_CONNECTIONDIALOG_H
