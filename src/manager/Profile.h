// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#pragma once

#include <QJsonObject>
#include <QMap>
#include <QtCore/qcompare.h>
#include <qcontainerfwd.h>
#include <qlist.h>
#include <qstring.h>
#include <qswap.h>
#include <utility>

namespace codexui::manager {

    enum class Ownership { Local, Ssh, External };

    struct Host {
        Ownership ownership = Ownership::Local;
        QString sshTarget;
        QString identityFile;
        QString workingDirectory;
        QMap<QString, QString> environment;
        [[nodiscard]] QJsonObject toJson() const;
        [[nodiscard]] QString label() const;
        [[nodiscard]] QString key() const;
    };

    [[nodiscard]] const QJsonObject& deploymentDefaults();
    [[nodiscard]] QJsonObject transportChoices(bool provider);

    struct Endpoint {
        QString transport = QStringLiteral("unix");
        QString family, security, host, bindHost;
        int port = 0;
        QString socketPath;
        QString webSocketPath;
        QString certificate;
        QString privateKey;
        QString caCertificate;
        QString serverName;
        int channel = 1;
        [[nodiscard]] QString instance() const;
        void select(const QString& instance, bool provider = false);
        [[nodiscard]] QString bindAddress() const {
            return bindHost.isEmpty() ? host : bindHost;
        }
    };

    struct Profile {
        QString id;
        QString name;
        QString description;
        QString accent = QStringLiteral("blue");
        QString codexHome;
        QString uiExecutable = QStringLiteral("codex-ui");
        QString bridgeExecutable, bridgeConfig, appServerExecutable, probeExecutable, probeConfig;
        Host bridge;
        Host appServer;
        Endpoint frontend;
        Endpoint provider;
        Endpoint browser = [] {
            Endpoint endpoint;
            endpoint.transport = QStringLiteral("disabled");
            return endpoint;
        }();
        QString browserAddress;
        bool shareInstructions = false;

        [[nodiscard]] static Profile create(QString name = {});
        [[nodiscard]] QJsonObject toJson() const;
        [[nodiscard]] static Profile fromJson(const QJsonObject& object);
        [[nodiscard]] QStringList errors(const QVector<Profile>& others = {}) const;
        [[nodiscard]] const Host& appServerHost() const {
            return provider.transport == "stdio" ? bridge : appServer;
        }
        [[nodiscard]] bool privateBridge() const {
            return frontend.transport == "stdio";
        }
        [[nodiscard]] QString browserUrl() const;
        [[nodiscard]] QString runtimeSocket() const;
        [[nodiscard]] QString settingsDirectory() const;
        [[nodiscard]] QString unit(const QString& component) const;
    };

    [[nodiscard]] QStringList frontendTransports();
    [[nodiscard]] QStringList browserTransports();
    [[nodiscard]] QString transportLabel(const QString& transport);
    [[nodiscard]] QString ownershipLabel(Ownership ownership);
    [[nodiscard]] QString accentColor(const QString& accent);
    [[nodiscard]] QString quote(const QString& argument);

    class ProfileStore {
    public:
        static constexpr int Version = 2;
        explicit ProfileStore(QString filePath);
        [[nodiscard]] static QVector<Profile> decode(const QJsonObject& document, QString* error);
        [[nodiscard]] QVector<Profile> load(QString* error) const;
        [[nodiscard]] bool save(const QVector<Profile>& profiles, QString* error) const;
        [[nodiscard]] QString filePath() const {
            return path;
        }

    private:
        QString path;
    };

} // namespace codexui::manager
