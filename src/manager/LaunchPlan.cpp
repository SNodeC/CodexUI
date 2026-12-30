// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "manager/LaunchPlan.h"

#include "manager/Profile.h"

#include <QRegularExpression>
#include <qchar.h>
#include <qtenvironmentvariables.h>
#include <qtypeinfo.h>
#include <string>
#include <utils/CLI11.hpp>

namespace codexui::manager {
    QString frontendInstance(const QString& prefix, const QString& transport) {
        return transport == "unix" && prefix == "codex-bridge" ? prefix : prefix + '-' + transport;
    }
    namespace {
        const QStringList retry{
            "socket", "--retry=true", "--retry-tries=120", "--retry-limit=1", "--retry-timeout=0.25", "--reconnect=true"};
        void endpointArguments(QStringList& args, const Endpoint& e, bool server) {
            const bool tls = e.security == "tls";
            if (server && tls) {
                args << "tls" << "--cert" << e.certificate << "--cert-key" << e.privateKey;
            } else if (tls) {
                args << "tls" << "--ca-cert-dir-use-default=true";
                if (!e.caCertificate.isEmpty()) {
                    args << "--ca-cert" << e.caCertificate;
                }
                if (!e.serverName.isEmpty()) {
                    args << "--sni" << e.serverName;
                }
            }
            args << (server ? "local" : "remote");
            if (e.transport == "unix") {
                args << "--sun-path" << e.socketPath;
            } else if (e.transport == "rfcomm") {
                args << "--host" << (server ? e.bindAddress() : e.host) << "--channel" << QString::number(e.channel);
            } else {
                args << "--host" << (server ? e.bindAddress() : e.host) << "--port" << QString::number(e.port);
            }
        }
        Command frontendCommand(const Profile& p, const QString& program, const QString& prefix, bool probe) {
            Command c{program, {"--config-file", probe ? p.probeConfig : "/dev/null"}, {}, {}};
            c.arguments << prefix;
            if (probe) {
                c.arguments << "--json";
            } else {
                c.arguments << "--managed=true";
            }
            if (p.frontend.transport == "ws") {
                c.arguments << "--bridge-websocket-endpoint" << p.frontend.webSocketPath;
            }
            if (p.frontend.transport != "unix") {
                c.arguments << prefix + "-unix" << "--disabled=true";
            }
            c.arguments << frontendInstance(prefix, p.frontend.instance()) << "--disabled=false";
            if (probe) {
                c.arguments << retry;
            }
            if (!p.privateBridge()) {
                endpointArguments(c.arguments, p.frontend, false);
            }
            return c;
        }
    } // namespace
    QString Command::shell() const {
        QStringList parts;
        if (!environment.isEmpty()) {
            parts << "env";
            for (auto it = environment.cbegin(); it != environment.cend(); ++it) {
                parts << quote(it.key() + '=' + it.value());
            }
        }
        parts << quote(program);
        for (const auto& arg : arguments) {
            parts << quote(arg);
        }
        return (workingDirectory.isEmpty() ? QString{} : "cd " + quote(workingDirectory) + " && ") + parts.join(' ');
    }
    Command onHost(const Host& host, Command c) {
        if (!host.sshTarget.isEmpty()) {
            QStringList args{"-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "-o", "StrictHostKeyChecking=yes"};
            if (!host.identityFile.isEmpty()) {
                args << "-i" << host.identityFile;
            }
            args << "--" << host.sshTarget << c.shell();
            c = {"ssh", args, {}, {}};
        }
        return c;
    }
    Command Component::launchCommand() const {
        Command launch = command;
        if (!homeLock.isEmpty()) {
            // KillMode=mixed sends SIGTERM to the main process. Keep that PID when acquiring the lock.
            launch.program = "flock";
            launch.arguments = QStringList{"--nonblock", "--no-fork", "--", homeLock, command.program} + command.arguments;
        }
        return launch;
    }
    Command Component::configurationCheck() const {
        Command check = command;
        check.arguments = name == "App-server" ? QStringList{"app-server", "--help"} : QStringList{"-S"} + check.arguments;
        if (name == "CodexUI") {
            check.environment.insert({{"QT_QPA_PLATFORM", "offscreen"}, {"LC_ALL", "C.UTF-8"}});
        }
        return onHost(host, check);
    }
    bool Component::acceptsConfiguration(int code, const QString& output) const {
        bool accepted = name == "App-server" ? code == 0 && output.contains("--listen")
                                             : (code == 0 || code == 2) && output.startsWith("#@ snodec.meta begin document\n") &&
                                                   output.contains("snodec.config.comment-meta");
        if (accepted && name == "Bridge") {
            const auto enabled = output.split('\n').filter(QRegularExpression("^codex-bridge(-[a-z0-9-]+)?\\.disabled=false$"));
            const QString child = "codex-bridge-stdio.disabled=false";
            accepted = unit.isEmpty() ? enabled == QStringList{child} && output.contains("\ncodex-bridge.disabled=true\n") &&
                                            !output.contains("\ncodex-bridge-stdio.local.")
                                      : !enabled.contains(child);
        }
        return accepted;
    }
    Command serviceStart(const Component& c) {
        QStringList args{"--user",
                         "--quiet",
                         "--collect",
                         "--service-type=exec",
                         "--unit=" + c.unit,
                         "--description=CodexManager " + c.unit,
                         "--property=KillMode=mixed",
                         "--property=TimeoutStopSec=15s"};
        if (!c.command.workingDirectory.isEmpty()) {
            args << "--working-directory=" + c.command.workingDirectory;
        }
        for (auto i = c.command.environment.cbegin(); i != c.command.environment.cend(); ++i) {
            args << "--setenv=" + i.key() + '=' + i.value();
        }

        // Pass literal arguments through systemd's ExecStart expansion, including on Bookworm.
        auto launch = c.launchCommand();
        launch.arguments.replaceInStrings("$", "$$");
        args << "--" << launch.program << launch.arguments;
        return onHost(c.host, {"systemd-run", args, {}, {}});
    }
    Command serviceCommand(const Component& c, const QString& action) {
        QStringList args{"--user", action};
        if (action == "show") {
            args << "--property=LoadState" << "--property=ActiveState" << "--property=MainPID" << "--property=Description";
        }
        args << "--" << c.unit;
        return onHost(c.host, {"systemctl", args, {}, {}});
    }
    Command serviceLogs(const Component& c) {
        return onHost(c.host, {"journalctl", {"--user", "--unit=" + c.unit, "--lines=100", "--no-pager", "--output=short-iso"}, {}, {}});
    }
    LaunchPlan LaunchPlan::forProfile(const Profile& p) {
        LaunchPlan plan;
        if (p.provider.transport != "stdio") {
            Command app{p.appServerExecutable, {"app-server", "--listen"}, p.appServer.environment, p.appServer.workingDirectory};
            app.environment.insert("CODEX_HOME", p.codexHome);
            if (p.provider.transport == "unix") {
                app.arguments << "unix://" + p.provider.socketPath;
            } else {
                const auto host = p.provider.bindAddress();
                app.arguments << "ws://" + (host.contains(':') ? '[' + host + ']' : host) + ':' + QString::number(p.provider.port);
            }
            plan.backends.push_back({"App-server", p.appServer, p.unit("appserver"), app});
        }
        Command bridge{p.bridgeExecutable,
                       {"--config-file", p.bridgeConfig, "--daemonize=false", "codex", "--app-server-transport", p.provider.instance()},
                       p.bridge.environment,
                       p.bridge.workingDirectory};
        const auto& web = p.frontend.transport == "ws" ? p.frontend : p.browser;
        if (web.transport == "ws") {
            bridge.arguments << "--bridge-websocket-endpoint" << web.webSocketPath;
        }
        if (p.provider.transport == "stdio") {
            bridge.arguments << "--app-server-executable" << p.appServerExecutable << "--codex-home" << p.codexHome;
        } else {
            bridge.arguments << "codex-bridge-app-server-" + p.provider.instance() << retry;
            endpointArguments(bridge.arguments, p.provider, false);
        }
        if (p.frontend.transport != "unix") {
            bridge.arguments << "codex-bridge" << "--disabled=true";
        }
        for (const auto* endpoint : {&p.frontend, &p.browser}) {
            if (endpoint->transport != "disabled") {
                bridge.arguments << frontendInstance("codex-bridge", endpoint->instance()) << "--disabled=false";
                if (endpoint->transport != "stdio") {
                    endpointArguments(bridge.arguments, *endpoint, true);
                }
            }
        }
        auto ui = frontendCommand(p, p.uiExecutable, "codex-ui", false);
        if (p.privateBridge()) {
            plan.child = {"Bridge", {}, {}, bridge};
            // ConfigProgram::setExec uses CLI11 double-quoted arguments, not shell quoting.
            const auto encoded = CLI::detail::join(
                QStringList{bridge.program} + bridge.arguments,
                [](const QString& argument) {
                    return '"' + CLI::detail::add_escaped_characters(argument.toStdString()) + '"';
                },
                " ");
            ui.arguments << "remote" << "--exec" << QString::fromStdString(encoded);
        } else {
            plan.backends.push_back({"Bridge", p.bridge, p.unit("bridge"), bridge});
            plan.probe = frontendCommand(p, p.probeExecutable, "codex-controller", true);
        }
        ui.environment = {{"CODEXUI_PROFILE_ID", p.id},
                          {"CODEXUI_PROFILE_NAME", p.name},
                          {"CODEXUI_PROFILE_ACCENT", accentColor(p.accent)},
                          {"CODEXUI_MANAGER_SOCKET", p.runtimeSocket()},
                          {"CODEXUI_SETTINGS_DIRECTORY", p.settingsDirectory()}};
        for (const auto& key : {"DISPLAY",
                                "WAYLAND_DISPLAY",
                                "XDG_RUNTIME_DIR",
                                "DBUS_SESSION_BUS_ADDRESS",
                                "XAUTHORITY",
                                "QT_QPA_PLATFORM",
                                "QT_SCALE_FACTOR"}) {
            if (qEnvironmentVariableIsSet(key)) {
                ui.environment.insert(QString::fromLatin1(key), qEnvironmentVariable(key));
            }
        }
        plan.ui = {"CodexUI", Host{}, p.unit("ui"), ui};
        auto& owner = plan.backends.isEmpty() ? plan.ui : plan.backends.first();
        owner.homeLock = p.codexHome + "/.codexmanager-runtime.lock";
        return plan;
    }
    QString LaunchPlan::instructions(const Profile& p) const {
        QString result = "PROFILE: " + p.name + "\n\nCommands below use a POSIX shell. Paths belong to the named host.\n";
        result += "Managed components require systemd user services. Remote management additionally requires noninteractive SSH and a "
                  "verified host key.\n";
        result += "For unattended remote services, ensure the remote user service manager remains running after logout (ask the host "
                  "administrator about loginctl enable-linger).\n";
        result += "Use Account / Sign in in CodexManager after connecting the backend. Device-code login works for local and remote "
                  "app-servers. Browser login requires the callback on the app-server host. Credentials remain with that app-server. "
                  "Fallback commands below run on the app-server host with the selected CODEX_HOME.\n\n";
        result += "APP-SERVER HOME — " + p.appServerHost().label() + "\n";
        result += Command{"mkdir", {"-p", "-m", "700", p.codexHome}, {}, {}}.shell() + "\n";
        for (const auto& args :
             {QStringList{"login"}, QStringList{"login", "--device-auth"}, QStringList{"login", "status"}, QStringList{"logout"}}) {
            result += Command{p.appServerExecutable, args, {{"CODEX_HOME", p.codexHome}}, {}}.shell() + "\n";
        }
        result += "Choose one login method; status checks the account, logout signs out.\n\n";
        if (p.provider.transport == "stdio") {
            result += "APP-SERVER: owned and started by the bridge over stdio. Do not start a second app-server for this profile.\n\n";
        }
        for (const auto& c : backends) {
            result += c.name.toUpper() + " — " + c.host.label() + " — " + ownershipLabel(c.host.ownership) + "\n";
            result += "Manual foreground launch on that host:\n" + c.launchCommand().shell() + "\nStop a foreground launch with Ctrl+C.\n";
            if (c.host.ownership != Ownership::External) {
                result += "Manager launch (run on this machine):\n" + serviceStart(c).shell() + "\n";
                result += "Verify owned service:\n" + serviceCommand(c, "show").shell() + "\n";
                result += "Stop owned service:\n" + serviceCommand(c, "stop").shell() + "\n";
                result += "Read owned service logs:\n" + serviceLogs(c).shell() + "\n";
            }
            result += '\n';
        }
        if (p.privateBridge()) {
            result += "CodexUI starts its bridge over stdio. Closing the window stops that bridge. No separate probe can connect.\n\n";
        } else {
            result += "VERIFY BRIDGE PROTOCOL — this machine\n" + probe.shell() + "\n";
            result += "Expect client.connection connected and bridge.provider ready. Release diagnostic control before quitting.\n\n";
        }
        result += "OPEN CODEXUI — this machine\n" + ui.launchCommand().shell() + "\n\n";
        result += "Network listeners require suitable firewall and access controls. A profile is not an operating-system security "
                  "boundary. Use configured TLS for supported frontend network connections.\n";
        return result;
    }
} // namespace codexui::manager
