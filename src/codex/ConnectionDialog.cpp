// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/ConnectionDialog.h"

#include "codex/ui/UiStyle.h"

#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QtCore/qobjectdefs.h>
#include <cstddef>
#include <limits>
#include <nlohmann/json.hpp>
#include <qcombobox.h>
#include <qlist.h>
#include <qmargins.h>
#include <qnamespace.h>
#include <qstring.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qwidget.h>
#include <string>
#include <utility>

namespace codexui::codex {
namespace {

QString text(const std::string &value) {
  return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

std::string stringValue(const nlohmann::json &object, const char *key) {
  if (!object.is_object())
    return {};
  const auto iterator = object.find(key);
  return iterator != object.end() && iterator->is_string()
             ? iterator->get<std::string>()
             : std::string{};
}

QLabel *dialogLabel(QString value, const char *kind) {
  auto *label = new QLabel(std::move(value));
  label->setProperty("kind", kind);
  label->setWordWrap(true);
  return label;
}

} // namespace

ConnectionDialog::ConnectionDialog(nlohmann::json settings, QWidget *parent)
    : QDialog(parent), settings(std::move(settings)) {
  setModal(true);
  setWindowTitle(QStringLiteral("Bridge connection"));
  resize(520, 410);

  auto *root = new QVBoxLayout(this);
  root->setContentsMargins(24, 22, 24, 20);
  root->setSizeConstraint(QLayout::SetMinimumSize);
  root->addStrut(460 - root->contentsMargins().left() - root->contentsMargins().right());
  root->setSpacing(14);
  root->addWidget(dialogLabel(QStringLiteral("Bridge connection"), "heading"));
  root->addWidget(dialogLabel(QStringLiteral("Changes last for this session."), "muted"));

  form = new QFormLayout;
  form->setHorizontalSpacing(14);
  form->setVerticalSpacing(12);
  form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
  transport = new UiStyle::ChevronComboBox;
  const nlohmann::json available =
      this->settings.value("available", nlohmann::json::array());
  if (available.is_array()) {
    for (const auto &entry : available) {
      transport->addItem(text(stringValue(entry, "label")),
                         text(stringValue(entry, "key")));
    }
  }
  const QString selected = text(stringValue(this->settings, "selected"));
  const int selectedIndex = transport->findData(selected);
  if (selectedIndex >= 0) {
      transport->setCurrentIndex(selectedIndex);
  }
  form->addRow(QStringLiteral("Transport"), transport);

  command = new QLineEdit;
  command->setObjectName(QStringLiteral("bridgeCommand"));
  command->setToolTip(QStringLiteral("Program and arguments, as for remote --exec. Quote paths containing spaces. No implicit shell."));
  form->addRow(QStringLiteral("Bridge command"), command);
  const auto timeout = [this](const QString& label) {
      auto* seconds = new QDoubleSpinBox;
      seconds->setDecimals(6);
      seconds->setRange(0.000001, std::numeric_limits<int>::max() - 1);
      seconds->setSuffix(QStringLiteral(" s"));
      form->addRow(label, seconds);
      return seconds;
  };
  termTimeout = timeout(QStringLiteral("TERM delay"));
  termTimeout->setToolTip(QStringLiteral("Time from stopping the bridge until SIGTERM"));
  killTimeout = timeout(QStringLiteral("KILL delay"));
  killTimeout->setToolTip(QStringLiteral("Time from SIGTERM until SIGKILL"));

  address = new QLineEdit;
  addressLabel = new QLabel;
  auto* endpoint = new QWidget;
  auto* endpointLayout = new QHBoxLayout(endpoint);
  endpointLayout->setContentsMargins(0, 0, 0, 0);
  browse = new QPushButton(QStringLiteral("Browse local…"));
  browse->setAccessibleName(QStringLiteral("Choose local Unix socket"));
  endpointLayout->addWidget(address, 1);
  endpointLayout->addWidget(browse);
  form->addRow(addressLabel, endpoint);
  addressLabel->setBuddy(address);
  setTabOrder(address, browse);
  connect(browse, &QPushButton::clicked, this, [this] {
      auto* dialog = new QFileDialog(this, QStringLiteral("Choose local Unix socket"), address->text());
      dialog->setAttribute(Qt::WA_DeleteOnClose);
      dialog->setWindowModality(Qt::WindowModal);
      dialog->setFileMode(QFileDialog::ExistingFile);
      dialog->setFilter(dialog->filter() | QDir::System);
      dialog->setSupportedSchemes({QStringLiteral("file")});
      connect(dialog, &QFileDialog::fileSelected, address, &QLineEdit::setText);
      dialog->open();
  });
  port = new QSpinBox;
  port->setRange(1, 65535);
  portLabel = new QLabel(QStringLiteral("Port"));
  form->addRow(portLabel, port);
  webSocketPath = new QLineEdit;
  form->addRow(QStringLiteral("WebSocket path"), webSocketPath);
  sni = new QLineEdit;
  form->addRow(QStringLiteral("Server name (SNI)"), sni);
  root->addLayout(form);

  tlsNotice = dialogLabel(QStringLiteral("Use Load configuration… to open a new window with different TLS certificates or trust settings."),
                          "meta");
  root->addWidget(tlsNotice);
  errorLabel = dialogLabel({}, "meta");
  errorLabel->setProperty("tone", "danger");
  errorLabel->hide();
  connect(command, &QLineEdit::textChanged, errorLabel, &QWidget::hide);
  root->addWidget(errorLabel);
  root->addStretch();

  auto *footer = new QHBoxLayout;
  footer->addStretch();
  auto *cancel = new QPushButton(QStringLiteral("Cancel"));
  cancel->setProperty("kind", "subtle");
  cancel->setFixedHeight(34);
  auto *apply = new QPushButton(QStringLiteral("Apply and connect"));
  apply->setProperty("kind", "primary");
  apply->setFixedHeight(34);
  footer->addWidget(cancel);
  footer->addWidget(apply);
  root->addLayout(footer);

  connect(transport, &QComboBox::currentIndexChanged, this,
          [this] { loadTransport(); });
  connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
  connect(apply, &QPushButton::clicked, this, [this] { acceptSelection(); });
  loadTransport();
}

nlohmann::json ConnectionDialog::selectedEntry() const {
  const int index = transport->currentIndex();
  return index < 0 ? nlohmann::json::object() : settings.at("available").at(static_cast<std::size_t>(index));
}

nlohmann::json ConnectionDialog::selection() const {
    const auto selected = selectedEntry();
    const std::string kind = stringValue(selected, "kind");
    nlohmann::json result{{"transport", stringValue(selected, "key")}};
    if (kind == "stdio") {
        if (!command->text().trimmed().isEmpty()) {
            result["command"] = command->text().toStdString();
        }
        result["termTimeout"] = termTimeout->value();
        result["killTimeout"] = killTimeout->value();
    } else if (kind == "unix") {
        result["path"] = address->text().trimmed().toStdString();
    } else if (kind == "rfcomm") {
        result["address"] = address->text().trimmed().toStdString();
        result["channel"] = port->value();
    } else if (kind == "network" || kind == "websocket") {
        result["host"] = address->text().trimmed().toStdString();
        result["port"] = port->value();
        if (kind == "websocket") {
            result["webSocketPath"] = webSocketPath->text().trimmed().toStdString();
        }
    }
    if (selected.value("tls", false)) {
        result["sni"] = sni->text().trimmed().toStdString();
    }
    return result;
}

void ConnectionDialog::loadTransport() {
    const auto selected = selectedEntry();
    const std::string kind = stringValue(selected, "kind");
    const bool stdio = kind == "stdio";
    form->setRowWrapPolicy(stdio ? QFormLayout::WrapAllRows : QFormLayout::WrapLongRows);
    form->setRowVisible(command, stdio);
    form->setRowVisible(termTimeout, stdio);
    form->setRowVisible(killTimeout, stdio);
    if (stdio) {
        command->setPlaceholderText(selected.contains("identity") ? QStringLiteral("Leave blank to reuse the configured command")
                                                                  : QStringLiteral("Program and arguments (remote --exec)"));
        termTimeout->setValue(selected.at("termTimeout").get<double>());
        killTimeout->setValue(selected.at("killTimeout").get<double>());
    }
    form->setRowVisible(address->parentWidget(), !stdio);
    const bool network = kind == "network" || kind == "websocket";
    const bool bluetooth = kind == "rfcomm";
    browse->setVisible(kind == "unix");
    addressLabel->setText(kind == "unix" ? QStringLiteral("Socket path")
                          : bluetooth    ? QStringLiteral("Bluetooth address")
                                         : QStringLiteral("Host"));
    address->setText(text(kind == "unix" ? stringValue(selected, "path")
                          : bluetooth    ? stringValue(selected, "address")
                                         : stringValue(selected, "host")));
    portLabel->setText(bluetooth ? QStringLiteral("Channel") : QStringLiteral("Port"));
    port->setRange(1, bluetooth ? 30 : 65535);
    port->setValue(selected.value(bluetooth ? "channel" : "port", 1));
    form->setRowVisible(port, network || bluetooth);
    const bool webSocket = kind == "websocket";
    webSocketPath->setText(text(stringValue(selected, "webSocketPath")));
    form->setRowVisible(webSocketPath, webSocket);
    const bool tls = selected.value("tls", false);
    sni->setText(text(stringValue(selected, "sni")));
    form->setRowVisible(sni, tls);
    tlsNotice->setVisible(tls);
    errorLabel->hide();
}

void ConnectionDialog::acceptSelection() {
    const nlohmann::json selected = selection();
    const std::string kind = stringValue(selectedEntry(), "kind");
    const auto field = kind == "unix" ? "path" : kind == "rfcomm" ? "address" : "host";
    if (kind == "stdio" && !selected.contains("command") && !selectedEntry().contains("identity")) {
        errorLabel->setText(QStringLiteral("Enter a bridge command."));
        errorLabel->show();
        command->setFocus();
    } else if (kind != "stdio" && stringValue(selected, field).empty()) {
        errorLabel->setText(QStringLiteral("Enter a connection endpoint."));
        errorLabel->show();
    } else if (kind == "websocket" && !stringValue(selected, "webSocketPath").starts_with('/')) {
        errorLabel->setText(QStringLiteral("The WebSocket path must start with '/'."));
        errorLabel->show();
    } else {
        accept();
    }
}

} // namespace codexui::codex
