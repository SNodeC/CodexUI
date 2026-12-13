// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "codex/ObservationDialog.h"

#include "codex/ui/UiStyle.h"

#include <QCheckBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include <ai/agent/Observation.h>
#include <nlohmann/json.hpp>

namespace codexui::codex {
    ObservationDialog::ObservationDialog(const nlohmann::json& settings, std::function<void(nlohmann::json)> submit, QWidget* parent)
        : QDialog(parent) {
        setWindowTitle(tr("External observations"));
        setObjectName("observationDialog");
        setAttribute(Qt::WA_DeleteOnClose);
        auto* layout = new QVBoxLayout(this);
        auto* heading = new QLabel(tr("MQTT observations"));
        heading->setProperty("kind", "heading");
        layout->addWidget(heading);
        auto* note = new QLabel(tr("One authorized conversation. Switching threads or closing this window keeps the binding. "
                                   "Load by ID adds a readable conversation to Threads. Incoming data grants no permissions."));
        note->setWordWrap(true);
        layout->addWidget(note);
        settingsForm = new QWidget;
        auto* form = new QFormLayout(settingsForm);
        form->setContentsMargins(0, 0, 0, 0);
        const auto line = [&](const char* key, const QString& name) {
            auto* field = new QLineEdit(QString::fromStdString(settings.value(key, "")));
            field->setObjectName(name);
            return field;
        };
        auto* conversation = line("conversation", "eventConversation");
        conversation->setAccessibleName(tr("Conversation ID"));
        auto* load = new QPushButton(tr("Load by ID"));
        load->setMinimumHeight(30);
        auto* row = new QHBoxLayout;
        row->addWidget(conversation);
        row->addWidget(load);
        form->addRow(tr("Conversation"), row);
        auto* server = line("server", "eventServer");
        auto* topic = line("topic", "eventTopic");
        form->addRow(tr("MCP server"), server);
        form->addRow(tr("Exact topic"), topic);
        auto* policy = new UiStyle::ChevronComboBox;
        policy->setObjectName("eventPolicy");
        policy->addItem(tr("Display only"), "display");
        policy->addItem(tr("Insert external context"), "context");
        policy->addItem(tr("Automatically start a turn when idle"), "turn");
        policy->setCurrentIndex(policy->findData(QString::fromStdString(settings.value("policy", "display"))));
        form->addRow(tr("On receipt"), policy);
        const auto limit = [&](const char* key, const QString& label, int low, int high, int value) {
            auto* spin = new QSpinBox;
            spin->setMinimumHeight(24);
            spin->setRange(low, high);
            spin->setValue(settings.value(key, value));
            form->addRow(label, spin);
            return spin;
        };
        const ai::agent::ObservationBinding defaults;
        auto* wait = limit("waitMs", tr("Wait (ms)"), defaults.minWait, defaults.maxWait, defaults.source.waitMs);
        auto* interval = limit("intervalMs", tr("Minimum interval (ms)"), defaults.minInterval, defaults.maxInterval, defaults.intervalMs);
        auto* age = limit("maxAgeMs", tr("Maximum age (ms)"), defaults.minAge, defaults.maxAge, defaults.maxAgeMs);
        auto* size = limit("maxBytes", tr("Maximum bytes"), defaults.minSize, defaults.maxSize, defaults.maxBytes);
        auto* retained = new QCheckBox(tr("Accept retained snapshots"));
        retained->setChecked(settings.value("retained", false));
        form->addRow(retained);
        layout->addWidget(settingsForm);
        state = new QLabel;
        state->setTextFormat(Qt::PlainText);
        state->setObjectName("observationStatus");
        state->setWordWrap(true);
        layout->addWidget(state);
        content = new QPlainTextEdit;
        content->setObjectName("eventPreview");
        content->setReadOnly(true);
        content->setAccessibleName(tr("Latest external observation"));
        content->setPlaceholderText(tr("Latest external observation"));
        layout->addWidget(content, 1);
        auto* buttons = new QHBoxLayout;
        layout->addLayout(buttons);
        const auto button = [&](const QString& label) {
            auto* control = new QPushButton(label);
            control->setMinimumHeight(30);
            control->setAutoDefault(false);
            buttons->addWidget(control);
            return control;
        };
        enable = button(tr("Enable"));
        enable->setProperty("kind", "primary");
        suspend = button(tr("Suspend"));
        resume = button(tr("Resume"));
        disable = button(tr("Disable"));
        buttons->addStretch();
        connect(button(tr("Close")), &QPushButton::clicked, this, &QDialog::close);
        connect(load, &QPushButton::clicked, this, [=] {
            submit({{"action", "load"}, {"conversation", conversation->text().toStdString()}});
        });
        connect(enable, &QPushButton::clicked, this, [=] {
            submit({{"action", "enable"},
                    {"conversation", conversation->text().toStdString()},
                    {"server", server->text().toStdString()},
                    {"topic", topic->text().toStdString()},
                    {"policy", policy->currentData().toString().toStdString()},
                    {"retained", retained->isChecked()},
                    {"waitMs", wait->value()},
                    {"intervalMs", interval->value()},
                    {"maxBytes", size->value()},
                    {"maxAgeMs", age->value()}});
        });
        connect(suspend, &QPushButton::clicked, this, [submit] {
            submit({{"action", "suspend"}});
        });
        connect(resume, &QPushButton::clicked, this, [submit] {
            submit({{"action", "resume"}});
        });
        connect(disable, &QPushButton::clicked, this, [submit] {
            submit({{"action", "disable"}});
        });
        resize(560, 680);
    }

    void ObservationDialog::present(const nlohmann::json& status, bool canControl, const QString& preview) {
        const auto phase = QString::fromStdString(status.value("state", "disabled"));
        const bool disabled = phase == "disabled";
        settingsForm->setEnabled(canControl && disabled);
        enable->setEnabled(canControl && disabled);
        suspend->setEnabled(canControl && !disabled && phase != "suspended");
        resume->setEnabled(canControl && phase == "suspended");
        disable->setEnabled(!disabled);
        auto reason = QString::fromStdString(status.value("reason", ""));
        if (!canControl) {
            reason = tr("Ready provider and controller required");
        }
        QString summary = reason.isEmpty() ? phase : phase + " — " + reason;
        if (!status.empty()) {
            summary += tr("\nReceived %1 · deferred %2 · inserted %3 · turns %4 · completed %5"
                          "\nDropped %6 · stale %7 · refused %8 · uncertain %9")
                           .arg(status.value("accepted", 0ULL))
                           .arg(status.value("deferred", 0ULL))
                           .arg(status.value("inserted", 0ULL))
                           .arg(status.value("started", 0ULL))
                           .arg(status.value("completed", 0ULL))
                           .arg(status.value("dropped", 0ULL))
                           .arg(status.value("stale", 0ULL))
                           .arg(status.value("refused", 0ULL))
                           .arg(status.value("uncertain", 0ULL));
        }
        state->setText(summary);
        if (!canControl || disabled || phase == "suspended") {
            content->clear();
        } else if (content->toPlainText() != preview) {
            content->setPlainText(preview);
        }
    }
} // namespace codexui::codex
