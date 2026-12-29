// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "codex/Configuration.h"
#include "codex/FrontendSession.h"
#include "codex/NodeGraphJson.h"
#include "codex/nodegraph/Messages.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ThreadChannels.h"
#include "codex/nodegraph/Value.h"

// Parse SNode.C's emit() declaration before Qt defines the emit macro.
// clang-format off
#include <utils/Config.h>
#include <utils/SubCommand.h>
// clang-format on
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QLocalServer>
#include <QProcess>
#include <QTemporaryDir>
#include <algorithm>
#include <chrono>
#include <compare>
#include <core/SNodeC.h>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <qbytearray.h>
#include <qcontainerfwd.h>
#include <qflags.h>
#include <qlist.h>
#include <qstring.h>
#include <qswap.h>
#include <qtenvironmentvariables.h>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wordexp.h>

namespace {
    using namespace codexui::codex;
    using namespace codexui::nodegraph;
    using namespace std::chrono_literals;

    // This executable is also the private peer. Record startup before any protocol
    // exchange so an accidental launch during inspection cannot go unnoticed.
    int peer(const std::string& mode, const std::string& marker, const std::string& literal) {
        const auto pid = std::to_string(::getpid());
        std::ofstream(marker, std::ios::app) << pid << '\n';
        int result = 0;
        if (literal != "$HOME ; *") {
            result = 91;
        } else if (mode == "exit") {
            result = 42;
        } else {
            if (mode == "escalation") {
                std::signal(SIGTERM, SIG_IGN);
            }
            std::cout << nlohmann::json{{"kind", "bridge.connection"},
                                        {"event", "opened"},
                                        {"connectionId", pid},
                                        {"role", "controller"},
                                        {"seq", 1}}
                      << std::endl;
            std::string line;
            while (std::getline(std::cin, line)) {
            }
            // Stream EOF can precede process completion. A replacement must wait.
            ::close(STDOUT_FILENO);
            std::this_thread::sleep_for(mode == "escalation" ? 30s : 150ms);
        }
        return result;
    }

