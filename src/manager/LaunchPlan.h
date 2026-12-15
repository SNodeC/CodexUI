// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#pragma once
#include "manager/Profile.h"

#include <QtCore/qcompare.h>
#include <qcontainerfwd.h>
#include <qlist.h>
#include <qmap.h>
#include <qstring.h>
#include <qswap.h>
#include <utility>

namespace codexui::manager {
    struct Command {
        QString program;
        QStringList arguments;
        QMap<QString, QString> environment;
        QString workingDirectory;
        [[nodiscard]] QString shell() const;
    };
    struct Component {
        QString name;
        Host host;
        QString unit;
        Command command;
        QString homeLock{};
        [[nodiscard]] Command launchCommand() const;
        [[nodiscard]] Command configurationCheck() const;
        [[nodiscard]] bool acceptsConfiguration(int code, const QString& output) const;
    };
    struct LaunchPlan {
        QVector<Component> backends;
        Component ui, child;
        Command probe;
        [[nodiscard]] static LaunchPlan forProfile(const Profile& profile);
        [[nodiscard]] QString instructions(const Profile& profile) const;
    };
    [[nodiscard]] QString frontendInstance(const QString& prefix, const QString& transport);
    [[nodiscard]] Command onHost(const Host& host, Command command);
    [[nodiscard]] Command serviceCommand(const Component& component, const QString& action);
    [[nodiscard]] Command serviceStart(const Component& component);
    [[nodiscard]] Command serviceLogs(const Component& component);
} // namespace codexui::manager
