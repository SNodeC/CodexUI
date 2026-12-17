// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "manager/Profile.h"

#include "codex/ui/UiStyle.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <algorithm>
#include <qabstractsocket.h>
#include <qbytearray.h>
#include <qchar.h>
#include <qfiledevice.h>
#include <qiodevice.h>
#include <qjsonvalue.h>
#include <qlogging.h>
#include <qnamespace.h>
#include <qtypeinfo.h>
#include <ranges>

namespace codexui::manager {
    namespace {
        Host readHost(const QJsonObject& json) {
            Host host{Ownership(json.value("ownership").toInt(-1)), {}, {}, {}, {}};
            host.sshTarget = json.value("sshTarget").toString();
            host.identityFile = json.value("identityFile").toString();
            host.workingDirectory = json.value("workingDirectory").toString();
            const auto env = json.value("environment").toObject();
            for (auto it = env.begin(); it != env.end(); ++it) {
                host.environment.insert(it.key(), it.value().toString());
            }
            return host;
        }
        QJsonObject endpointJson(const Endpoint& e) {
            QJsonObject o{{"transport", e.transport}};
            if (!e.family.isEmpty()) {
                o.insert("family", e.family);
                o.insert("port", e.port);
            }
            if (!e.security.isEmpty()) {
                o.insert("security", e.security);
                o.insert("host", e.host);
            }
            if (e.transport == "unix") {
                o.insert("path", e.socketPath);
            } else if (e.transport == "rfcomm") {
                o.insert("channel", e.channel);
            } else if (e.transport == "ws" && !e.webSocketPath.isEmpty()) {
                o.insert("endpoint", e.webSocketPath);
            }
            return o;
        }
        Endpoint readEndpoint(const QJsonObject& j, bool provider, const QJsonObject& options) {
            const auto& d = deploymentDefaults();
            Endpoint e;
            e.transport = j.value("transport").toString(d.value(provider ? "providerTransport" : "bridgeTransport").toString());
            const bool ip = e.transport == "tcp" || e.transport == "ws";
            if (ip) {
                e.family = j.value("family").toString(d.value("family").toString());
            }
            if (ip || e.transport == "rfcomm") {
                e.security = j.value("security").toString(d.value("security").toString());
            }
            const auto mode = transportChoices(provider).value(e.instance()).toObject();
            e.host = j.value("host").toString(mode.value("host").toString());
            e.port = j.value("port").toInt(mode.value("port").toInt());
            e.channel = j.value("channel").toInt();
            e.socketPath = j.value("path").toString();
            e.webSocketPath = j.value("endpoint").toString(mode.value("endpoint").toString());
            e.bindHost = options.value("bindHost").toString();
            e.certificate = options.value("certificate").toString();
            e.privateKey = options.value("privateKey").toString();
            e.caCertificate = options.value("caCertificate").toString();
            e.serverName = options.value("serverName").toString();
            const auto resolved = endpointJson(e);
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!mode.contains(it.key()) || resolved.value(it.key()) != it.value()) {
                    e.transport.clear();
                }
            }
            return e;
        }
        QJsonObject listenerOptions(const Endpoint& e) {
            return {{"bindHost", e.bindHost},
                    {"certificate", e.certificate},
                    {"privateKey", e.privateKey},
                    {"caCertificate", e.caCertificate},
                    {"serverName", e.serverName}};
        }
        bool validProfile(const Profile& profile, const QVector<Profile>& others) {
            return std::ranges::find(others, profile.id, &Profile::id) == others.end() && profile.errors(others).isEmpty();
        }
        QString effectivePath(const Host& host, const QString& path) {
            QString result = QDir::cleanPath(path);
            if (host.key() == "local") {
                const QFileInfo file(path);
                const QString canonical = file.canonicalFilePath();
                if (!canonical.isEmpty()) {
                    result = canonical;
                } else if (!file.canonicalPath().isEmpty()) {
                    result = file.canonicalPath() + '/' + file.fileName();
                }
            }
            return result;
        }
        bool listenersConflict(const Host& a, const Endpoint& x, const Host& b, const Endpoint& y) {
            bool result = false;
            if (a.key() == b.key() && x.transport != "stdio" && y.transport != "stdio") {
                if (x.transport == "unix" || y.transport == "unix") {
                    result = x.transport == y.transport && effectivePath(a, x.socketPath) == effectivePath(b, y.socketPath);
                } else if (x.transport.startsWith("rfcomm") || y.transport.startsWith("rfcomm")) {
                    result = x.transport.startsWith("rfcomm") && y.transport.startsWith("rfcomm") && x.channel == y.channel &&
                             (x.bindAddress() == y.bindAddress() || x.bindAddress() == "00:00:00:00:00:00" ||
                              y.bindAddress() == "00:00:00:00:00:00");
                } else if (x.port == y.port) {
                    const QHostAddress left(x.bindAddress()), right(y.bindAddress());
                    const bool sameFamily = x.family == y.family;
                    const bool wildcard = left == QHostAddress::AnyIPv4 || left == QHostAddress::AnyIPv6 ||
                                          right == QHostAddress::AnyIPv4 || right == QHostAddress::AnyIPv6;
                    result = (sameFamily && (wildcard || x.bindAddress().compare(y.bindAddress(), Qt::CaseInsensitive) == 0 ||
                                             (!left.isNull() && left == right))) ||
                             (!sameFamily && (left == QHostAddress::AnyIPv6 || right == QHostAddress::AnyIPv6));
                }
            }
            return result;
        }
    } // namespace

    QString ownershipLabel(Ownership mode) {
        QString result = QStringLiteral("Invalid ownership");
        switch (mode) {
            case Ownership::Local:
                result = QStringLiteral("Managed locally");
                break;
            case Ownership::Ssh:
                result = QStringLiteral("Managed over SSH");
                break;
            case Ownership::External:
                result = QStringLiteral("Started externally");
                break;
        }
        return result;
    }
    QJsonObject Host::toJson() const {
        QJsonObject env;
        for (auto it = environment.cbegin(); it != environment.cend(); ++it) {
            env.insert(it.key(), it.value());
        }
        return {{"ownership", int(ownership)},
                {"sshTarget", sshTarget},
                {"identityFile", identityFile},
                {"workingDirectory", workingDirectory},
                {"environment", env}};
    }
    QString Host::label() const {
        return sshTarget.isEmpty() ? QStringLiteral("This machine") : sshTarget;
    }
    QString Host::key() const {
        return sshTarget.trimmed().isEmpty() ? QStringLiteral("local") : sshTarget.trimmed().toLower();
    }
    QString quote(const QString& argument) {
        QString escaped = argument;
        escaped.replace('\'', QStringLiteral("'\\''"));
        return '\'' + escaped + '\'';
    }
    const QJsonObject& deploymentDefaults() {
        static const auto defaults = [] {
            QFile resource(":/manager/DeploymentDefaults.json");
            if (!resource.open(QIODevice::ReadOnly)) {
                qFatal("Missing embedded deployment defaults");
            }
            return QJsonDocument::fromJson(resource.readAll()).object();
        }();
        return defaults;
    }
    QString Endpoint::instance() const {
        const bool tls = security == "tls";
        QString name = transport;
        if (transport == "tcp") {
            name = tls ? "tls-" + family : family;
        } else if (transport == "ws") {
            name = (tls ? "wss-" : "websocket-") + family;
        } else if (transport == "rfcomm" && tls) {
            name += "-tls";
        }
        return name;
    }
    QJsonObject transportChoices(bool provider) {
        QJsonObject choices;
        const auto modes = deploymentDefaults().value(provider ? "app-server" : "bridge").toArray();
        for (const auto& mode : modes) {
            const auto o = mode.toObject();
            Endpoint e;
            e.transport = o.value("transport").toString();
            e.family = o.value("family").toString();
            e.security = o.value("security").toString();
            choices.insert(e.instance(), o);
        }
        return choices;
    }
    void Endpoint::select(const QString& instance, bool provider) {
        const auto o = transportChoices(provider).value(instance).toObject();
        transport = o.value("transport").toString(instance == "disabled" ? "disabled" : "");
        family = o.value("family").toString();
        security = o.value("security").toString();
        host = o.value("host").toString();
        port = o.value("port").toInt();
        webSocketPath = o.value("endpoint").toString();
    }
    QStringList frontendTransports() {
        return transportChoices(false).keys();
    }
    QStringList browserTransports() {
        return QStringList{"disabled"} + frontendTransports().filter(QRegularExpression("^w(ss|ebsocket)-"));
    }
    QString transportLabel(const QString& t) {
        QString label = t;
        if (t == "stdio") {
            label = "Stdio · owned child";
        } else if (t == "unix") {
            label = "Unix-domain socket";
        } else if (t != "disabled") {
            const auto mode = transportChoices(false).value(t).toObject();
            label = QStringList{mode.value("transport").toString().toUpper(),
                                mode.value("family").toString(),
                                mode.value("security").toString().toUpper()}
                        .join(' ')
                        .simplified();
        }
        return label;
    }
    QString accentColor(const QString& accent) {
        using namespace UiStyle;
        static const QMap<QString, QString> colors{{"blue", Palette::blue},
                                                   {"green", Palette::green},
                                                   {"purple", Palette::purple},
                                                   {"teal", Palette::teal},
                                                   {"amber", Palette::amber},
                                                   {"orange", Palette::orange}};
        return colors.value(accent, Palette::blue);
    }
    Profile Profile::create(QString name) {
        auto p = fromJson(
            {{"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
             {"bridge", Host{}.toJson()},
             {"deployment",
              QJsonObject{{"bridge", QJsonObject{{"transport", "unix"}}}, {"app-server", QJsonObject{}}, {"controller", QJsonObject{}}}}});
        const QString siblingUi = QCoreApplication::applicationDirPath() + "/codex-ui";
        if (QFileInfo(siblingUi).isExecutable()) {
            p.uiExecutable = siblingUi;
        }
        p.name = name.isEmpty() ? QStringLiteral("New profile") : std::move(name);
        p.frontend.socketPath = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/codexmanager-" + p.id + ".sock";
        p.provider.socketPath = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/codexmanager-" + p.id + "-app.sock";
        return p;
    }
    QString Profile::runtimeSocket() const {
        return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/codexmanager-" + id + "-ui.sock";
    }
    QString Profile::settingsDirectory() const {
        return QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) + "/profiles/" + id;
    }
    QString Profile::unit(const QString& component) const {
        return "codexmanager-" + id + '-' + component + ".service";
    }
    QJsonObject Profile::toJson() const {
        auto listener = endpointJson(frontend);
        listener.insert("command", bridgeExecutable);
        if (!bridgeConfig.isEmpty()) {
            listener.insert("config", bridgeConfig);
        }
        auto server = endpointJson(provider);
        server.insert("command", appServerExecutable);
        server.insert("codex-home", codexHome);
        QJsonObject deployment{{"bridge", listener}, {"app-server", server}};
        QJsonObject profile{{"id", id},
                            {"name", name},
                            {"description", description},
                            {"accent", accent},
                            {"uiExecutable", uiExecutable},
                            {"shareInstructions", shareInstructions},
                            {"browserAddress", browserAddress}};
        if (!privateBridge()) {
            QJsonObject controller{{"command", probeExecutable}};
            if (!probeConfig.isEmpty()) {
                controller.insert("config", probeConfig);
            }
            deployment.insert("controller", controller);
            profile.insert("bridge", bridge.toJson());
            profile.insert("frontend", listenerOptions(frontend));
            if (browser.transport != "disabled") {
                profile.insert("browser", endpointJson(browser));
                profile.insert("browserOptions", listenerOptions(browser));
            }
        }
        if (provider.transport != "stdio") {
            profile.insert("appServer", appServer.toJson());
            profile.insert("provider", QJsonObject{{"bindHost", provider.bindHost}});
        }
        profile.insert("deployment", deployment);
        return profile;
    }
    Profile Profile::fromJson(const QJsonObject& j) {
        Profile p;
        const auto& defaults = deploymentDefaults();
        const auto deployment = j.value("deployment").toObject();
        auto listener = deployment.value("bridge").toObject();
        auto server = deployment.value("app-server").toObject();
        auto controller = deployment.value("controller").toObject();
        const auto option = [](QJsonObject& object, const QString& name, const QString& fallback) {
            return object.contains(name) ? object.take(name).toString() : fallback;
        };
        p.id = j.value("id").toString();
        p.name = j.value("name").toString();
        p.description = j.value("description").toString();
        p.accent = j.value("accent").toString("blue");
        p.uiExecutable = j.value("uiExecutable").toString("codex-ui");
        p.bridgeExecutable = option(listener, "command", defaults.value("bridgeCommand").toString());
        p.bridgeConfig = option(listener, "config", "/dev/null");
        p.appServerExecutable = option(server, "command", defaults.value("appCommand").toString());
        p.codexHome = option(server, "codex-home", QDir::homePath() + "/.codex-" + p.id.left(8));
        p.probeExecutable = option(controller, "command", defaults.value("probeCommand").toString());
        p.probeConfig = option(controller, "config", "/dev/null");
        p.frontend = readEndpoint(listener, false, j.value("frontend").toObject());
        p.provider = readEndpoint(server, true, j.value("provider").toObject());
        p.bridge = p.privateBridge() ? Host{} : readHost(j.value("bridge").toObject());
        p.appServer = p.provider.transport == "stdio" ? Host{} : readHost(j.value("appServer").toObject());
        if (j.contains("browser")) {
            p.browser = readEndpoint(j.value("browser").toObject(), false, j.value("browserOptions").toObject());
        }
        p.browserAddress = j.value("browserAddress").toString();
        p.shareInstructions = j.value("shareInstructions").toBool();
        if (!deployment.value("bridge").isObject() || !deployment.value("app-server").isObject() || !controller.isEmpty() ||
            deployment.size() != (p.privateBridge() ? 2 : 3) || (!p.privateBridge() && !deployment.value("controller").isObject()) ||
            (j.contains("browser") && p.browser.transport != "ws") || (j.contains("browserOptions") && !j.contains("browser")) ||
            (p.privateBridge() && (j.contains("bridge") || j.contains("frontend"))) ||
            (p.provider.transport == "stdio" && (j.contains("appServer") || j.contains("provider")))) {
            p.frontend.transport.clear();
        }
        return p;
    }
    QString Profile::browserUrl() const {
        const auto& endpoint = browser.transport == "disabled" ? frontend : browser;
        QString result;
        if (endpoint.transport == "ws") {
            QUrl url;
            url.setScheme(endpoint.security == "tls" ? "https" : "http");
            url.setHost(endpoint.host);
            url.setPort(endpoint.port);
            url.setPath("/");
            if (!browserAddress.isEmpty()) {
                url = QUrl(browserAddress);
            }
            auto connection = url.resolved(QUrl("." + endpoint.webSocketPath));
            connection.setScheme(url.scheme() == "https" ? "wss" : "ws");
            QUrlQuery query;
            query.addQueryItem("bridge", connection.toString());
            url.setQuery(query);
            result = url.toString();
        }
        return result;
    }
    QStringList Profile::errors(const QVector<Profile>& others) const {
        QStringList errors;
        if (!QRegularExpression("^[a-fA-F0-9]{8}-[a-fA-F0-9]{4}-[a-fA-F0-9]{4}-[a-fA-F0-9]{4}-[a-fA-F0-9]{12}$").match(id).hasMatch()) {
            errors << "Profile ID is invalid.";
        }
        if (name.trimmed().isEmpty()) {
            errors << "Enter a profile name.";
        }
        if (!QDir::isAbsolutePath(codexHome)) {
            errors << "CODEX_HOME must be an absolute path on the app-server host.";
        }
        for (const auto* host : {&bridge, &appServer}) {
            if (host == &bridge || provider.transport != "stdio") {
                if (host->ownership != Ownership::Local && host->ownership != Ownership::Ssh && host->ownership != Ownership::External) {
                    errors << "Invalid ownership mode.";
                }
                if (host->ownership == Ownership::Ssh && (host->sshTarget.isEmpty() || host->sshTarget.startsWith('-') ||
                                                          host->sshTarget.contains(QRegularExpression("[\\s\\x00-\\x1f]")))) {
                    errors << "SSH management requires a valid SSH host alias or user@host.";
                }
                if (host->ownership == Ownership::Local && !host->sshTarget.isEmpty()) {
                    errors << "A locally managed component cannot have a remote host.";
                }
                if (!host->workingDirectory.isEmpty() && !QDir::isAbsolutePath(host->workingDirectory)) {
                    errors << "Working directories must be absolute host paths.";
                }
                for (auto i = host->environment.cbegin(); i != host->environment.cend(); ++i) {
                    if (!QRegularExpression("^[A-Za-z_][A-Za-z0-9_]*$").match(i.key()).hasMatch()) {
                        errors << "Invalid environment variable name.";
                    }
                    if (i.key() == "CODEX_HOME" || i.key().startsWith("CODEXUI_")) {
                        errors << "Profile identity and CODEX_HOME are configured by the profile, not its environment overrides.";
                    }
                    if (i.key().contains(QRegularExpression("TOKEN|PASSWORD|SECRET|API_KEY", QRegularExpression::CaseInsensitiveOption))) {
                        errors << "Keep credentials in host authentication/environment stores, not profile metadata.";
                    }
                }
            }
        }
        if (privateBridge() && (bridge.ownership != Ownership::Local || !bridge.workingDirectory.isEmpty() ||
                                !bridge.environment.isEmpty() || browser.transport != "disabled" || !browserAddress.isEmpty())) {
            errors << "A stdio bridge runs with CodexUI and cannot have a separate host, environment or browser listener.";
        }
        if (frontend.transport == "unix" && !bridge.sshTarget.isEmpty()) {
            errors << "CodexUI cannot access a remote Unix socket directly; select a network frontend or provide a local tunnel endpoint.";
        }
        if (provider.transport == "ws" && appServer.ownership == Ownership::Local) {
            errors << "Network app-servers must be started externally or explicitly managed over SSH.";
        }
        if (provider.transport == "unix" && appServer.key() != bridge.key()) {
            errors << "Unix app-server and bridge must be on the same host.";
        }
        if (listenersConflict(bridge, frontend, appServer, provider)) {
            errors << "Bridge and app-server listeners must be distinct.";
        }
        for (const auto* e : {&frontend, &provider, &browser}) {
            const auto mode = transportChoices(e == &provider).value(e->instance()).toObject();
            if (!(e == &browser && e->transport == "disabled") &&
                (mode.isEmpty() || mode.value("transport") != e->transport || mode.value("security").toString() != e->security ||
                 mode.value("family").toString() != e->family)) {
                errors << "Unsupported transport, family or security.";
            }
            if (e->transport == "unix" && (!QDir::isAbsolutePath(e->socketPath) || e->socketPath.toUtf8().size() > 100)) {
                errors << "Unix socket paths must be absolute and at most 100 bytes.";
            }
            const auto limits = deploymentDefaults().value(e->transport == "rfcomm" ? "channel" : "port").toObject();
            const auto number = e->transport == "rfcomm" ? e->channel : e->port;
            if (mode.contains("host") &&
                (e->host.trimmed().isEmpty() || number < limits.value("minimum").toInt() || number > limits.value("maximum").toInt())) {
                errors << "Specify the host and a valid port or RFCOMM channel.";
            }
            for (const auto& address : {e->host, e->bindHost}) {
                const QHostAddress ip(address);
                if (!e->family.isEmpty() && !ip.isNull() && (ip.protocol() == QAbstractSocket::IPv6Protocol) != (e->family == "ipv6")) {
                    errors << "The IP address does not match the selected family.";
                }
            }
            if (e != &provider && e->transport == "ws" && !e->webSocketPath.startsWith('/')) {
                errors << "WebSocket paths must start with /.";
            }
        }
        for (const auto* e : {&frontend, &browser}) {
            if (e->security == "tls") {
                if (bridge.ownership != Ownership::External && (e->certificate.isEmpty() || e->privateKey.isEmpty())) {
                    errors << "A managed TLS bridge requires a certificate and private-key path on its host.";
                }
                if (e == &frontend && e->caCertificate.isEmpty()) {
                    errors << "Configure the local CA certificate used to verify the bridge.";
                }
            }
        }
        if (browser.transport != "disabled") {
            if (!browserTransports().contains(browser.instance()) || browser.instance() == frontend.instance() ||
                (frontend.transport == "ws" && browser.webSocketPath != frontend.webSocketPath)) {
                errors << "Browser access needs a separate WebSocket listener with the same WebSocket path as the frontend.";
            }
            if (listenersConflict(bridge, browser, bridge, frontend) || listenersConflict(bridge, browser, appServer, provider)) {
                errors << "Browser listener conflicts with another component.";
            }
        }
        if (!browserAddress.isEmpty()) {
            const QUrl url(browserAddress);
            if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") || url.host().isEmpty() ||
                !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment() || browserUrl().isEmpty()) {
                errors << "Browser address must be an HTTP(S) URL without credentials, query or fragment, backed by a WebSocket listener.";
            }
        }
        const auto invalid = [](const QString& path) {
            return path.trimmed().isEmpty() || path.contains(QChar::Null);
        };
        if (invalid(uiExecutable) || invalid(bridgeExecutable) || invalid(appServerExecutable) || invalid(bridgeConfig) ||
            (!privateBridge() && (invalid(probeExecutable) || invalid(probeConfig)))) {
            errors << "Executable and native configuration paths must be set.";
        }
        const auto& serverHost = appServerHost();
        for (const Profile& p : others) {
            if (p.id != id) {
                const auto& otherHost = p.appServerHost();
                if (serverHost.key() == otherHost.key() && effectivePath(serverHost, codexHome) == effectivePath(otherHost, p.codexHome)) {
                    errors << "Another profile already uses this host and CODEX_HOME.";
                }
                const QVector<QPair<const Host*, const Endpoint*>> ours{{&bridge, &frontend}, {&bridge, &browser}, {&appServer, &provider}};
                const QVector<QPair<const Host*, const Endpoint*>> theirs{
                    {&p.bridge, &p.frontend}, {&p.bridge, &p.browser}, {&p.appServer, &p.provider}};
                for (const auto& a : ours) {
                    for (const auto& b : theirs) {
                        if (a.second->transport != "disabled" && b.second->transport != "disabled" &&
                            listenersConflict(*a.first, *a.second, *b.first, *b.second)) {
                            errors << "Another profile already uses this component listener.";
                        }
                    }
                }
            }
        }
        errors.removeDuplicates();
        return errors;
    }

    ProfileStore::ProfileStore(QString filePath)
        : path(std::move(filePath)) {
    }
    QVector<Profile> ProfileStore::decode(const QJsonObject& document, QString* error) {
        error->clear();
        QVector<Profile> result;
        if (document.value("version").toInt() != Version || !document.value("profiles").isArray()) {
            *error = "Invalid or unsupported profile-store format; the file was not modified.";
        } else {
            const auto array = document.value("profiles").toArray();
            for (auto it = array.cbegin(); error->isEmpty() && it != array.cend(); ++it) {
                Profile profile = Profile::fromJson(it->toObject());
                if (validProfile(profile, result)) {
                    result.push_back(std::move(profile));
                } else {
                    *error = "Invalid or duplicate stored profile: " + profile.name;
                    result.clear();
                }
            }
        }
        return result;
    }
    QVector<Profile> ProfileStore::load(QString* error) const {
        error->clear();
        QFile file(path);
        QVector<Profile> result;
        if (file.exists()) {
            if (file.open(QIODevice::ReadOnly)) {
                result = decode(QJsonDocument::fromJson(file.readAll()).object(), error);
            } else {
                *error = file.errorString();
            }
        }
        return result;
    }
    bool ProfileStore::save(const QVector<Profile>& profiles, QString* error) const {
        error->clear();
        QVector<Profile> checked;
        QJsonArray array;
        for (auto it = profiles.cbegin(); error->isEmpty() && it != profiles.cend(); ++it) {
            const Profile& profile = *it;
            if (!validProfile(profile, checked)) {
                *error = "Invalid or duplicate profile: " + profile.name;
            } else {
                checked.push_back(profile);
                array.append(profile.toJson());
            }
        }
        if (error->isEmpty()) {
            if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
                *error = "Cannot create profile-store directory.";
            } else {
                QSaveFile f(path);
                if (!f.open(QIODevice::WriteOnly)) {
                    *error = f.errorString();
                } else {
                    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
                    const auto bytes = QJsonDocument(QJsonObject{{"version", Version}, {"profiles", array}}).toJson();
                    if (f.write(bytes) != bytes.size() || !f.commit()) {
                        *error = f.errorString();
                    }
                }
            }
        }
        return error->isEmpty();
    }
} // namespace codexui::manager
