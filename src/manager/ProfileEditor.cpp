// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "manager/ProfileEditor.h"

#include "manager/ManagerController.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QtCore/qcompare.h>
#include <QtCore/qobjectdefs.h>
#include <initializer_list>
#include <optional>
#include <qabstractitemmodel.h>
#include <qbytearray.h>
#include <qchar.h>
#include <qdebug.h>
#include <qdialog.h>
#include <qflags.h>
#include <qframe.h>
#include <qlabel.h>
#include <qlayout.h>
#include <qlayoutitem.h>
#include <qmap.h>
#include <qminmax.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qstring.h>
#include <qswap.h>
#include <qtpreprocessorsupport.h>
#include <qtypeinfo.h>
#include <qvariant.h>
#include <qwidget.h>
#include <utility>

namespace codexui::manager {
    namespace {
        QWidget* page(QTabWidget* tabs, const QString& name, QVBoxLayout** layout) {
            auto* area = new QScrollArea(tabs);
            area->setWidgetResizable(true);
            area->setFrameShape(QFrame::NoFrame);
            auto* widget = new QWidget(area);
            *layout = new QVBoxLayout(widget);
            (*layout)->setContentsMargins(20, 20, 20, 20);
            (*layout)->setSpacing(18);
            area->setWidget(widget);
            tabs->addTab(area, name);
            return widget;
        }
        QLineEdit* line(QFormLayout* form,
                        const QString& label,
                        QString& value,
                        QVector<std::function<void(Profile&)>>& readers,
                        const QString& placeholder = {},
                        std::optional<QFileDialog::FileMode> localSelection = std::nullopt,
                        QList<QPushButton*>* hostPaths = nullptr) {
            auto* edit = new QLineEdit(value, form->parentWidget());
            edit->setPlaceholderText(placeholder);
            edit->setAccessibleName(label);
            if (localSelection) {
                auto* row = new QWidget(form->parentWidget());
                auto* layout = new QHBoxLayout(row);
                layout->setContentsMargins(0, 0, 0, 0);
                auto* browse = new QPushButton("Browse local…", row);
                browse->setAccessibleName("Choose local " + label);
                browse->setToolTip(browse->accessibleName());
                if (hostPaths) {
                    hostPaths->push_back(browse);
                }
                layout->addWidget(edit, 1);
                layout->addWidget(browse);
                QWidget::setTabOrder(edit, browse);
                auto* caption = new QLabel(label);
                caption->setBuddy(edit);
                form->addRow(caption, row);
                QObject::connect(browse, &QPushButton::clicked, edit, [edit, label, mode = *localSelection] {
                    auto* dialog = new QFileDialog(edit, "Choose local " + label, edit->text());
                    dialog->setAttribute(Qt::WA_DeleteOnClose);
                    dialog->setWindowModality(Qt::WindowModal);
                    dialog->setFileMode(mode);
                    dialog->setAcceptMode(mode == QFileDialog::AnyFile ? QFileDialog::AcceptSave : QFileDialog::AcceptOpen);
                    dialog->setFilter(dialog->filter() | QDir::System);
                    dialog->setOption(QFileDialog::ShowDirsOnly, mode == QFileDialog::Directory);
                    dialog->setSupportedSchemes({"file"});
                    QObject::connect(dialog, &QFileDialog::fileSelected, edit, &QLineEdit::setText);
                    dialog->open();
                });
            } else {
                form->addRow(label, edit);
            }
            readers.push_back([edit, &value](Profile&) {
                value = edit->text().trimmed();
            });
            return edit;
        }
    } // namespace
    ProfileEditor::ProfileEditor(Profile p, QVector<Profile> others, QWidget* parent)
        : ScrollFormDialog(parent)
        , profile_(std::move(p))
        , others_(std::move(others)) {
        setWindowTitle("Configure profile");
        resize(780, 700);

        auto* layout = new QVBoxLayout(this);
        auto* heading = UiStyle::makeLabel("Make room for another way of working", "panelHeader", this);
        layout->addWidget(heading);
        auto* tabs = new QTabWidget(this);
        layout->addWidget(tabs, 1);
        QVBoxLayout* content;
        QList<QPushButton*> bridgePaths, appPaths;
        auto* identity = page(tabs, "Identity", &content);
        auto* form = new QFormLayout;
        form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
        content->addLayout(form);
        line(form, "Name", profile_.name, readers_);
        auto* description = new UiStyle::DialogTextEdit(identity);
        description->setPlainText(profile_.description);
        description->setAccessibleName("Description");
        description->setMaximumHeight(110);
        description->setTabChangesFocus(true);
        form->addRow("Description", description);
        readers_.push_back([this, description](Profile&) {
            profile_.description = description->toPlainText().trimmed();
        });
        line(form, "CODEX_HOME", profile_.codexHome, readers_, "Absolute path on the app-server host", QFileDialog::Directory, &appPaths);
        auto* accent = new QComboBox(identity);
        for (const auto& key : {"blue", "green", "purple", "teal", "amber", "orange"}) {
            accent->addItem(QString::fromLatin1(key), QString::fromLatin1(key));
        }
        accent->setCurrentIndex(accent->findData(profile_.accent));
        form->addRow("Accent", accent);
        readers_.push_back([this, accent](Profile&) {
            profile_.accent = accent->currentData().toString();
        });
        auto* share = new QCheckBox("Link the existing global AGENTS.md for a locally managed home", identity);
        share->setChecked(profile_.shareInstructions);
        content->addWidget(share);
        readers_.push_back([this, share](Profile&) {
            profile_.shareInstructions = share->isChecked();
        });
        content->addWidget(UiStyle::makeLabel(
            "Creating a profile registers its configuration. Starting a locally managed backend creates its home if needed. Existing files "
            "and credentials are never overwritten. Use Setup & startup for authentication and remote preparation.",
            "meta",
            identity));
        content->addStretch();

        auto hostForm = [this](QVBoxLayout* box, Host& host, const QString& title, QString& executable, QList<QPushButton*>& paths) {
            auto* group = new QGroupBox(title, this);
            auto* f = new QFormLayout(group);
            box->addWidget(group);
            auto* ownership = new QComboBox(group);
            for (auto mode : {Ownership::Local, Ownership::Ssh, Ownership::External}) {
                ownership->addItem(ownershipLabel(mode), int(mode));
            }
            ownership->setCurrentIndex(ownership->findData(int(host.ownership)));
            f->addRow("Process ownership", ownership);
            readers_.push_back([ownership, &host](Profile&) {
                host.ownership = Ownership(ownership->currentData().toInt());
            });
            line(f, "Host / SSH alias", host.sshTarget, readers_, "Empty for this machine; user@host or SSH alias for remote");
            line(f,
                 "SSH identity file",
                 host.identityFile,
                 readers_,
                 "Optional local key path; SSH config and agent are also supported",
                 QFileDialog::ExistingFile);
            line(f, "Executable", executable, readers_, {}, QFileDialog::ExistingFile, &paths);
            line(f,
                 "Working directory",
                 host.workingDirectory,
                 readers_,
                 "Optional absolute path on this component's host",
                 QFileDialog::Directory,
                 &paths);
            auto* environment = new QPlainTextEdit(group);
            QStringList variables;
            for (auto it = host.environment.cbegin(); it != host.environment.cend(); ++it) {
                variables << it.key() + '=' + it.value();
            }
            environment->setPlainText(variables.join('\n'));
            environment->setMaximumHeight(110);
            environment->setPlaceholderText("Non-secret KEY=value entries, one per line");
            environment->setAccessibleName(title + " environment");
            f->addRow("Environment", environment);
            readers_.push_back([environment, &host](Profile&) {
                host.environment.clear();
                for (const auto& entry : environment->toPlainText().split('\n')) {
                    const auto separator = entry.indexOf('=');
                    if (!entry.trimmed().isEmpty()) {
                        host.environment.insert(separator > 0 ? entry.left(separator).trimmed() : entry,
                                                separator > 0 ? entry.mid(separator + 1) : QString{});
                    }
                }
            });
            return group;
        };
        auto endpointForm = [this, &bridgePaths, &appPaths](QVBoxLayout* box, Endpoint& e, bool provider, bool browser = false) {
            auto* group = new QGroupBox(browser    ? "Additional browser listener"
                                        : provider ? "Bridge ↔ app-server"
                                                   : "CodexUI ↔ bridge",
                                        this);
            auto* f = new QFormLayout(group);
            box->addWidget(group);
            auto* transport = new QComboBox(group);
            const auto choices = transportChoices(provider);
            for (const auto& key : browser ? browserTransports() : choices.keys()) {
                transport->addItem(transportLabel(key), key);
            }
            transport->setCurrentIndex(transport->findData(e.instance()));
            f->addRow("Transport", transport);
            readers_.push_back([transport, &e, provider](Profile&) {
                e.select(transport->currentData().toString(), provider);
            });
            auto* host = line(f, "Host / Bluetooth address", e.host, readers_);
            line(f, "Bind override", e.bindHost, readers_, "Leave empty to bind the deployment host");
            auto* port = new QSpinBox(group);
            const auto ports = deploymentDefaults().value("port").toObject();
            port->setRange(ports.value("minimum").toInt(), ports.value("maximum").toInt());
            port->setValue(e.port);
            f->addRow("Port", port);
            readers_.push_back([port, &e](Profile&) {
                e.port = port->value();
            });
            line(f, "Unix socket", e.socketPath, readers_, {}, QFileDialog::AnyFile, provider ? &appPaths : &bridgePaths);
            auto* path = line(f, "WebSocket path", e.webSocketPath, readers_);
            if (!provider) {
                line(f, "Bridge TLS certificate", e.certificate, readers_, "Path on bridge host", QFileDialog::ExistingFile, &bridgePaths);
                line(f, "Bridge TLS private key", e.privateKey, readers_, "Path on bridge host", QFileDialog::ExistingFile, &bridgePaths);
                line(f, "Client CA certificate", e.caCertificate, readers_, "Local trust anchor", QFileDialog::ExistingFile);
                line(f, "TLS server name (SNI)", e.serverName, readers_);
                auto* channel = new QSpinBox(group);
                const auto channels = deploymentDefaults().value("channel").toObject();
                channel->setRange(channels.value("minimum").toInt(), channels.value("maximum").toInt());
                channel->setValue(e.channel);
                f->addRow("RFCOMM channel", channel);
                readers_.push_back([channel, &e](Profile&) {
                    e.channel = channel->value();
                });
            }
            const auto update = [=](bool changed) {
                const auto mode = choices.value(transport->currentData().toString()).toObject();
                if (changed) {
                    if (host->text().isEmpty() || host->text() == "::1" || host->text() == "127.0.0.1") {
                        host->setText(mode.value("host").toString());
                    }
                    if (port->value() == port->minimum()) {
                        port->setValue(mode.value("port").toInt());
                    }
                    if (path->text().isEmpty()) {
                        path->setText(mode.value("endpoint").toString());
                    }
                }
                f->setRowVisible(1, mode.contains("host"));
                f->setRowVisible(2, mode.contains("host"));
                f->setRowVisible(3, mode.contains("port"));
                f->setRowVisible(4, mode.contains("path"));
                f->setRowVisible(5, mode.contains("endpoint"));
                if (!provider) {
                    for (int i = 6; i <= 9; ++i) {
                        f->setRowVisible(i, mode.value("security") == "tls" && (!browser || i < 8));
                    }
                    f->setRowVisible(10, mode.contains("channel"));
                }
            };
            connect(transport, &QComboBox::currentIndexChanged, group, [update] {
                update(true);
            });
            update(false);
            return transport;
        };
        auto* bridgePage = page(tabs, "Bridge", &content);
        auto* bridgeHost = hostForm(content, profile_.bridge, "Bridge process", profile_.bridgeExecutable, bridgePaths);
        auto* bridgeForm = qobject_cast<QFormLayout*>(bridgeHost->layout());
        line(bridgeForm, "Bridge configuration", profile_.bridgeConfig, readers_, {}, QFileDialog::ExistingFile, &bridgePaths);
        auto* frontendTransport = endpointForm(content, profile_.frontend, false);
        auto* browserTransport = endpointForm(content, profile_.browser, false, true);
        auto* browserForm = new QFormLayout;
        content->addLayout(browserForm);
        line(browserForm,
             "Browser address (optional)",
             profile_.browserAddress,
             readers_,
             "Public HTTP(S) address if different from the listener");
        auto* browserInfo = UiStyle::makeLabel(
            "Leave the second listener disabled to reuse an existing WebSocket frontend. Both listeners use the same WebSocket path.",
            "meta",
            bridgePage);
        content->addWidget(browserInfo);
        content->addStretch();
        auto* serverPage = page(tabs, "App-server", &content);
        auto* provider = endpointForm(content, profile_.provider, true);
        auto* appHost =
            hostForm(content, profile_.appServer, "App-server process (non-stdio modes)", profile_.appServerExecutable, appPaths);
        auto* appInfo = UiStyle::makeLabel("Stdio: the bridge owns its child and uses CODEX_HOME from Identity. The executable below still "
                                           "selects that child. For Unix or network connections, choose who owns the separate app-server. "
                                           "SSH management requires systemd user services and a verified SSH host key.",
                                           "meta",
                                           serverPage);
        content->addWidget(appInfo);
        const auto updateAppHost = [=] {
            const bool owned = frontendTransport->currentData() == "stdio";
            for (int row = 0; row < bridgeForm->rowCount(); ++row) {
                bridgeForm->setRowVisible(row, !owned || row == 3 || row == 6);
            }
            browserTransport->parentWidget()->setVisible(!owned);
            browserForm->setRowVisible(0, !owned);
            browserInfo->setVisible(!owned);
            const bool stdio = provider->currentData() == "stdio";
            bridgeHost->setTitle(owned ? "CodexUI-owned bridge" : "Bridge process");
            appHost->setTitle(stdio ? "Bridge-owned app-server executable (host follows bridge)" : "App-server process");
            auto* form = qobject_cast<QFormLayout*>(appHost->layout());
            for (int row = 0; row < form->rowCount(); ++row) {
                form->setRowVisible(row, !stdio || row == 3);
            }
            const auto local = [](QFormLayout* host) {
                return qobject_cast<QComboBox*>(host->itemAt(0, QFormLayout::FieldRole)->widget())->currentData() ==
                           int(Ownership::Local) &&
                       qobject_cast<QLineEdit*>(host->itemAt(1, QFormLayout::FieldRole)->widget())->text().trimmed().isEmpty();
            };
            for (auto* browse : bridgePaths) {
                browse->setVisible(owned || local(bridgeForm));
            }
            for (auto* browse : appPaths) {
                browse->setVisible((owned && stdio) || local(stdio ? bridgeForm : form));
            }
        };
        connect(frontendTransport, &QComboBox::currentIndexChanged, bridgeHost, updateAppHost);
        connect(provider, &QComboBox::currentIndexChanged, appHost, updateAppHost);
        for (auto* host : {bridgeForm, qobject_cast<QFormLayout*>(appHost->layout())}) {
            connect(qobject_cast<QComboBox*>(host->itemAt(0, QFormLayout::FieldRole)->widget()),
                    &QComboBox::currentIndexChanged,
                    appHost,
                    updateAppHost);
            connect(qobject_cast<QLineEdit*>(host->itemAt(1, QFormLayout::FieldRole)->widget()),
                    &QLineEdit::textChanged,
                    appHost,
                    updateAppHost);
        }
        updateAppHost();
        content->addStretch();
        auto* tools = page(tabs, "Local tools", &content);
        auto* tf = new QFormLayout;
        tf->setRowWrapPolicy(QFormLayout::WrapLongRows);
        content->addLayout(tf);
        auto* uiExecutable = line(tf, "CodexUI executable", profile_.uiExecutable, readers_, {}, QFileDialog::ExistingFile);
        auto* probeExecutable = line(tf, "Readiness client executable", profile_.probeExecutable, readers_, {}, QFileDialog::ExistingFile);
        line(tf, "Readiness client configuration", profile_.probeConfig, readers_, {}, QFileDialog::ExistingFile);
        const auto updateProbe = [=] {
            tf->setRowVisible(1, frontendTransport->currentData() != "stdio");
            tf->setRowVisible(2, frontendTransport->currentData() != "stdio");
        };
        connect(frontendTransport, &QComboBox::currentIndexChanged, tools, updateProbe);
        updateProbe();
        auto* capabilities = UiStyle::makeLabel({}, "body", tools);
        content->addWidget(capabilities);
        auto* discover = new QPushButton("Check installed transports", tools);
        content->addWidget(discover);
        auto* bridge = bridgeForm->itemAt(3, QFormLayout::FieldRole)->widget()->findChild<QLineEdit*>();
        auto* ownership = bridgeHost->findChild<QComboBox*>();
        const QMap<QString, QComboBox*> choices{{"frontend", frontendTransport}, {"browser", browserTransport}, {"provider", provider}};
        const auto invalidate = [=, this] {
            ++revision_;
            for (auto* box : choices) {
                box->setEnabled(false);
            }
            capabilities->setText("Check installed transports after changing executables or ownership.");
        };
        for (auto* edit : {uiExecutable, probeExecutable, bridge}) {
            connect(edit, &QLineEdit::textChanged, this, invalidate);
        }
        connect(ownership, &QComboBox::currentIndexChanged, this, invalidate);
        connect(discover, &QPushButton::clicked, this, [=, this] {
            discover->setEnabled(false);
            capabilities->setText("Checking installed transports…");
            for (const auto& read : readers_) {
                read(profile_);
            }
            ManagerController::discover(this, profile_, [=, this, revision = revision_](const QJsonObject& result) {
                discover->setEnabled(true);
                if (revision == revision_) {
                    for (auto [key, box] : choices.asKeyValueRange()) {
                        const auto available = result.value(key).toArray();
                        auto* model = qobject_cast<QStandardItemModel*>(box->model());
                        for (int i = 0; i < box->count(); ++i) {
                            model->item(i)->setEnabled(available.contains(box->itemData(i).toString()));
                        }
                        box->setEnabled(!available.empty());
                    }
                    capabilities->setText(result.value("supported").toBool() ? "Installed transports checked."
                                                                             : "Check executables and select supported transports.");
                }
            });
        });
        invalidate();
        const auto defaults = Profile::create();
        if (profile_.uiExecutable == defaults.uiExecutable && profile_.bridgeExecutable == defaults.bridgeExecutable &&
            profile_.probeExecutable == defaults.probeExecutable) {
            discover->click();
        }
        content->addWidget(UiStyle::makeLabel("CodexUI reports readiness for its stdio bridge. For a listening bridge, codex-bridge-client "
                                              "checks readiness. Keep credentials outside profiles.",
                                              "meta",
                                              tools));
        content->addStretch();
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, this, [this, frontendTransport] {
            for (const auto& read : readers_) {
                read(profile_);
            }
            if (profile_.privateBridge()) {
                profile_.bridge = {};
                profile_.browser.select("disabled");
                profile_.browserAddress.clear();
            }
            auto errors = profile_.errors(others_);
            if (!frontendTransport->isEnabled() ||
                !(frontendTransport->model()->flags(frontendTransport->model()->index(frontendTransport->currentIndex(), 0)) &
                  Qt::ItemIsEnabled)) {
                errors << "Check installed tools and select a supported frontend transport.";
            }
            if (!errors.isEmpty()) {
                QMessageBox::warning(this, "Profile needs attention", errors.join('\n'));
            } else {
                accept();
            }
        });
    }
    Profile ProfileEditor::profile() const {
        return profile_;
    }
} // namespace codexui::manager
