// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/ConnectionDialog.h"

#include "codex/ui/UiStyle.h"

#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QtCore/qobjectdefs.h>
#include <map>
#include <nlohmann/detail/json_ref.hpp>
#include <qchar.h>
#include <qcombobox.h>
#include <qlist.h>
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
  setMinimumWidth(460);

  auto *root = new QVBoxLayout(this);
  root->setContentsMargins(24, 22, 24, 20);
  root->setSpacing(14);
  root->addWidget(dialogLabel(QStringLiteral("Bridge connection"), "heading"));
  root->addWidget(dialogLabel(
      QStringLiteral(
          "Command-line and SNode.C configuration provide the startup "
          "defaults. These values override the current CodexUI session only."),
      "muted"));

  auto *form = new QFormLayout;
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
  if (selectedIndex >= 0)
    transport->setCurrentIndex(selectedIndex);
  form->addRow(QStringLiteral("Transport"), transport);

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
  webSocketPathLabel = new QLabel(QStringLiteral("WebSocket path"));
  form->addRow(webSocketPathLabel, webSocketPath);
  root->addLayout(form);

  tlsNotice =
      dialogLabel(QStringLiteral("TLS certificates and verification continue "
                                 "to use the effective SNode.C configuration."),
                  "meta");
  root->addWidget(tlsNotice);
  errorLabel = dialogLabel({}, "meta");
  errorLabel->setProperty("tone", "danger");
  errorLabel->hide();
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
    if (kind == "unix") {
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
    return result;
}

void ConnectionDialog::loadTransport() {
    const auto selected = selectedEntry();
    const std::string kind = stringValue(selected, "kind");
    addressLabel->setVisible(kind != "stdio");
    address->parentWidget()->setVisible(kind != "stdio");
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
    port->setRange(bluetooth ? 1 : 1, bluetooth ? 30 : 65535);
    port->setValue(selected.value(bluetooth ? "channel" : "port", 1));
    port->setVisible(network || bluetooth);
    portLabel->setVisible(network || bluetooth);
    const bool webSocket = kind == "websocket";
    webSocketPath->setText(text(stringValue(selected, "webSocketPath")));
    webSocketPath->setVisible(webSocket);
    webSocketPathLabel->setVisible(webSocket);
    tlsNotice->setVisible(selected.value("tls", false));
    errorLabel->hide();
}

void ConnectionDialog::acceptSelection() {
    const nlohmann::json selected = selection();
    const std::string kind = stringValue(selectedEntry(), "kind");
    const auto field = kind == "unix" ? "path" : kind == "rfcomm" ? "address" : "host";
    if (kind != "stdio" && stringValue(selected, field).empty()) {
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