    bool check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << "FAILED: " << message << '\n';
        }
        return condition;
    }

    // The native display separates its heading from a shell command. Read the
    // arguments, including line continuations, without allowing command substitution.
    std::vector<std::string> displayedArguments(const QByteArray& output) {
        std::vector<std::string> arguments;
        const auto heading = output.indexOf("\n\n");
        if (heading >= 0 && !output.contains('\0')) {
            auto command = output.mid(heading + 2).trimmed();
            // SNode.C 7.0.3 prefixes the displayed command with a shell prompt.
            const QByteArray prompt("command@line:~/> ");
            if (command.startsWith(prompt)) {
                command.remove(0, prompt.size());
            }

            wordexp_t words{};
            const int result = ::wordexp(command.constData(), &words, WRDE_NOCMD | WRDE_UNDEF);
            if (result == 0 && words.we_wordc > 0) {
                arguments.assign(words.we_wordv, words.we_wordv + words.we_wordc);
            }
            if (result == 0 || result == WRDE_NOSPACE) {
                ::wordfree(&words);
            }
        }

        return arguments;
    }

    bool run(const QString& mode, const QString& ui) {
        QTemporaryDir directory;
        const QString program = directory.filePath("brücke with spaces");
        const QString marker = directory.filePath("started children");
        const QString config = directory.filePath("client settings.conf");
        bool ok = check(directory.isValid(), "isolated temporary directory");
        if (mode != "missing") {
            ok &= check(QFile::link(QCoreApplication::applicationFilePath(), program), "peer link");
        }
        const QString command = QString("\"%1\" --peer %2 \"%3\" \"$HOME ; *\"").arg(program, mode, marker);
        QStringList args{"--config-file",
                         "/dev/null",
                         "codex-ui-unix",
                         "--disabled=true",
                         "codex-ui-stdio",
                         "--disabled=false",
                         "remote",
                         "--exec",
                         command,
                         "--term-timeout",
                         "0.5",
                         "--kill-timeout",
                         "0.2"};
        if (mode == "managed") {
            args.insert(2, "codex-ui");
            args.insert(3, "--managed=true");
        } else if (mode == "standalone") {
            args = {"--config-file", "/dev/null", "codex-ui-unix", "remote", "--sun-path", directory.filePath("missing.sock")};
        } else if (mode == "file") {
            qunsetenv("CODEXUI_MANAGER_SOCKET");
            auto duplicate = args;
            duplicate.replace(3, "--disabled=false");
            ok &= check(QProcess::execute(ui, duplicate) == 1, "two enabled transports fail before launch");
            ok &= check(QProcess::execute(ui, args.first(4)) == 1, "zero enabled transports fail before launch");
            ok &= check(QProcess::execute(ui, args.first(6)) == 1, "an enabled stdio instance requires its configured program");
            ok &= check(QProcess::execute(ui, QStringList{"--write-config", config} + args) == 0 && QFile::exists(config),
                        "native codex-ui configuration generation");
            ok &= check(!QFile::exists(marker), "configuration generation does not launch a child");
            args = {"--config-file", config};
        }
        auto* configuration = utils::Config::configRoot.newSubCommand<Configuration>();
        args.prepend(ui);
        std::vector<std::string> arguments;
        std::vector<char*> argv;
        for (const auto& arg : args) {
            arguments.push_back(arg.toStdString());
        }
        for (auto& arg : arguments) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        core::SNodeC::init(static_cast<int>(arguments.size()), argv.data());
        FrontendSession session(*configuration);
        session.start();
        nlohmann::json state;
        std::string notice;
        const auto await = [&](auto ready) {
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            bool matched = false;
            while (!matched && std::chrono::steady_clock::now() < deadline) {
                QCoreApplication::processEvents();
                {
                    auto read = session.nodeGraph().tryRead();
                    const auto connection = read ? read->find({NodeKind::Connection, "connection"}) : NodeRef{};
                    if (connection) {
                        state = jsonFromValue(Value(read->state(connection)->fields));
                        const auto message = read->find({NodeKind::Notice, "local-worker-notice"});
                        notice = message ? exactStringFromValue(valueMember(*read->state(message), "message")) : std::string{};
                        matched = ready();
                    }
                }
                std::this_thread::sleep_for(2ms);
            }
            return matched;
        };
        const auto send = [&](RuntimeActionKind kind, Value::Object payload = {}) {
            RuntimeAction action;
            action.kind = kind;
            action.payload = std::move(payload);
            return check(messageAdmitted(session.sendRuntimeAction(action)), "session admits transport action");
        };
        const auto connected = [&] {
            return state.value("role", "") == "controller" && !state.value("connectionId", "").empty();
        };
        const auto reaped = [](const std::string& pid) {
            return !pid.empty() && !std::filesystem::exists("/proc/" + pid);
        };
        std::string pid;
        if (mode == "missing" || mode == "exit") {
            const bool failed = await([&] {
                return state.value("transportState", "") == "failure";
            });
            ok &= check(failed, "private bridge failure reaches the graph");

            if (failed) {
                // posix_spawnp can report a failed exec directly or through child exit 127.
                const auto detail = state.value("transportDetail", "");
                const bool expected = mode == "missing" ? detail.starts_with("Failed to start private bridge: ") ||
                                                              detail == "Private bridge exited unexpectedly with status 127"
                                                        : detail == "Private bridge exited unexpectedly with status 42";
                ok &= check(expected, ("unexpected private bridge failure: " + detail).c_str());
                ok &= check(state.at("connectionId") == "" && state.at("role") == "", "failed bridge leaves no identity or role");
            }
        } else {
            if (mode == "standalone") {
                ok &= check(await([&] {
                                return state.contains("settings") && state["settings"]["selected"] == "unix" &&
                                       state["settings"]["managed"] == false &&
                                       std::ranges::any_of(state["settings"]["available"], [](const auto& entry) {
                                           return entry.at("key") == "stdio" && !entry.contains("identity");
                                       });
                            }),
                            "unmanaged Unix startup offers stdio before a command exists");
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"transport", Value("stdio")}});
                ok &= check(await([&] {
                                return notice == "Invalid connection settings" && state["settings"]["selected"] == "unix";
                            }) &&
                                !QFile::exists(marker),
                            "a missing command leaves the existing selection intact");
                ok &= send(RuntimeActionKind::ConfigureConnection,
                           {{"transport", Value("stdio")},
                            {"command", Value(command.toStdString())},
                            {"termTimeout", Value(0.5)},
                            {"killTimeout", Value(0.25)}});
            }
            ok &= check(await(connected), "bridge identity arrives through stdio");
            pid = state.value("connectionId", "");
            ok &= check(state.contains("settings") && state["settings"]["selected"] == "stdio" &&
                            state["settings"].dump().find("brücke with spaces") == std::string::npos,
                        "selected transport protects the command");
            if (mode == "managed") {
                ok &= check(state["settings"]["managed"] == true, "managed state reaches the UI");
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"transport", Value("unix")}, {"path", Value("/invalid.sock")}});
                ok &= check(await([&] {
                                return notice == "The bridge is fixed by CodexManager" && state["connectionId"] == pid;
                            }),
                            "the worker rejects a managed endpoint change without stopping the child");
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"saveFile", Value(config.toStdString())}});
                ok &= send(RuntimeActionKind::Reconnect);
                ok &= check(await([&] {
                                return connected() && state.value("connectionId", "") != pid;
                            }) &&
                                !QFile::exists(config) && reaped(pid),
                            "managed reconnect uses the same invocation and rejects configuration export");
                pid = state.value("connectionId", "");
            } else if (mode == "standalone") {
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"saveFile", Value(config.toStdString())}});
                ok &= check(await([&] {
                                return notice == "Configuration saved" && state["connectionId"] == pid;
                            }),
                            "saving the active native configuration does not interrupt the connection");
                QProcess inspect;
                inspect.start(ui, {"--command-line=standard", "--config-file", config});
                const bool finished = inspect.waitForFinished();
                ok &= check(finished && inspect.exitStatus() == QProcess::NormalExit && inspect.exitCode() == 0,
                            "the native parser completes inspection");

                const auto saved = displayedArguments(inspect.readAllStandardOutput());
                const std::vector<std::string> selection{
                    ui.toStdString(), "codex-ui-unix", "--disabled=true", "codex-ui-stdio", "--disabled=false", "remote"};
                // Exactly three pairs must follow this selection. Each required key
                // must supply its own value, in any order within the remote section.
                const bool scoped = saved.size() == selection.size() + 6 && std::equal(selection.begin(), selection.end(), saved.begin());
                ok &= check(scoped, "the native parser restores the executable, selection and remote scope without a managed flag");

                std::vector<std::string> child;
                double term = 0;
                double kill = 0;
                if (scoped) {
                    for (std::size_t i = selection.size(); i < saved.size(); i += 2) {
                        const auto& value = saved[i + 1];
                        if (saved[i] == "--exec") {
                            // The stdio launcher splits this single argument without a shell.
                            child = utils::SubCommand::splitArguments(value);
                        } else if (saved[i] == "--term-timeout") {
                            term = QByteArray::fromStdString(value).toDouble();
                        } else if (saved[i] == "--kill-timeout") {
                            kill = QByteArray::fromStdString(value).toDouble();
                        }
                    }
                }

                ok &= check(term == 0.5 && kill == 0.25, "the native parser restores both stop settings");
                ok &= check(
                    child ==
                        std::vector<std::string>{program.toStdString(), "--peer", mode.toStdString(), marker.toStdString(), "$HOME ; *"},
                    "the child argv preserves the executable, mode, marker and literal argument");
                const auto shared = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ReadOther | QFileDevice::WriteOther;
                ok &= check(!(QFile::permissions(config) & shared), "saved private commands are accessible only to their owner");
            } else if (mode == "lifecycle") {
                ok &= send(RuntimeActionKind::Reconnect);
                ok &= send(RuntimeActionKind::Disconnect);
                ok &= check(await([&] {
                                return state.value("transportState", "") == "disconnected" && reaped(pid);
                            }),
                            "disconnect supersedes reconnect while reaping");
                ok &= send(RuntimeActionKind::Connect);
                ok &= send(RuntimeActionKind::Disconnect);
                ok &= check(await([&] {
                                return state.value("transportState", "") == "disconnected";
                            }),
                            "cancel a deferred launch");
                ok &= send(RuntimeActionKind::Connect);
                ok &= check(await(connected), "connect following cancellation");
                pid = state.value("connectionId", "");
                ok &= send(RuntimeActionKind::Disconnect);
                ok &= send(RuntimeActionKind::Connect);
                ok &= send(RuntimeActionKind::Reconnect);
                ok &= send(RuntimeActionKind::Reconnect);
                ok &= check(await([&] {
                                return connected() && state.value("connectionId", "") != pid;
                            }) &&
                                reaped(pid),
                            "reconnect waits for the old peer to be reaped");
                pid = state.value("connectionId", "");
                ok &= send(RuntimeActionKind::Disconnect);
                ok &= check(await([&] {
                                return state.value("transportState", "") == "disconnected" && reaped(pid);
                            }),
                            "disconnect stops the owned peer");
                ok &= send(RuntimeActionKind::Connect);
                ok &= check(await(connected), "manual connect launches another peer");
                pid = state.value("connectionId", "");
                QLocalServer listener;
                const auto socket = QDir::temp().filePath(QString("bridge-%1.sock").arg(::getpid()));
                ok &= check(listener.listen(socket), "independent Unix socket");
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"transport", Value("unix")}, {"path", Value(socket.toStdString())}});
                ok &= check(await([&] {
                                return listener.hasPendingConnections();
                            }) &&
                                reaped(pid),
                            "switch to independent bridge");
                ok &= send(RuntimeActionKind::ConfigureConnection, {{"transport", Value("stdio")}, {"exec", Value("ignored")}});
                ok &=
                    check(await(connected) && listener.isListening(), "switch back uses the configured program and leaves the listener up");
                pid = state.value("connectionId", "");
            }
        }
        const auto before = std::chrono::steady_clock::now();
        ok &= check(session.shutdown() == 0, "a normal session shutdown reports success");
        if (mode != "exit" && mode != "missing") {
            ok &= check(reaped(pid), "session shutdown joins only after reaping");
        }
        if (mode == "escalation") {
            const auto elapsed = std::chrono::steady_clock::now() - before;
            ok &= check(elapsed >= 600ms && elapsed < 3s, "the native TERM and KILL deadlines govern shutdown");
        }
        std::ifstream launches(marker.toStdString());
        int count = 0;
        while (launches >> pid) {
            ++count;
            ok &= check(reaped(pid), "no unreaped process");
        }
        const int expected = mode == "missing" ? 0 : mode == "lifecycle" ? 5 : mode == "managed" ? 2 : 1;
        ok &= check(count == expected, "exact launch count");
        return ok;
    }
} // namespace

int main(int argc, char** argv) {
    int result = 1;
    if (argc == 5 && std::string_view(argv[1]) == "--peer") {
        result = peer(argv[2], argv[3], argv[4]);
    } else if (argc == 3) {
        QCoreApplication application(argc, argv);
        result = run(argv[1], argv[2]) ? 0 : 1;
    }
    return result;
}
