// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "codex/ui/ProfileWindow.h"
#include "codex/ui/UiStyle.h"
#include "manager/DeletionPlan.h"
#include "manager/LaunchPlan.h"
#include "manager/ManagerController.h"
#include "manager/ManagerWindow.h"
#include "manager/Profile.h"
#include "manager/ProfileEditor.h"
#include "manager/ProfileRuntime.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGroupBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocalSocket>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QStyleOptionComboBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QToolButton>
#include <QUrlQuery>
#include <QtCore/qcompare.h>
#include <algorithm>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <qabstractitemmodel.h>
#include <qaction.h>
#include <qbytearray.h>
#include <qbytearrayview.h>
#include <qchar.h>
#include <qcontainerfwd.h>
#include <qcoreapplication.h>
#include <qcoreevent.h>
#include <qdebug.h>
#include <qfiledevice.h>
#include <qflags.h>
#include <qfontmetrics.h>
#include <qiodevice.h>
#include <qiterator.h>
#include <qjsonobject.h>
#include <qjsonvalue.h>
#include <qlist.h>
#include <qlogging.h>
#include <qmap.h>
#include <qminmax.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qobjectdefs.h>
#include <qpixmap.h>
#include <qpoint.h>
#include <qrect.h>
#include <qregularexpression.h>
#include <qsize.h>
#include <qstring.h>
#include <qstringalgorithms.h>
#include <qstyle.h>
#include <qswap.h>
#include <qtenvironmentvariables.h>
#include <qtest.h>
#include <qtestcase.h>
#include <qtestdata.h>
#include <qtestkeyboard.h>
#include <qtestmouse.h>
#include <qtestsupport_core.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypeinfo.h>
#include <qurl.h>
#include <qvariant.h>
#include <qwidget.h>
#include <string>
#include <type_traits>
#include <utility>

using namespace codexui::manager;
namespace {
    void startConfigurationCheck(QProcess& process, const Component& component) {
        const auto check = component.configurationCheck();
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("LC_ALL", "C");
        for (const auto& [key, value] : check.environment.asKeyValueRange()) {
            environment.insert(key, value);
        }
        process.setProcessEnvironment(environment);
        process.setWorkingDirectory(check.workingDirectory);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(check.program, check.arguments);
    }

    void writeFile(const QString& path, const QByteArray& data, bool executable = false) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) {
            qFatal("Cannot write fixture");
        }
        if (executable) {
            f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        }
    }
    int fixture(const QStringList& arguments) {
        const auto mode = arguments.value(2);
        int result = 0;
        if (arguments.contains("-S")) {
            std::cout << "#@ snodec.meta begin document\n#@ {\"schema\":\"snodec.config.comment-meta\",\"version\":1}\n#@ snodec.meta end "
                         "document\n";
            result = 2;
        } else if (arguments.contains("--help") || arguments.contains("--help=expanded")) {
            if (qEnvironmentVariableIsSet("CODEXMANAGER_SLOW_HELP")) {
                QThread::msleep(200);
            }
            std::cout << "--listen\n--app-server-transport TRANSPORT:{stdio,unix,websocket-ipv4,websocket-ipv6}\n";
            for (const auto& t : frontendTransports()) {
                std::cout << "codex-ui-" << t.toStdString() << " [OPTIONS]\n";
                std::cout << (t == "unix" ? "codex-bridge" : "codex-bridge-" + t.toStdString()) << " [OPTIONS]\n";
                if (t != "stdio") {
                    std::cout << "codex-controller-" << t.toStdString() << " [OPTIONS]\n";
                }
            }
        } else if (mode == "probe" || mode == "provider") {
            const bool provider = mode == "provider";
            if (provider) {
                writeFile(qEnvironmentVariable("CODEXMANAGER_FIXTURES") + "/provider-pid",
                          QByteArray::number(QCoreApplication::applicationPid()));
            } else {
                std::cout << "{\"kind\":\"bridge.connection\",\"event\":\"opened\",\"connectionId\":\"probe\",\"role\":\"controller\"}\n"
                             "{\"kind\":\"bridge.provider\",\"state\":\"ready\"}\n"
                             "{\"kind\":\"bridge.controller\",\"controllerConnectionId\":\"probe\"}\n"
                          << std::flush;
            }
            int releases = 0;
            bool signedIn = qEnvironmentVariable("CODEXMANAGER_AUTH_FIXTURE").startsWith("signed-in");
            QString loginId;
            QString loginType;
            const QString authMode = qEnvironmentVariable("CODEXMANAGER_AUTH_FIXTURE");
            const auto emitPayload = [provider](QJsonObject payload) {
                if (provider) {
                    payload.insert("jsonrpc", "2.0");
                } else {
                    payload = {{"kind", "appserver"}, {"payload", payload}};
                }
                std::cout << QJsonDocument(payload).toJson(QJsonDocument::Compact).constData() << '\n' << std::flush;
            };
            for (std::string line; std::getline(std::cin, line) && line != "quit";) {
                if (line == "acquire") {
                    std::cout << "{\"kind\":\"bridge.controller\",\"controllerConnectionId\":\"probe\"}\n" << std::flush;
                } else if (provider || line.starts_with("raw ")) {
                    const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line.substr(provider ? 0 : 4))).object();
                    const auto method = request.value("method").toString();
                    const auto params = request.value("params").toObject();
                    QJsonObject result;
                    if (method == "initialize") {
                        result = {{"userAgent", "managed-stdio-fixture"}};
                    } else if (method == "thread/list") {
                        result = {{"data", QJsonArray{}}, {"nextCursor", QJsonValue::Null}};
                    } else if (method == "account/read") {
                        if (!loginId.isEmpty() && (authMode == "success" || authMode == "expired")) {
                            signedIn = authMode == "success";
                            emitPayload({{"method", "account/login/completed"},
                                         {"params", QJsonObject{{"loginId", loginId}, {"success", signedIn}}}});
                            loginId.clear();
                        }
                        result = {{"requiresOpenaiAuth", !authMode.isEmpty()},
                                  {"account",
                                   signedIn ? QJsonValue(QJsonObject{{"type", loginType == "apiKey" ? "apiKey" : "chatgpt"},
                                                                     {"email",
                                                                      authMode.startsWith("signed-in") ? QString(110, 'x') + "@example.test"
                                                                                                       : "fixture@example.test"},
                                                                     {"planType", "plus"}})
                                            : QJsonValue(QJsonValue::Null)}};
                    } else if (method == "account/login/start") {
                        loginType = params.value("type").toString();
                        if (authMode == "error" || authMode == "lost") {
                            emitPayload(
                                {{"id", request.value("id")},
                                 {"error",
                                  QJsonObject{{"code", authMode == "lost" ? -32002 : -32602}, {"message", "secret must not be logged"}}}});
                        } else if (authMode == "disconnect") {
                            std::cout << "{\"kind\":\"client.connection\",\"event\":\"disconnected\"}\n" << std::flush;
                        } else if (loginType == "apiKey") {
                            signedIn = true;
                            result = {{"type", "apiKey"}};
                        } else {
                            loginId = "fixture-login";
                            if (authMode == "early") {
                                signedIn = true;
                                emitPayload({{"method", "account/login/completed"},
                                             {"params", QJsonObject{{"loginId", loginId}, {"success", true}}}});
                            }
                            result = {{"type", loginType}, {"loginId", loginId}};
                            if (loginType == "chatgpt") {
                                const bool oversized =
                                    provider && QFileInfo::exists(qEnvironmentVariable("CODEXMANAGER_FIXTURES") + "/oversized");
                                result.insert("authUrl", "https://auth.openai.com/fixture-browser" + QString(oversized ? 68000 : 0, 'x'));
                            } else {
                                result.insert("verificationUrl", "https://auth.openai.com/codex/device");
                                result.insert("userCode", "TEST-CODE");
                            }
                        }
                    } else if (method == "account/login/cancel") {
                        result = {{"status", "canceled"}};
                        loginId.clear();
                    } else if (method == "account/logout") {
                        signedIn = false;
                    }
                    if ((authMode == "cancel-lost" && method == "account/login/cancel") ||
                        (authMode == "logout-lost" && method == "account/logout")) {
                        emitPayload({{"id", request.value("id")}, {"error", QJsonObject{{"code", -32020}, {"message", "secret fixture"}}}});
                    } else if (request.contains("id") &&
                               !(method == "account/login/start" &&
                                 (authMode == "error" || authMode == "lost" || authMode == "disconnect")) &&
                               !(method == "account/read" && authMode == "read-timeout")) {
                        emitPayload({{"id", request.value("id")}, {"result", result}});
                        if (authMode == "unauthorized" && method == "account/login/start") {
                            emitPayload(
                                {{"method", "error"}, {"params", QJsonObject{{"error", QJsonObject{{"codexErrorInfo", "unauthorized"}}}}}});
                        }
                    }
                } else if (line == "release") {
                    std::cout << (authMode.contains("controller")
                                      ? "{\"kind\":\"bridge.controller\",\"controllerConnectionId\":\"other-ui\"}\n"
                                      : "{\"kind\":\"bridge.controller\",\"controllerConnectionId\":null,\"autonomousConnectionIds\":["
                                        "\"agent\"]}\n")
                              << std::flush;
                    ++releases;
                    if (qEnvironmentVariableIsSet("CODEXMANAGER_RECLAIM_CONTROL")) {
                        if (releases >= 2) {
                            writeFile(qEnvironmentVariable("CODEXMANAGER_FIXTURES") + "/releases", QByteArray::number(releases));
                        }
                        if (releases == 1) {
                            std::cout << "{\"kind\":\"bridge.controller\",\"controllerConnectionId\":\"probe\"}\n" << std::flush;
                        }
                    }
                }
            }
        } else if (mode == "ssh") {
            if (qEnvironmentVariableIsSet("CODEXMANAGER_FAIL_SSH")) {
                result = 255;
            } else {
                QProcess process;
                process.start("sh", {"-c", arguments.last()});
                if (!process.waitForFinished(10000)) {
                    result = 1;
                } else {
                    std::cout << process.readAllStandardOutput().constData();
                    result = process.exitCode();
                }
            }
        } else {
            const auto root = qEnvironmentVariable("CODEXMANAGER_FIXTURES");
            QString unit;
            for (const auto& arg : arguments) {
                if (arg.startsWith("--unit=")) {
                    unit = arg.mid(7);
                } else if (arg.startsWith("codexmanager-") && arg.endsWith(".service")) {
                    unit = arg;
                }
            }
            if (mode == "systemd-run") {
                QFile f(root + "/starts");
                if (!f.open(QIODevice::Append)) {
                    qFatal("Cannot open fixture launch log");
                }
                f.write((unit + '\n').toUtf8());
                writeFile(root + "/" + unit + ".json", QJsonDocument(QJsonArray::fromStringList(arguments.mid(3))).toJson());
                if (qEnvironmentVariableIsSet("CODEXMANAGER_FAIL_START")) {
                    result = 1;
                } else {
                    writeFile(root + '/' + unit, "running");
                }
            } else if (mode == "systemctl") {
                if (arguments.contains("stop")) {
                    QFile::remove(root + '/' + unit);
                } else {
                    const bool active = QFileInfo::exists(root + '/' + unit);
                    std::cout << "ActiveState=" << (active ? "active" : "inactive") << "\nMainPID=" << (active ? 123 : 0)
                              << "\nDescription="
                              << (qEnvironmentVariableIsSet("CODEXMANAGER_FOREIGN_UNIT") ? "Someone else " : "CodexManager ")
                              << unit.toStdString() << '\n';
                    result = active ? 0 : 4;
                }
            } else if (mode == "journalctl") {
                std::cout << "fixture log\n";
            } else {
                result = 1;
            }
        }
        return result;
    }
    class FixtureTools {
    public:
        QTemporaryDir dir;
        QByteArray oldPath = qgetenv("PATH");
        FixtureTools() {
            qputenv("CODEXMANAGER_FIXTURES", dir.path().toUtf8());
            for (const auto& tool : {"systemd-run", "systemctl", "journalctl", "ssh", "probe", "codex-bridge", "codex-ui", "codex"}) {
                const QString script =
                    "#!/bin/sh\nexec " + quote(QCoreApplication::applicationFilePath()) + " --fixture " + quote(tool) + " \"$@\"\n";
                writeFile(dir.filePath(tool), script.toUtf8(), true);
            }
            qputenv("PATH", dir.path().toUtf8() + ':' + oldPath);
        }
        ~FixtureTools() {
            qputenv("PATH", oldPath);
            qunsetenv("CODEXMANAGER_FIXTURES");
            qunsetenv("CODEXMANAGER_FAIL_SSH");
            qunsetenv("CODEXMANAGER_FAIL_START");
            qunsetenv("CODEXMANAGER_FOREIGN_UNIT");
            qunsetenv("CODEXMANAGER_RECLAIM_CONTROL");
            qunsetenv("CODEXMANAGER_AUTH_FIXTURE");
        }
    };
} // namespace
class ManagerTest final : public QObject {
    Q_OBJECT
private slots:
    void deletionRejectsSharedSettings() {
        FixtureTools tools;
        auto p = Profile::create("Owner");
        p.codexHome = tools.dir.filePath(".codex-" + p.id.left(8));
        auto other = Profile::create("Nested home");
        other.codexHome = p.settingsDirectory() + "/other-home";
        ProfileRuntime runtime(p);
        std::optional<DeletionPlan> plan;
        runtime.inspectDeletion({p, other}, [&](DeletionPlan checked) {
            plan = std::move(checked);
        });
        QTRY_VERIFY_WITH_TIMEOUT(plan.has_value(), 10000);
        QVERIFY(plan->error.contains("shares or overlaps"));
    }
    void profileDeletion_data() {
        QTest::addColumn<bool>("remote");
        QTest::addColumn<bool>("foreign");
        QTest::newRow("local") << false << false;
        QTest::newRow("ssh") << true << false;
        QTest::newRow("foreign-unit") << false << true;
    }
    void profileDeletion() {
        QFETCH(bool, remote);
        QFETCH(bool, foreign);
        FixtureTools tools;
        auto p = Profile::create("Delete fixture");
        p.codexHome = tools.dir.filePath(".codex-" + p.id.left(8));
        p.probeExecutable = tools.dir.filePath("probe");
        if (remote) {
            p.bridge.ownership = Ownership::Ssh;
            p.bridge.sshTarget = "fixture-host";
            p.frontend.select("ipv4");
        }
        QVERIFY(QDir().mkpath(p.codexHome));
        writeFile(p.codexHome + "/conversation", "fixture data");
        QVERIFY(QDir().mkpath(p.settingsDirectory()));
        const auto cleanup = qScopeGuard([&] {
            QDir(p.settingsDirectory()).removeRecursively();
        });
        writeFile(p.settingsDirectory() + "/settings", "fixture settings");
        writeFile(tools.dir.filePath(p.unit("bridge")), "running");
        if (foreign) {
            qputenv("CODEXMANAGER_FOREIGN_UNIT", "1");
        }
        ProfileRuntime runtime(p);
        std::optional<DeletionPlan> plan;
        runtime.inspectDeletion({p}, [&](DeletionPlan result) {
            plan = std::move(result);
        });
        QTRY_VERIFY_WITH_TIMEOUT(plan.has_value(), 10000);
        QVERIFY2(plan->error.isEmpty(), qPrintable(plan->error));
        QSignalSpy finished(&runtime, &ProfileRuntime::deletionFinished);
        runtime.deleteData(*plan);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        QCOMPARE(finished.first().first().toBool(), !foreign);
        QCOMPARE(QFileInfo::exists(p.codexHome + "/conversation"), foreign);
        QCOMPARE(QFileInfo::exists(p.settingsDirectory()), foreign);
        QCOMPARE(QFileInfo::exists(tools.dir.filePath(p.unit("bridge"))), foreign);
    }
    void deletionDialog_data() {
        QTest::addColumn<bool>("confirm");
        QTest::newRow("cancel") << false;
        QTest::newRow("delete") << true;
    }
    void deletionDialog() {
        QFETCH(bool, confirm);
        FixtureTools tools;
        auto p = Profile::create("Disposable profile");
        p.codexHome = tools.dir.filePath(".codex-" + p.id.left(8));
        QVERIFY(QDir().mkpath(p.codexHome));
        writeFile(p.codexHome + "/data", "preserve until confirmed");
        const auto path = tools.dir.filePath("profiles.json");
        QString error;
        QVERIFY(ProfileStore(path).save({p}, &error));
        ManagerController manager(path);
        ManagerWindow window(manager);
        window.resize(640, 480);
        window.show();
        QApplication::processEvents();
        QVERIFY2(window.width() <= 640 && window.height() <= 480,
                 qPrintable(QString("constrained manager is %1x%2").arg(window.width()).arg(window.height())));
        auto* runtime = manager.runtime(p.id);
        QVERIFY(runtime);
        QTRY_VERIFY(!runtime->busy());
        QAction* deletion = nullptr;
        for (auto* action : window.findChildren<QAction*>()) {
            if (action->text() == "Delete profile and its data…") {
                deletion = action;
            }
        }
        QVERIFY(deletion);
        QTimer::singleShot(0, &window, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            QPointer<QDialog> guard(dialog);
            const auto close = qScopeGuard([guard] {
                if (guard) {
                    guard->reject();
                }
            });
            auto* name = dialog->findChild<QLineEdit*>("deletionName");
            auto* exclusive = dialog->findChild<QCheckBox*>("deletionExclusive");
            auto* erase = dialog->findChild<QPushButton*>("deletePermanently");
            QVERIFY(name && exclusive && erase);
            QVERIFY(!erase->isEnabled());
            name->setText(p.name);
            QVERIFY(!erase->isEnabled());
            exclusive->setChecked(true);
            QTRY_VERIFY_WITH_TIMEOUT(erase->isEnabled(), 10000);
            name->setText("wrong name");
            QVERIFY(!erase->isEnabled());
            name->setText(p.name);
            for (auto* button : dialog->findChildren<QPushButton*>()) {
                if (button->isVisible()) {
                    QVERIFY(dialog->rect().contains(QRect(button->mapTo(dialog, QPoint{}), button->size())));
                    QVERIFY(button->height() >= 24);
                }
            }
            const auto evidence = qEnvironmentVariable("CODEXMANAGER_EVIDENCE_DIR");
            if (!evidence.isEmpty()) {
                QVERIFY(QDir().mkpath(evidence));
                QVERIFY(dialog->grab().save(evidence + "/delete-profile.png"));
            }
            if (confirm) {
                QTest::mouseClick(erase, Qt::LeftButton);
            }
        });
        deletion->trigger();
        QTRY_COMPARE_WITH_TIMEOUT(ProfileStore(path).load(&error).size(), confirm ? 0 : 1, 10000);
        QCOMPARE(QFileInfo::exists(p.codexHome), !confirm);
    }
    void profileAuthentication_data() {
        QTest::addColumn<QString>("method");
        QTest::newRow("device-code") << "chatgptDeviceCode";
        QTest::newRow("browser") << "chatgpt";
        QTest::newRow("api-key") << "apiKey";
    }
    void profileAuthentication() {
        QFETCH(QString, method);
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", "success");
        auto p = Profile::create("Authentication");
        p.codexHome = tools.dir.filePath("home");
        p.probeExecutable = tools.dir.filePath("probe");
        ProfileRuntime first(p);
        first.start();
        QTRY_COMPARE(first.accountState(), ProfileRuntime::AccountState::SignedOut);
        QTRY_VERIFY(first.authenticationAvailable());
        QVERIFY(!first.components().value("CodexUI").startsWith("Running"));
        auto secondProfile = p;
        secondProfile.id = Profile::create().id;
        secondProfile.codexHome = tools.dir.filePath("other-home");
        ProfileRuntime second(secondProfile);
        second.start(false);
        QTRY_COMPARE(second.accountState(), ProfileRuntime::AccountState::SignedOut);
        first.signIn(method, "sk-fixture-only-do-not-log");
        if (method != "apiKey") {
            QTRY_VERIFY(!first.loginUrl().isEmpty());
            QCOMPARE(first.loginCode(), method == "chatgptDeviceCode" ? QString("TEST-CODE") : QString{});
            first.refreshAccount();
        }
        QTRY_COMPARE(first.accountState(), ProfileRuntime::AccountState::SignedIn);
        QTRY_VERIFY(first.authenticationAvailable());
        QVERIFY(first.accountStatus().contains("fixture@example.test"));
        QCOMPARE(second.accountState(), ProfileRuntime::AccountState::SignedOut);
        QVERIFY(!first.logs().contains("sk-fixture"));
        QVERIFY(!first.logs().contains("TEST-CODE"));
        first.signOut();
        QTRY_COMPARE(first.accountState(), ProfileRuntime::AccountState::SignedOut);
        QTRY_VERIFY(first.authenticationAvailable());
        first.stop();
        second.stop();
        QTRY_VERIFY(!first.busy() && !second.busy());
    }
    void authenticationFailuresAndCancellation_data() {
        QTest::addColumn<QString>("mode");
        for (const auto* mode :
             {"pending", "error", "lost", "cancel-lost", "logout-lost", "disconnect", "controller", "expired", "early"}) {
            QTest::newRow(mode) << QString(mode);
        }
    }
    void authenticationFailuresAndCancellation() {
        QFETCH(QString, mode);
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", mode.toUtf8());
        auto p = Profile::create();
        p.bridge.ownership = Ownership::External;
        p.probeExecutable = tools.dir.filePath("probe");
        ProfileRuntime runtime(p);
        runtime.start(false);
        QTRY_COMPARE(runtime.accountState(), ProfileRuntime::AccountState::SignedOut);
        QTRY_VERIFY(runtime.ready());
        if (mode == "logout-lost") {
            runtime.signOut();
        } else {
            runtime.signIn("chatgptDeviceCode");
            if (mode == "cancel-lost") {
                QTRY_VERIFY(!runtime.loginCode().isEmpty());
                runtime.cancelLogin();
            }
        }
        if (mode == "early") {
            QTRY_VERIFY(!runtime.authenticating());
            QTRY_COMPARE(runtime.accountState(), ProfileRuntime::AccountState::SignedIn);
            QTRY_VERIFY(runtime.authenticationAvailable());
        } else if (mode == "expired") {
            QTRY_VERIFY(!runtime.loginCode().isEmpty());
            runtime.refreshAccount();
            QTRY_VERIFY(!runtime.authenticating());
            QTRY_COMPARE(runtime.accountState(), ProfileRuntime::AccountState::SignedOut);
            QVERIFY(runtime.authenticationMessage().contains("expired"));
        } else if (mode == "pending") {
            QTRY_VERIFY(!runtime.loginCode().isEmpty());
            runtime.cancelLogin();
            QTRY_VERIFY(!runtime.authenticating());
            QTRY_VERIFY(runtime.authenticationAvailable());
            QVERIFY(runtime.loginUrl().isEmpty());
            QCOMPARE(runtime.accountState(), ProfileRuntime::AccountState::SignedOut);
            // Cancel before the asynchronous claim/start response arrives as well.
            runtime.signIn("chatgpt");
            runtime.cancelLogin();
            QTRY_VERIFY(!runtime.authenticating() && runtime.authenticationAvailable());
        } else if (mode == "controller") {
            QVERIFY(!runtime.authenticating());
            QVERIFY(runtime.authenticationMessage().contains("control"));
        } else if (mode.endsWith("lost")) {
            QTRY_VERIFY(!runtime.authenticating());
            QVERIFY(runtime.authenticationMessage().contains("unknown"));
            QVERIFY(!runtime.logs().contains("secret"));
        } else if (mode == "disconnect") {
            QTRY_VERIFY(!runtime.authenticating());
            QCOMPARE(runtime.accountState(), ProfileRuntime::AccountState::Unknown);
            QVERIFY(runtime.authenticationMessage().contains("unknown"));
        } else {
            QTRY_VERIFY(!runtime.authenticating());
            QVERIFY(runtime.authenticationMessage().contains("rejected"));
            QVERIFY(!runtime.logs().contains("secret"));
        }
        runtime.stop();
        QTRY_VERIFY(!runtime.busy());
    }
    void accountReadTimeoutPreservesLogin() {
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", "read-timeout");
        auto p = Profile::create();
        p.bridge.ownership = Ownership::External;
        p.probeExecutable = tools.dir.filePath("probe");
        ProfileRuntime runtime(p);
        runtime.check();
        QTRY_VERIFY(runtime.authenticationAvailable());
        runtime.signIn("chatgptDeviceCode");
        QTRY_COMPARE(runtime.loginCode(), QString("TEST-CODE"));
        // Exercise the real public timeout contract, with the event loop still running.
        QTest::qWait(31000);
        runtime.refresh();
        QVERIFY(runtime.authenticating());
        QCOMPARE(runtime.loginCode(), QString("TEST-CODE"));
        QCOMPARE(runtime.accountState(), ProfileRuntime::AccountState::Unknown);
        runtime.cancelLogin();
        QTRY_VERIFY(!runtime.authenticating());
        runtime.stop();
        QTRY_VERIFY(!runtime.busy());
    }
    void authenticationRejection() {
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", "unauthorized");
        auto p = Profile::create();
        p.bridge.ownership = Ownership::External;
        p.probeExecutable = tools.dir.filePath("probe");
        ProfileRuntime runtime(p);
        runtime.check();
        QTRY_VERIFY(runtime.authenticationAvailable());
        runtime.signIn("apiKey", "sk-fixture-only");
        QTRY_COMPARE(runtime.accountState(), ProfileRuntime::AccountState::Rejected);
        QVERIFY(runtime.accountStatus().contains("rejected"));
        QTRY_VERIFY(runtime.authenticationAvailable());
        runtime.stop();
        QTRY_VERIFY(!runtime.busy());
    }
    void wrappedLabelGeometry() {
        for (const auto* kind : {"body", "meta", "panelHeader"}) {
            std::unique_ptr<QLabel> label(
                codexui::UiStyle::makeLabel("Long text that must wrap across several lines in a narrow area", kind));
            QCOMPARE(label->hasHeightForWidth(), label->wordWrap());
            if (label->wordWrap()) {
                QVERIFY(label->heightForWidth(120) > label->heightForWidth(400));
            }
        }
    }
    void authenticationDialog_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<int>("height");
        QTest::addColumn<bool>("largeFont");
        QTest::addColumn<QString>("mode");
        for (const auto* mode : {"pending", "controller", "signed-in-controller", "signed-in-long", "disconnect"}) {
            QTest::newRow(qPrintable(QString(mode) + "-normal")) << 680 << 580 << false << QString(mode);
            QTest::newRow(qPrintable(QString(mode) + "-narrow")) << 480 << 420 << false << QString(mode);
            QTest::newRow(qPrintable(QString(mode) + "-large-font")) << 520 << 440 << true << QString(mode);
        }
    }
    void authenticationDialog() {
        QFETCH(int, width);
        QFETCH(int, height);
        QFETCH(bool, largeFont);
        QFETCH(QString, mode);
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", mode.toUtf8());
        auto p = Profile::create("Remote research with a long descriptive profile name");
        p.bridge.ownership = Ownership::External;
        p.codexHome = "/srv/codex/" + QString(100, 'x') + "/research";
        p.probeExecutable = tools.dir.filePath("probe");
        QString error;
        const auto path = tools.dir.filePath("profiles.json");
        QVERIFY(ProfileStore(path).save({p}, &error));
        ManagerController manager(path);
        ManagerWindow window(manager);
        window.show();
        auto* runtime = manager.runtime(p.id);
        QVERIFY(runtime);
        runtime->check();
        QTRY_COMPARE(runtime->accountState(),
                     mode.startsWith("signed-in") ? ProfileRuntime::AccountState::SignedIn : ProfileRuntime::AccountState::SignedOut);
        QTRY_VERIFY(runtime->ready());
        const auto buttons = window.findChildren<QPushButton*>();
        auto account = std::find_if(buttons.cbegin(), buttons.cend(), [](QPushButton* b) {
            return b->isVisible() && b->text() == "Account / Sign in…";
        });
        QVERIFY(account != buttons.cend());
        QTimer::singleShot(0, &window, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            const auto close = qScopeGuard([dialog] {
                dialog->reject();
            });
            if (largeFont) {
                dialog->setStyleSheet("QLabel, QPushButton, QComboBox, QLineEdit { font-size: 18pt; }");
            }
            dialog->resize(width, height);
            auto* area = dialog->findChild<QScrollArea*>();
            auto* method = dialog->findChild<QComboBox*>("authenticationMethod");
            auto* start = dialog->findChild<QPushButton*>("startAuthentication");
            auto* cancel = dialog->findChild<QPushButton*>("cancelAuthentication");
            auto* key = dialog->findChild<QLineEdit*>("authenticationApiKey");
            auto* code = dialog->findChild<QLineEdit*>("authenticationCode");
            auto* status = dialog->findChild<QLabel*>("accountStatus");
            QVERIFY(area && method && start && cancel && key && code && status);
            const auto checkGeometry = [&](const QString& stage) {
                QApplication::processEvents();
                QCOMPARE(dialog->width(), width);
                QCOMPARE(dialog->height(), height);
                QCOMPARE(area->horizontalScrollBar()->maximum(), 0);
                QStyleOptionComboBox option;
                option.initFrom(method);
                const auto edit = method->style()->subControlRect(QStyle::CC_ComboBox, &option, QStyle::SC_ComboBoxEditField, method);
                for (int i = 0; i < method->count(); ++i) {
                    const auto text = method->itemText(i);
                    QVERIFY2(method->fontMetrics().horizontalAdvance(text) <= edit.width(), qPrintable(stage + " " + text));
                }
                for (auto* label : area->findChildren<QLabel*>()) {
                    if (label->isVisible() && !label->text().isEmpty()) {
                        QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(stage + ": " + label->text()));
                        area->ensureWidgetVisible(label, 0, 0);
                        QApplication::processEvents();
                        QVERIFY2(area->viewport()->rect().contains(QRect(label->mapTo(area->viewport(), QPoint{}), label->size())),
                                 qPrintable(stage + ": " + label->text()));
                    }
                }
                for (auto* field : dialog->findChildren<QLineEdit*>()) {
                    if (field->isVisible()) {
                        QCOMPARE(field->height(), field->sizeHint().height());
                        field->setFocus();
                        QApplication::processEvents();
                        const QRect target(field->mapTo(area->widget(), QPoint{}), field->size());
                        area->ensureVisible(target.center().x(), target.center().y(), target.width() / 2 + 1, target.height() / 2 + 1);
                        QApplication::processEvents();
                        const QRect visible(field->mapTo(area->viewport(), QPoint{}), field->size());
                        QVERIFY2(area->viewport()->rect().contains(visible),
                                 qPrintable(stage + ": " + field->accessibleName() + " " + QString::number(visible.y()) + "/" +
                                            QString::number(visible.height()) + " viewport " +
                                            QString::number(area->viewport()->height())));
                        if (field->isReadOnly()) {
                            field->setFocus();
                            QTest::keyClick(field, Qt::Key_A, Qt::ControlModifier);
                            QTest::keyClick(field, Qt::Key_C, Qt::ControlModifier);
                            QCOMPARE(QApplication::clipboard()->text(), field->text());
                            QTest::keyClick(field, Qt::Key_Home);
                            QCOMPARE(field->cursorPosition(), 0);
                            QTest::keyClick(field, Qt::Key_End);
                            QCOMPARE(field->cursorPosition(), field->text().size());
                        }
                    }
                }
                for (auto* button : dialog->findChildren<QPushButton*>()) {
                    if (button->text() == "Start / connect backend") {
                        QCOMPARE(button->isVisible(), !runtime->ready() && !runtime->authenticating());
                    }
                    if (button->isVisible()) {
                        area->ensureWidgetVisible(button, 0, 0);
                        QApplication::processEvents();
                        const QRect geometry(button->mapTo(dialog, QPoint{}), button->size());
                        QVERIFY2(dialog->rect().contains(geometry), qPrintable(stage + ": " + button->text()));
                        QVERIFY(button->height() >= button->sizeHint().height());
                        if (button->text() == "Refresh account") {
                            QCOMPARE(button->isEnabled(), runtime->ready());
                        } else if (button->text() == "Start / connect backend") {
                            QVERIFY(!runtime->ready());
                            QCOMPARE(button->isEnabled(), !runtime->busy());
                        } else if (button->text() == "Sign out…") {
                            QVERIFY(runtime->authenticationAvailable());
                            QCOMPARE(runtime->accountState(), ProfileRuntime::AccountState::SignedIn);
                            QVERIFY(button->isEnabled());
                        } else if (button->text() == "Open browser") {
                            QVERIFY(!runtime->loginUrl().isEmpty());
                            QVERIFY(button->isEnabled());
                        }
                    }
                }
                const QString evidence = qEnvironmentVariable("CODEXMANAGER_EVIDENCE_DIR");
                if (!evidence.isEmpty()) {
                    QDir().mkpath(evidence);
                    area->verticalScrollBar()->setValue(0);
                    QVERIFY(dialog->grab().save(evidence + "/" + QString(QTest::currentDataTag()) + "-" + stage + ".png"));
                }
            };
            QCOMPARE(method->count(), 3);
            QVERIFY(!cancel->isVisible());
            QVERIFY(!code->isVisible());
            for (auto* label : dialog->findChildren<QLabel*>()) {
                QVERIFY(!label->text().contains("code shown below"));
                QVERIFY(!label->text().startsWith("Sign in to"));
            }
            checkGeometry("initial");
            if (mode.contains("controller")) {
                QTRY_VERIFY(status->text().contains("Release control"));
                QVERIFY(!start->isEnabled());
                QVERIFY(!method->isEnabled());
                checkGeometry("handoff");
            } else if (mode.startsWith("signed-in")) {
                QCOMPARE(start->text(), QString("Switch account"));
                QVERIFY(start->isEnabled());
                const auto fields = dialog->findChildren<QLineEdit*>();
                auto identity = std::find_if(fields.cbegin(), fields.cend(), [](QLineEdit* field) {
                    return field->accessibleName() == "Account status";
                });
                QVERIFY(identity != fields.cend());
                QVERIFY((*identity)->text().contains(QString(110, 'x') + "@example.test"));
                QVERIFY((*identity)->isReadOnly());
                checkGeometry("signed-in");
            } else {
                method->setCurrentIndex(2);
                QVERIFY(key->isVisible());
                QCOMPARE(key->echoMode(), QLineEdit::Password);
                QVERIFY(!start->isEnabled());
                QTest::keyClicks(key, "fixture-key");
                QVERIFY(start->isEnabled());
                checkGeometry("api-key");
                method->setCurrentIndex(0);
                area->ensureWidgetVisible(start);
                QTest::mouseClick(start, Qt::LeftButton);
                if (mode == "disconnect") {
                    QTRY_VERIFY(!runtime->ready());
                    QVERIFY(!start->isVisible());
                    QVERIFY(!code->isVisible());
                    QVERIFY(!cancel->isVisible());
                    checkGeometry("disconnected");
                } else {
                    QTRY_COMPARE(runtime->loginCode(), QString("TEST-CODE"));
                    QVERIFY(key->text().isEmpty());
                    QVERIFY(code->isVisible());
                    QCOMPARE(code->text(), QString("TEST-CODE"));
                    QVERIFY(!start->isVisible());
                    QVERIFY(cancel->isVisible() && cancel->isEnabled());
                    checkGeometry("device-code");
                    area->ensureWidgetVisible(code);
                    code->setFocus();
                    QTest::keyClick(code, Qt::Key_A, Qt::ControlModifier);
                    QTest::keyClick(code, Qt::Key_C, Qt::ControlModifier);
                    QCOMPARE(QApplication::clipboard()->text(), QString("TEST-CODE"));
                    area->ensureWidgetVisible(cancel);
                    QTest::mouseClick(cancel, Qt::LeftButton);
                    QTRY_VERIFY(!runtime->authenticating());
                    QTRY_VERIFY(runtime->authenticationAvailable());
                    QVERIFY(!code->isVisible());
                    checkGeometry("cancelled");
                    method->setCurrentIndex(1);
                    area->ensureWidgetVisible(start);
                    QTest::mouseClick(start, Qt::LeftButton);
                    QTRY_VERIFY(!runtime->loginUrl().isEmpty());
                    QVERIFY(runtime->loginCode().isEmpty());
                    QVERIFY(!code->isVisible());
                    checkGeometry("browser-callback");
                    runtime->cancelLogin();
                    QTRY_VERIFY(!runtime->authenticating());
                    QTRY_VERIFY(runtime->authenticationAvailable());
                    method->setCurrentIndex(2);
                    QTest::keyClicks(key, "fixture-key");
                    area->ensureWidgetVisible(start);
                    QTest::mouseClick(start, Qt::LeftButton);
                    QTRY_COMPARE(runtime->accountState(), ProfileRuntime::AccountState::SignedIn);
                    QTRY_VERIFY(runtime->authenticationAvailable());
                    QCOMPARE(start->text(), QString("Switch account"));
                    checkGeometry("completed");
                }
            }
        });
        QTest::mouseClick(*account, Qt::LeftButton);
        runtime->stop();
        QTRY_VERIFY(!runtime->busy());
    }
    void sharedManagerAuthority() {
        FixtureTools tools;
        const auto path = tools.dir.filePath("profiles.json");
        ManagerController manager(path);
        ManagerWindow window(manager);
        window.show();
        auto p = Profile::create("Shared profile");
        p.codexHome = tools.dir.filePath("home");
        p.probeExecutable = tools.dir.filePath("probe");
        QVERIFY(manager.replace({p}, 0).isEmpty());
        auto* runtime = manager.runtime(p.id);
        QVERIFY(runtime);
        QTRY_VERIFY(!runtime->busy() && !runtime->hasOwnedProcesses());
        const auto same = manager.request("state", {{"id", p.id}});
        QCOMPARE(same.value("profiles").toArray().first().toObject().value("name").toString(), p.name);
        const auto buttons = window.findChildren<QPushButton*>();
        const auto details = std::find_if(buttons.cbegin(), buttons.cend(), [](QPushButton* button) {
            return button->text() == "Details →";
        });
        QVERIFY(details != buttons.cend());
        QTest::mouseClick(*details, Qt::LeftButton);
        auto renamed = p;
        renamed.name = "Changed from browser";
        std::optional<QJsonObject> saved;
        manager.dispatch("save", {{"configuration", renamed.toJson()}, {"revision", 1}}, [&](auto result) {
            saved = result;
        });
        QTRY_VERIFY(saved && saved->isEmpty());
        const auto labels = window.findChildren<QLabel*>();
        QVERIFY(std::any_of(labels.cbegin(), labels.cend(), [&](QLabel* label) {
            return label->text() == renamed.name;
        }));
        const auto* title = window.findChild<QLabel*>("detailTitle");
        QVERIFY(title && title->isVisible());
        QCOMPARE(title->text(), renamed.name);
        QVERIFY(!manager.replace({p}, 1).isEmpty());
        QCOMPARE(manager.profiles().first().name, renamed.name);
        runtime = manager.runtime(p.id);
        QTRY_VERIFY(!runtime->busy());
        runtime->start(false);
        QTRY_VERIFY(runtime->ready());
        QVERIFY(!manager.request("remove", {{"id", p.id}, {"revision", manager.revision()}}).value("error").toString().isEmpty());
        QCOMPARE(manager.runtime(p.id), runtime);
        runtime->stop();
        QTRY_VERIFY(!runtime->busy());
        QVERIFY(manager.remove(p.id, manager.revision()).isEmpty());
        QVERIFY(manager.profiles().isEmpty());
    }
    void browserListenerAndLinks() {
        QTemporaryDir dir;
        auto p = Profile::create("Browser profile");
        p.codexHome = dir.filePath("home");
        QVERIFY(p.browserUrl().isEmpty());
        p.browser.select("websocket-ipv4");
        p.browser.port = 4812;
        QCOMPARE(QUrlQuery(QUrl(p.browserUrl())).queryItemValue("bridge"), QString("ws://127.0.0.1:4812/codex"));
        QVERIFY(p.errors().isEmpty());
        const auto plan = LaunchPlan::forProfile(p);
        const auto command = plan.backends.last().command.arguments;
        QVERIFY(command.contains("codex-bridge-websocket-ipv4"));
        QVERIFY(command.contains("4812"));
        QVERIFY(command.contains(p.frontend.socketPath));
        QCOMPARE(plan.backends.size(), 1);
        QCOMPARE(Profile::fromJson(p.toJson()).toJson(), p.toJson());
        p.browserAddress = "https://profiles.example.test/work/";
        QCOMPARE(QUrlQuery(QUrl(p.browserUrl())).queryItemValue("bridge"), QString("wss://profiles.example.test/work/codex"));
        QVERIFY(p.errors().isEmpty());
        auto other = p;
        other.id = Profile::create().id;
        other.codexHome = dir.filePath("other");
        other.frontend.socketPath = dir.filePath("other.sock");
        QVERIFY(!p.errors({other}).isEmpty());
        other.browser.port++;
        QVERIFY(p.errors({other}).isEmpty());
        p.browserAddress = "https://user:secret@example.test/";
        QVERIFY(!p.errors().isEmpty());
        p.browserAddress.clear();
        p.browser.select("unix");
        QVERIFY(!p.errors().isEmpty());
        p.browser.select("websocket-ipv6");
        p.browser.port = 4812;
        p.browser.host = "::1";
        QCOMPARE(QUrlQuery(QUrl(p.browserUrl())).queryItemValue("bridge"), QString("ws://[::1]:4812/codex"));
    }
    void sharedDeletionChecks() {
        FixtureTools tools;
        auto p = Profile::create("Disposable shared profile");
        p.codexHome = tools.dir.filePath("home");
        p.probeExecutable = tools.dir.filePath("probe");
        ManagerController manager(tools.dir.filePath("profiles.json"));
        QVERIFY(manager.replace({p}, 0).isEmpty());
        auto* runtime = manager.runtime(p.id);
        QTRY_VERIFY(!runtime->busy());
        runtime->start(false);
        QTRY_VERIFY(runtime->ready());
        QVERIFY(!manager.deleteData(p.id, "incorrect", true, manager.revision()).isEmpty());
        QVERIFY(!manager.deleteData(p.id, p.name, false, manager.revision()).isEmpty());
        QVERIFY(!manager.deleteData(p.id, p.name, true, manager.revision() - 1).isEmpty());
        QSignalSpy finished(&manager, &ManagerController::deletionFinished);
        QVERIFY(manager.deleteData(p.id, p.name, true, manager.revision()).isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(finished.first().at(1).toBool());
        QVERIFY(manager.profiles().isEmpty());
        QVERIFY(!QFileInfo::exists(p.codexHome));
    }
    void profileDocumentRoundTrip() {
        FixtureTools tools;
        ProfileStore exported(tools.dir.filePath("export.json"));
        auto a = Profile::create("First"), b = Profile::create("Second");
        a.codexHome = tools.dir.filePath("first home");
        b.codexHome = tools.dir.filePath("second home");
        b.frontend.select("stdio");
        QString error;
        QVERIFY2(exported.save({a, b}, &error), qPrintable(error));
        QFile file(exported.filePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        auto document = QJsonDocument::fromJson(file.readAll()).object();
        ManagerController local(tools.dir.filePath("native.json"));
        ManagerController web(tools.dir.filePath("web.json"));
        QCOMPARE(document.value("version"), web.request("state", {}).value("profileVersion"));
        const auto profiles = exported.load(&error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(local.importProfiles(profiles, local.revision()).isEmpty());
        document.insert("revision", web.revision());
        QVERIFY(web.request("import", document).isEmpty());
        QCOMPARE(web.profiles().size(), 2);
        for (const auto& p : local.profiles()) {
            const auto state = web.request("state", {{"id", p.id}});
            QCOMPARE(state.value("detail").toObject().value("configuration").toObject(), p.toJson());
        }
        const int revision = web.revision();
        document.insert("revision", revision);
        QVERIFY(!web.request("import", document).value("error").toString().isEmpty());
        document.insert("profiles", QJsonArray{Profile::create().toJson()});
        document.insert("version", -1);
        QVERIFY(!web.request("import", document).value("error").toString().isEmpty());
        QCOMPARE(web.revision(), revision);
        QCOMPARE(ProfileStore(web.storePath()).load(&error).size(), 2);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }
    void persistedOwnership() {
        auto profile = Profile::create("Ownership");
        profile.provider.transport = "unix";
        QString error;
        for (const auto& component : {"bridge", "appServer"}) {
            auto json = profile.toJson();
            auto host = json.value(component).toObject();
            for (const auto& value : QJsonArray{QJsonValue::Null, true, "0", 0.3, -1, 3, 1e15}) {
                host.insert("ownership", value);
                json.insert(component, host);
                QVERIFY(!Profile::fromJson(json).errors().isEmpty());
            }
            host.remove("ownership");
            json.insert(component, host);
            QVERIFY(ProfileStore::decode({{"version", 2}, {"profiles", QJsonArray{json}}}, &error).isEmpty());
            QVERIFY(!error.isEmpty());
            json.remove(component);
            QVERIFY(!Profile::fromJson(json).errors().isEmpty());
        }
        QVERIFY(Profile::fromJson(profile.toJson()).errors().isEmpty());
        QVERIFY(Profile::create().errors().isEmpty());
    }

    void deploymentValidation() {
        FixtureTools tools;
        const auto v1 = tools.dir.filePath("profiles.json");
        const QByteArray original = R"({"version":1,"profiles":[]})";
        writeFile(v1, original);
        ManagerController old(v1);
        QVERIFY(!old.error().isEmpty());
        std::optional<QJsonObject> rejected;
        old.save(Profile::create(), old.revision(), [&](auto result) {
            rejected = result;
        });
        QTRY_VERIFY(rejected && rejected->contains("error"));
        QFile file(v1);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), original);
        auto p = Profile::create("Default IP endpoint");
        auto json = p.toJson();
        auto deployment = json.value("deployment").toObject();
        deployment.insert("bridge", QJsonObject{});
        json.insert("deployment", deployment);
        const auto defaults = Profile::fromJson(json);
        QCOMPARE(defaults.frontend.instance(), QString("tls-ipv4"));
        QCOMPARE(defaults.frontend.host, QString("127.0.0.1"));
        QCOMPARE(defaults.frontend.port, 4600);
        QVERIFY(!defaults.errors().isEmpty());
        deployment["bridge"] = QJsonObject{{"transport", "ws"}, {"family", "ipv6"}};
        json["deployment"] = deployment;
        json["frontend"] = QJsonObject{{"certificate", "cert"}, {"privateKey", "key"}, {"caCertificate", "ca"}};
        const auto wss = Profile::fromJson(json);
        QVERIFY2(wss.errors().isEmpty(), qPrintable(wss.errors().join('\n')));
        QCOMPARE(wss.frontend.instance(), QString("wss-ipv6"));
        QCOMPARE(wss.frontend.host, QString("::1"));
        QCOMPARE(wss.frontend.webSocketPath, QString("/codex"));
        for (const auto& invalid : {QJsonObject{{"transport", "ipv4"}},
                                    QJsonObject{{"transport", "tcp"}, {"security", "plain"}},
                                    QJsonObject{{"transport", "stdio"}},
                                    QJsonObject{{"family", "ipv4"}, {"host", "::1"}},
                                    QJsonObject{{"transport", "tcp"}, {"port", 65536}},
                                    QJsonObject{{"transport", "unix"}, {"port", 80}}}) {
            deployment["bridge"] = invalid;
            json["deployment"] = deployment;
            QVERIFY(!Profile::fromJson(json).errors().isEmpty());
        }
        p.frontend.select("stdio");
        p.provider.select("websocket-ipv6", true);
        p.appServer.ownership = Ownership::External;
        json = p.toJson();
        deployment = json.value("deployment").toObject();
        QVERIFY(!deployment.contains("controller") && !json.contains("bridge") && !json.contains("frontend"));
        QCOMPARE(Profile::fromJson(json).toJson(), json);
        const auto mixed = LaunchPlan::forProfile(p);
        QCOMPARE(mixed.backends.size(), 1);
        QCOMPARE(mixed.backends.front().host.ownership, Ownership::External);
        QVERIFY(mixed.ui.homeLock.isEmpty());
        QVERIFY(mixed.child.command.arguments.contains("codex-bridge-app-server-websocket-ipv6"));
        for (const auto& invalid : {QJsonObject{{"transport", "ws"}},
                                    QJsonObject{{"transport", "ws"}, {"security", "tls"}},
                                    QJsonObject{{"transport", "tcp"}},
                                    QJsonObject{{"transport", "stdio"}, {"host", "::1"}}}) {
            deployment["app-server"] = invalid;
            json["deployment"] = deployment;
            QVERIFY(!Profile::fromJson(json).errors().isEmpty());
        }
        p.browser.select("websocket-ipv4");
        QVERIFY(!p.errors().isEmpty());
    }
    void privateEditor() {
        FixtureTools tools;
        auto p = Profile::create("Private editor");
        p.probeExecutable = tools.dir.filePath("absent");
        ProfileEditor editor(p, {});
        editor.show();
        QComboBox* transport = nullptr;
        for (auto* combo : editor.findChildren<QComboBox*>()) {
            if (combo->findData("rfcomm") >= 0) {
                transport = combo;
            }
        }
        QVERIFY(transport);
        QVERIFY(!transport->isEnabled());
        for (auto* button : editor.findChildren<QPushButton*>()) {
            if (button->text() == "Check installed transports") {
                button->click();
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(transport->isEnabled(), 5000);
        transport->setCurrentIndex(transport->findData("stdio"));
        for (auto* line : editor.findChildren<QLineEdit*>()) {
            if (line->accessibleName().startsWith("Readiness client")) {
                QVERIFY(!line->isVisibleTo(line->parentWidget()->parentWidget()));
            }
        }
        auto* buttons = editor.findChild<QDialogButtonBox*>();
        QVERIFY(buttons);
        QTimer::singleShot(0, &editor, [] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                box->accept();
            }
        });
        buttons->button(QDialogButtonBox::Save)->click();
        QCOMPARE(editor.result(), int(QDialog::Accepted));
        QVERIFY(editor.profile().privateBridge());
        QVERIFY(!editor.profile().toJson().value("deployment").toObject().contains("controller"));
    }
    void privateEditorDiscovery() {
        FixtureTools tools;
        auto p = Profile::create("Private discovery");
        p.frontend.select("stdio");
        p.probeExecutable = tools.dir.filePath("missing");
        ProfileEditor editor(p, {});
        editor.show();
        const auto combos = editor.findChildren<QComboBox*>();
        auto item = std::find_if(combos.cbegin(), combos.cend(), [](QComboBox* box) {
            return box->findData("stdio") >= 0 && box->findData("wss-ipv6") >= 0;
        });
        QVERIFY(item != combos.cend());
        auto* transport = *item;
        const auto available = [transport](const QString& name) {
            return transport->model()->flags(transport->model()->index(transport->findData(name), 0)).testFlag(Qt::ItemIsEnabled);
        };
        QVERIFY(!transport->isEnabled());
        for (auto* button : editor.findChildren<QPushButton*>()) {
            if (button->text() == "Check installed transports") {
                button->click();
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(transport->isEnabled(), 5000);
        QVERIFY(available("stdio"));
        QVERIFY(!available("unix"));
        QVERIFY(!available("wss-ipv6"));
    }

    void conflictingPrivateConfiguration() {
        const auto bridge = QStandardPaths::findExecutable("codex-bridge");
        QVERIFY(!bridge.isEmpty());
        FixtureTools tools;
        auto p = Profile::create("Conflicting native file");
        p.frontend.select("stdio");
        p.bridgeExecutable = bridge;
        p.bridgeConfig = tools.dir.filePath("extra listener.conf");
        p.codexHome = tools.dir.filePath("unused home");
        writeFile(p.bridgeConfig, "codex-bridge-ipv4.disabled=false\n");
        ProfileRuntime runtime(p);
        runtime.start();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy(), 5000);
        QVERIFY2(runtime.logs().contains("Enable only the stdio frontend"), qPrintable(runtime.logs().left(300)));
        QVERIFY(!runtime.ready());
        QVERIFY(!QFileInfo::exists(tools.dir.filePath("starts")));
    }
    void privateStdioSession() {
        const auto bridge = QStandardPaths::findExecutable("codex-bridge");
        QVERIFY(!bridge.isEmpty());
        FixtureTools tools;
        qputenv("CODEXMANAGER_AUTH_FIXTURE", "success");
        auto p = Profile::create("Private");
        p.frontend.select("stdio");
        p.uiExecutable = CODEXMANAGER_UI_EXECUTABLE;
        p.probeExecutable = tools.dir.filePath("no readiness probe");
        p.bridgeExecutable = tools.dir.filePath("bridge with ' and \" and $HOME and ${HOME}");
        p.bridgeConfig = tools.dir.filePath("my bridge.conf");
        p.appServerExecutable = tools.dir.filePath("app server's fixture");
        p.codexHome = tools.dir.filePath("home with spaces");
        QVERIFY(QFile::link(bridge, p.bridgeExecutable));
        writeFile(p.bridgeConfig, "codex-bridge.disabled=true\ncodex-bridge-stdio.disabled=false\n");
        writeFile(p.appServerExecutable,
                  ("#!/bin/sh\nexec " + quote(QCoreApplication::applicationFilePath()) + " --fixture provider \"$@\"\n").toUtf8(),
                  true);
        QVERIFY2(p.errors().isEmpty(), qPrintable(p.errors().join('\n')));
        const auto plan = LaunchPlan::forProfile(p);
        QCOMPARE(plan.ui.homeLock, p.codexHome + "/.codexmanager-runtime.lock");
        QVERIFY(plan.backends.isEmpty() && plan.probe.program.isEmpty());
        auto manager = std::make_unique<ProfileRuntime>(p);
        manager->check();
        QTRY_VERIFY(!manager->busy());
        QVERIFY(!manager->ready());
        QVERIFY(!QFileInfo::exists(p.codexHome));
        manager->start(false);
        QFile args(tools.dir.filePath(p.unit("ui") + ".json"));
        QTRY_VERIFY_WITH_TIMEOUT(args.exists() || !manager->busy(), 15000);
        QVERIFY2(args.open(QIODevice::ReadOnly), qPrintable(manager->logs().left(500)));
        QStringList launched;
        for (const auto& value : QJsonDocument::fromJson(args.readAll()).array()) {
            launched.push_back(value.toString());
        }
        QCOMPARE(launched, serviceStart(plan.ui).arguments);
        QVERIFY(!launched.contains("--expand-environment=no"));
        QVERIFY(!manager->ready());
        QProcess ui;
        auto env = QProcessEnvironment::systemEnvironment();
        for (const auto& arg : launched) {
            if (arg.startsWith("--setenv=")) {
                const auto separator = arg.indexOf('=', 9);
                env.insert(arg.mid(9, separator - 9), arg.mid(separator + 1));
            }
        }
        ui.setProcessEnvironment(env);
        ui.setProcessChannelMode(QProcess::MergedChannels);
        auto command = launched.mid(launched.indexOf("--") + 1);
        const auto program = command.takeFirst();
        QVERIFY(command.join(' ').contains("$$HOME and $${HOME}"));
        // The fixture starts the process directly, without systemd's literal dollar expansion.
        command.replaceInStrings("$$", "$");
        ui.start(program, command);
        QVERIFY(ui.waitForStarted());
        auto stopUi = qScopeGuard([&] {
            if (ui.state() != QProcess::NotRunning) {
                ui.terminate();
                ui.waitForFinished(10000);
            }
        });
        QTRY_VERIFY_WITH_TIMEOUT(manager->ready() || ui.state() == QProcess::NotRunning || !manager->busy(), 12000);
        QVERIFY2(manager->ready(), qPrintable(manager->status() + manager->logs().left(500) + ui.readAll().right(1500)));
        using State = ProfileRuntime::AccountState;
        QTRY_COMPARE(manager->accountState(), State::SignedOut);
        QVERIFY(manager->authenticationAvailable());
        manager->signIn("chatgptDeviceCode");
        QTRY_COMPARE(manager->loginCode(), QString("TEST-CODE"));
        manager->refreshAccount();
        QTRY_COMPARE(manager->accountState(), State::SignedIn);
        QVERIFY(manager->accountStatus().contains("fixture@example.test"));
        manager.reset();
        QCOMPARE(ui.state(), QProcess::Running);
        ProfileRuntime reattached(p);
        reattached.check();
        QTRY_VERIFY(reattached.ready());
        QTRY_COMPARE(reattached.accountState(), State::SignedIn);
        reattached.signOut();
        QTRY_COMPARE(reattached.accountState(), State::SignedOut);
        reattached.signIn("apiKey", "sk-fixture-not-a-secret");
        QTRY_COMPARE(reattached.accountState(), State::SignedIn);
        writeFile(tools.dir.filePath("oversized"), "1");
        reattached.signIn("chatgpt");
        QTRY_VERIFY(reattached.authenticationMessage().contains("unknown"));
        QVERIFY(!reattached.authenticating());
        QCOMPARE(ui.state(), QProcess::Running);
        reattached.check();
        QTRY_VERIFY(reattached.ready());
        QTRY_COMPARE(reattached.accountState(), State::SignedIn);
        QVERIFY(!reattached.logs().contains("fixture-browser"));
        QVERIFY(!reattached.logs().contains("sk-fixture"));
        QFile starts(tools.dir.filePath("starts"));
        QVERIFY(starts.open(QIODevice::ReadOnly));
        QCOMPARE(starts.readAll(), (p.unit("ui") + '\n').toUtf8());
        QFile pid(tools.dir.filePath("provider-pid"));
        QVERIFY(pid.open(QIODevice::ReadOnly));
        const auto provider = "/proc/" + QString::fromUtf8(pid.readAll());
        QVERIFY(QFileInfo::exists(provider));
        ui.terminate();
        QVERIFY(ui.waitForFinished(12000));
        QTRY_VERIFY(!reattached.ready());
        QCOMPARE(reattached.accountState(), State::Unknown);
        QVERIFY(!QFileInfo::exists(provider));
        QVERIFY(!ui.readAll().contains("sk-fixture"));
    }
    void profileStorageAndConflicts() {
        QTemporaryDir dir;
        Profile p = Profile::create("Primary");
        p.codexHome = dir.filePath("codex a");
        p.bridge.environment.insert("LANG", "en_US.UTF-8");
        ProfileStore store(dir.filePath("profiles.json"));
        QString error;
        QVERIFY2(store.save({p}, &error), qPrintable(error));
        const auto loaded = store.load(&error);
        QVERIFY(error.isEmpty());
        QCOMPARE(loaded.size(), 1);
        QCOMPARE(loaded.first().toJson(), p.toJson());
        Profile collision = Profile::create("Different label");
        collision.codexHome = p.codexHome;
        QVERIFY(!collision.errors({p}).isEmpty());
        QVERIFY(!store.save({p, collision}, &error));
        QCOMPARE(store.load(&error).size(), 1);
        QVERIFY(QDir().mkpath(p.codexHome));
        QVERIFY(QFile::link(p.codexHome, dir.filePath("home-alias")));
        collision.codexHome = dir.filePath("home-alias");
        QVERIFY(!collision.errors({p}).isEmpty());
        collision.codexHome = p.codexHome;
        collision.codexHome += "-other";
        collision.frontend.socketPath = p.frontend.socketPath;
        QVERIFY(!collision.errors({p}).isEmpty());
        auto networkA = Profile::create(), networkB = Profile::create();
        networkA.frontend.select("ipv4");
        networkB.frontend.select("websocket-ipv4");
        networkB.frontend.bindHost = "127.0.0.2";
        QVERIFY(networkB.errors({networkA}).isEmpty());
        networkA.frontend.bindHost = "0.0.0.0";
        QVERIFY(!networkB.errors({networkA}).isEmpty());
        auto mixed = Profile::create();
        mixed.provider.select("stdio", true);
        mixed.appServer.ownership = Ownership::Ssh;
        mixed.appServer.sshTarget = "unused-old-host";
        QVERIFY(mixed.errors().isEmpty());
        mixed.provider.select("unix", true);
        QVERIFY(!mixed.errors().isEmpty());
        mixed.provider.select("websocket-ipv4", true);
        mixed.appServer = Host{};
        QVERIFY(!mixed.errors().isEmpty());
        mixed.appServer.ownership = Ownership::External;
        QVERIFY(mixed.errors().isEmpty());
        mixed.provider.select("unix", true);
        mixed.appServer = Host{};
        mixed.provider.socketPath = mixed.frontend.socketPath;
        QVERIFY(!mixed.errors().isEmpty());
        writeFile(store.filePath(), "{invalid}");
        QVERIFY(store.load(&error).isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void deploymentMatrix() {
        for (int scenario = 1; scenario <= 11; ++scenario) {
            Profile p = Profile::create(QString::number(scenario));
            const bool remoteBridge = scenario >= 8;
            if (remoteBridge) {
                p.bridge.ownership = Ownership::Ssh;
                p.bridge.sshTarget = "bridge-host";
            }
            if (scenario == 2 || scenario == 4 || remoteBridge) {
                p.frontend.select("ipv4");
            }
            if (scenario == 3 || scenario == 4 || scenario == 5 || scenario == 9) {
                p.provider.select("unix", true);
            }
            if (scenario == 6 || scenario == 7 || scenario == 10 || scenario == 11) {
                p.provider.select("websocket-ipv4", true);
            }
            if (scenario == 5 || scenario == 6) {
                p.appServer.ownership = Ownership::External;
            }
            if (scenario == 7 || scenario >= 9) {
                p.appServer.ownership = Ownership::Ssh;
                p.appServer.sshTarget = scenario == 9 || scenario == 10 ? "bridge-host" : "app-host";
            }
            QVERIFY2(p.errors().isEmpty(), qPrintable(p.errors().join('\n')));
            const auto plan = LaunchPlan::forProfile(p);
            QCOMPARE(plan.backends.size(), p.provider.transport == "stdio" ? 1 : 2);
            QVERIFY(plan.ui.command.arguments.contains("--config-file"));
            QCOMPARE(plan.ui.command.environment.value("CODEXUI_PROFILE_ID"), p.id);
            QVERIFY(plan.instructions(p).contains(p.codexHome));
            for (const auto& c : plan.backends) {
                const auto start = serviceStart(c);
                QCOMPARE(start.program, c.host.sshTarget.isEmpty() ? QString("systemd-run") : QString("ssh"));
                QVERIFY(start.shell().contains(p.id));
                QVERIFY(serviceCommand(c, "stop").shell().contains(p.id));
            }
        }
    }
    void shellQuotingAndTransportSelection() {
        QTemporaryDir dir;
        const auto dangerous = dir.filePath("a'; touch SHOULD_NOT_EXIST; $(false)");
        QProcess shell;
        shell.start("sh", {"-c", Command{"printf", {"%s", dangerous}, {}, {}}.shell()});
        QVERIFY(shell.waitForFinished());
        QCOMPARE(QString::fromUtf8(shell.readAllStandardOutput()), dangerous);
        QVERIFY(!QFileInfo::exists("SHOULD_NOT_EXIST"));
        for (const auto& transport : frontendTransports()) {
            auto p = Profile::create();
            p.frontend.select(transport);
            const auto plan = LaunchPlan::forProfile(p);
            QVERIFY(plan.ui.command.arguments.contains("codex-ui-" + transport));
            QCOMPARE(plan.ui.command.arguments.first(4), QStringList({"--config-file", "/dev/null", "codex-ui", "--managed=true"}));
            QVERIFY(!plan.probe.arguments.contains("--managed=true"));
            QVERIFY(!plan.child.command.arguments.contains("--managed=true"));
            if (transport == "stdio") {
                QVERIFY(plan.probe.program.isEmpty());
                QVERIFY(plan.backends.isEmpty());
                QVERIFY(plan.ui.command.arguments.contains("--exec"));
                QVERIFY(plan.child.command.arguments.contains("codex-bridge-stdio"));
            } else {
                QVERIFY(plan.probe.arguments.contains("codex-controller-" + transport));
                QVERIFY(plan.probe.arguments.contains("--json"));
                QVERIFY(!plan.probe.arguments.contains("--events=false"));
                QVERIFY(plan.instructions(p).contains(plan.probe.shell()));
            }
            if (transport != "unix") {
                QVERIFY(plan.ui.command.arguments.contains("--disabled=true"));
            }
        }
    }
    void homeLock_data() {
        QTest::addColumn<QString>("provider");
        QTest::newRow("bridge-owned") << QString("stdio");
        QTest::newRow("separate") << QString("unix");
    }
    void homeLock() {
        QFETCH(QString, provider);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto profile = Profile::create();
        profile.provider.select(provider, true);
        profile.codexHome = directory.filePath("home with spaces and ${HOME}");
        QVERIFY(QDir().mkpath(profile.codexHome));
        auto& executable = provider == "stdio" ? profile.bridgeExecutable : profile.appServerExecutable;
        executable = directory.filePath("service with spaces");
        writeFile(executable,
                  "#!/bin/sh\n"
                  "case \"$1 $2\" in\n"
                  "  \"app-server --help\") echo --listen; exit 0;;\n"
                  "  -S\\ *) echo '#@ snodec.meta begin document'; echo '#@ {\"schema\":\"snodec.config.comment-meta\"}'; exit 0;;\n"
                  "esac\n"
                  "echo $$\n"
                  "read -r input\n",
                  true);
        const auto plan = LaunchPlan::forProfile(profile);
        const auto& owner = plan.backends.first();
        const auto service = serviceStart(owner);
        auto invocation = service.arguments.mid(service.arguments.indexOf("--") + 1);
        QVERIFY(invocation.contains(directory.filePath("home with spaces and $${HOME}/.codexmanager-runtime.lock")));
        invocation.replaceInStrings("$$", "$");
        const auto manual = owner.launchCommand();
        QCOMPARE(invocation, QStringList{manual.program} + manual.arguments);
        QCOMPARE(invocation.count(executable), 1);
        for (const auto& other : plan.backends.mid(1) + QVector<Component>{plan.ui}) {
            QVERIFY(!serviceStart(other).arguments.contains("flock"));
        }

        QProcess running;
        running.start(invocation.first(), invocation.mid(1));
        QVERIFY(running.waitForReadyRead());
        QCOMPARE(running.readLine().trimmed().toLongLong(), running.processId());
        QProcess checking;
        startConfigurationCheck(checking, owner);
        QVERIFY(checking.waitForFinished());
        QVERIFY(owner.acceptsConfiguration(checking.exitCode(), QString::fromUtf8(checking.readAllStandardOutput())));

        QProcess competing;
        competing.start(invocation.first(), invocation.mid(1));
        competing.closeWriteChannel();
        QVERIFY(competing.waitForFinished());
        QCOMPARE(competing.exitCode(), 1);
        QVERIFY(competing.readAllStandardOutput().isEmpty());
        running.terminate();
        QVERIFY(running.waitForFinished());
        competing.start(invocation.first(), invocation.mid(1));
        QVERIFY(competing.waitForReadyRead());
        QCOMPARE(competing.readLine().trimmed().toLongLong(), competing.processId());
        competing.write("stop\n");
        QVERIFY(competing.waitForFinished());
        QCOMPARE(competing.exitCode(), 0);
    }
    void independentHomesAndOwnedLifecycle() {
        FixtureTools tools;
        auto a = Profile::create("A");
        a.codexHome = tools.dir.filePath("home-a");
        a.probeExecutable = tools.dir.filePath("probe");
        auto b = Profile::create("B");
        b.codexHome = tools.dir.filePath("home-b");
        b.probeExecutable = a.probeExecutable;
        QVERIFY(b.errors({a}).isEmpty());
        QVERIFY(a.unit("bridge") != b.unit("bridge"));
        ProfileRuntime one(a), two(b);
        one.start();
        two.start();
        QTRY_VERIFY_WITH_TIMEOUT(one.ready() && two.ready(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!one.busy() && !two.busy(), 10000);
        QTRY_VERIFY(one.components().value("CodexUI").startsWith("Running"));
        QFile starts(tools.dir.filePath("starts"));
        QVERIFY(starts.open(QIODevice::ReadOnly));
        QCOMPARE(starts.readAll().count('\n'), 4);
        starts.close();
        one.start();
        QTRY_VERIFY_WITH_TIMEOUT(!one.busy(), 10000);
        QVERIFY(starts.open(QIODevice::ReadOnly));
        QCOMPARE(starts.readAll().count('\n'), 4);
        one.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!one.busy(), 10000);
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(a.unit("bridge"))));
        QVERIFY(QFileInfo::exists(tools.dir.filePath(b.unit("bridge"))));
        two.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!two.busy(), 10000);
    }
    void externalComponentsAndSshLoss() {
        FixtureTools tools;
        auto p = Profile::create("External");
        p.bridge.ownership = Ownership::External;
        p.provider.select("websocket-ipv4", true);
        p.appServer.ownership = Ownership::External;
        p.probeExecutable = tools.dir.filePath("probe");
        p.codexHome = tools.dir.filePath("external-home");
        ProfileRuntime external(p);
        external.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(external.ready(), 10000);
        QVERIFY(!QFileInfo::exists(tools.dir.filePath("starts")));
        QVERIFY(!QDir(p.codexHome).exists());
        external.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!external.busy(), 10000);
        p.bridge.ownership = Ownership::Ssh;
        p.bridge.sshTarget = "remote";
        p.frontend.select("ipv4");
        qputenv("CODEXMANAGER_FAIL_SSH", "1");
        ProfileRuntime remote(p);
        remote.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(!remote.busy(), 10000);
        QVERIFY(remote.components().value("Bridge").contains("supervision unavailable"));
        QVERIFY(remote.status().contains("SSH supervision unavailable"));
    }
    void monitorRemainsObserver() {
        FixtureTools tools;
        qputenv("CODEXMANAGER_RECLAIM_CONTROL", "1");
        auto p = Profile::create();
        p.bridge.ownership = Ownership::External;
        p.probeExecutable = tools.dir.filePath("probe");
        ProfileRuntime runtime(p);
        runtime.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(runtime.ready() && !runtime.busy(), 5000);
        QFile file(tools.dir.filePath("releases"));
        QTRY_VERIFY_WITH_TIMEOUT(file.exists(), 5000);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("2"));
        runtime.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy(), 5000);
        QVERIFY(!runtime.ready());
    }
    void unixProviderOrderingRecoveryAndOwnership() {
        FixtureTools tools;
        auto p = Profile::create("Remote Unix");
        p.codexHome = tools.dir.filePath("home");
        p.bridge.ownership = Ownership::Ssh;
        p.bridge.sshTarget = "host-b";
        p.appServer.ownership = Ownership::Ssh;
        p.appServer.sshTarget = "host-b";
        p.provider.select("unix", true);
        p.frontend.select("ipv4");
        p.probeExecutable = tools.dir.filePath("probe");
        {
            ProfileRuntime runtime(p);
            runtime.start(false);
            QTRY_VERIFY_WITH_TIMEOUT(runtime.ready() && !runtime.busy(), 10000);
            QFile f(tools.dir.filePath("starts"));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), (p.unit("appserver") + '\n' + p.unit("bridge") + '\n').toUtf8());
            qputenv("CODEXMANAGER_FAIL_SSH", "1");
            runtime.refresh();
            QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy(), 10000);
            QVERIFY(runtime.hasOwnedProcesses());
            QVERIFY(runtime.components().value("Bridge").contains("unknown"));
            qunsetenv("CODEXMANAGER_FAIL_SSH");
            runtime.start(false);
            QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy() && runtime.ready(), 10000);
        }
        ProfileRuntime adopted(p);
        adopted.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(adopted.ready() && !adopted.busy(), 10000);
        QFile f(tools.dir.filePath("starts"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll().count('\n'), 2);
        qputenv("CODEXMANAGER_FOREIGN_UNIT", "1");
        adopted.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!adopted.busy(), 10000);
        QVERIFY(QFileInfo::exists(tools.dir.filePath(p.unit("bridge"))));
        QVERIFY(adopted.components().value("Bridge").contains("conflict"));
        qunsetenv("CODEXMANAGER_FOREIGN_UNIT");
        adopted.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!adopted.busy(), 10000);
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(p.unit("bridge"))));
    }
    void startupFailureAndCancellation() {
        FixtureTools tools;
        auto p = Profile::create();
        p.codexHome = tools.dir.filePath("home");
        p.probeExecutable = tools.dir.filePath("probe");
        qputenv("CODEXMANAGER_FAIL_START", "1");
        ProfileRuntime runtime(p);
        runtime.start();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy(), 10000);
        QVERIFY(!runtime.ready());
        QVERIFY(runtime.status().contains("Could not start"));
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(p.unit("ui"))));
        qunsetenv("CODEXMANAGER_FAIL_START");
        runtime.start();
        runtime.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.busy(), 10000);
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(p.unit("bridge"))));
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(p.unit("ui"))));
    }
    void installedBrowserListenerConfigurations() {
        QTemporaryDir dir;
        const auto bridge = QStandardPaths::findExecutable("codex-bridge");
        QVERIFY(!bridge.isEmpty());
        const auto certificate = dir.filePath("certificate.pem");
        writeFile(certificate, "configuration-only fixture\n");
        for (const auto& transport : browserTransports().mid(1)) {
            auto profile = Profile::create();
            profile.bridgeExecutable = bridge;
            profile.browser.select(transport);
            profile.browser.port = 4812;
            profile.browser.certificate = profile.browser.privateKey = certificate;
            profile.browser.webSocketPath = profile.frontend.webSocketPath = "/selected-profile";
            if (transport.endsWith("ipv6")) {
                profile.browser.host = profile.browser.bindHost = "::1";
            }
            const auto component = LaunchPlan::forProfile(profile).backends.last();
            QProcess process;
            startConfigurationCheck(process, component);
            QVERIFY(process.waitForFinished(10000));
            const auto output = QString::fromUtf8(process.readAllStandardOutput());
            QVERIFY2(component.acceptsConfiguration(process.exitCode(), output), qPrintable(output));
            QVERIFY(output.contains("codex-bridge-" + transport));
        }
    }
    void rejectedCommandConfigurations_data() {
        QTest::addColumn<QString>("program");
        for (const auto* name : {"codex-bridge", "codex-controller", "codex-ui"}) {
            QTest::newRow(name) << QString::fromLatin1(name);
        }
    }
    void rejectedCommandConfigurations() {
        QFETCH(QString, program);
        const auto executable = program == "codex-ui" ? QString(CODEXMANAGER_UI_EXECUTABLE) : QStandardPaths::findExecutable(program);
        QVERIFY(!executable.isEmpty());
        const auto plan = LaunchPlan::forProfile(Profile::create());
        Component component = program == "codex-ui"       ? plan.ui
                              : program == "codex-bridge" ? plan.backends.last()
                                                          : Component{"Probe", {}, {}, plan.probe};
        component.command.program = executable;
        component.command.arguments = {"--config-file", "/dev/null", program + "-unavailable"};
        QProcess process;
        startConfigurationCheck(process, component);
        QVERIFY(process.waitForFinished(10000));
        const auto output = QString::fromUtf8(process.readAllStandardOutput());
        QVERIFY(output.contains(program + "-unavailable"));
        QVERIFY(output.contains("snodec.config.comment-meta"));
        QVERIFY(!output.contains("Detected locale"));
        QVERIFY(!component.acceptsConfiguration(process.exitCode(), output));
    }
    void inheritedBridgeDescriptors() {
        QTemporaryDir dir;
        auto p = Profile::create();
        p.bridgeExecutable = QStandardPaths::findExecutable("codex-bridge");
        p.bridgeConfig = dir.filePath("bridge.conf");
        const auto verifyRejected = [](const Component& component) {
            QProcess process;
            startConfigurationCheck(process, component);
            QVERIFY(process.waitForFinished(5000));
            const auto output = QString::fromUtf8(process.readAllStandardOutput());
            QVERIFY2(output.startsWith("#@ snodec.meta begin document\n"), qPrintable(output.left(300)));
            QVERIFY(output.contains("snodec.config.comment-meta"));
            QVERIFY(!component.acceptsConfiguration(process.exitCode(), output));
        };
        writeFile(p.bridgeConfig, "codex-bridge-stdio.disabled=false\n");
        verifyRejected(LaunchPlan::forProfile(p).backends.last());
        p.frontend.select("stdio");
        for (const auto* setting : {"input-fd=8", "output-fd=2", "ownership=\"borrow\""}) {
            writeFile(p.bridgeConfig, QByteArray("codex-bridge-stdio.local.") + setting + "\n");
            verifyRejected(LaunchPlan::forProfile(p).child);
        }
    }

    void installedTransportDiscovery_data() {
        QTest::addColumn<QString>("mode");
        QTest::newRow("default-listener") << QStringLiteral("default");
        QTest::newRow("custom-listener") << QStringLiteral("custom");
        QTest::newRow("private-without-probe") << QStringLiteral("private");
    }

    void installedTransportDiscovery() {
        QFETCH(QString, mode);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto profile = Profile::create();
        profile.uiExecutable = CODEXMANAGER_UI_EXECUTABLE;
        const auto probe = QStandardPaths::findExecutable(profile.probeExecutable);
        if (mode == "private") {
            profile.frontend.select("stdio");
            profile.probeExecutable = directory.filePath("no probe");
        } else {
            QVERIFY(!probe.isEmpty());
            if (mode == "custom") {
                profile.probeExecutable = directory.filePath("custom probe");
                QVERIFY(QFile::link(probe, profile.probeExecutable));
            }
            const auto saved = Profile::fromJson(profile.toJson());
            QCOMPARE(saved.probeExecutable, profile.probeExecutable);
            QCOMPARE(LaunchPlan::forProfile(saved).probe.program, profile.probeExecutable);
        }
        QJsonObject capabilities;
        QObject owner;
        ManagerController::discover(&owner, profile, [&](QJsonObject result) {
            capabilities = std::move(result);
        });
        QTRY_VERIFY_WITH_TIMEOUT(!capabilities.isEmpty(), 12000);
        QVERIFY(capabilities.value("supported").toBool());
        const auto transports = capabilities.value("frontend").toArray();
        QVERIFY(transports.contains("stdio"));
        QCOMPARE(transports.contains("unix"), mode != "private");
        if (mode == "private") {
            QCOMPARE(transports.size(), 1);
        }
    }

    void installedCommandConfigurations() {
        QTemporaryDir dir;
        const QString bridge = QStandardPaths::findExecutable("codex-bridge");
        const QString probe = QStandardPaths::findExecutable("codex-controller");
        QVERIFY(!bridge.isEmpty());
        QVERIFY(!probe.isEmpty());
        const QString certificate = dir.filePath("certificate.pem");
        writeFile(certificate, "configuration-only fixture\n");
        for (const auto& transport : frontendTransports()) {
            for (const auto& provider : {"stdio", "unix", "websocket-ipv4", "websocket-ipv6"}) {
                auto p = Profile::create();
                p.codexHome = dir.filePath("home");
                p.bridgeExecutable = bridge;
                p.probeExecutable = probe;
                p.uiExecutable = CODEXMANAGER_UI_EXECUTABLE;
                p.provider.select(provider, true);
                p.frontend.select(transport);
                if (transport.contains("ipv6")) {
                    p.frontend.host = "::1";
                    p.frontend.bindHost = "::1";
                }
                if (transport.startsWith("rfcomm")) {
                    p.frontend.channel = 1;
                    p.frontend.host = "00:00:00:00:00:00";
                    p.frontend.bindHost = p.frontend.host;
                }
                p.frontend.certificate = certificate;
                p.frontend.privateKey = certificate;
                p.frontend.caCertificate = certificate;
                const auto plan = LaunchPlan::forProfile(p);
                QVector<Component> components{p.privateBridge() ? plan.child : plan.backends.last(), plan.ui};
                if (!p.privateBridge()) {
                    components.push_back({"Probe", Host{}, {}, plan.probe});
                }
                for (const auto& component : components) {
                    QProcess process;
                    startConfigurationCheck(process, component);
                    QVERIFY2(process.waitForFinished(50000),
                             qPrintable(transport + '/' + provider + '/' + component.name + ": " + process.errorString()));
                    const auto output = process.readAllStandardOutput();
                    QVERIFY2(component.acceptsConfiguration(process.exitCode(), QString::fromUtf8(output)),
                             qPrintable(transport + '/' + provider + '/' + component.name + ": " + QString::fromUtf8(output)));
                }
            }
        }
    }
    void editorConfigurationAndCapabilities() {
        FixtureTools tools;
        auto p = Profile::create("Before");
        p.codexHome = tools.dir.filePath("home");
        ProfileEditor editor(p, {});
        editor.resize(640, 480);
        editor.show();
        QApplication::processEvents();
        QVERIFY(editor.width() <= 640 && editor.height() <= 480);
        const auto combos = editor.findChildren<QComboBox*>();
        auto frontend = std::find_if(combos.cbegin(), combos.cend(), [](QComboBox* combo) {
            return combo->findData("rfcomm-tls") >= 0;
        });
        QVERIFY(frontend != combos.cend());
        QTRY_VERIFY_WITH_TIMEOUT((*frontend)->isEnabled(), 5000);
        auto fields = editor.findChildren<QLineEdit*>();
        auto name = std::find_if(fields.cbegin(), fields.cend(), [](QLineEdit* field) {
            return field->accessibleName() == "Name";
        });
        QVERIFY(name != fields.cend());
        (*name)->setText("After & independent");
        const auto descriptions = editor.findChildren<QPlainTextEdit*>();
        const auto description = std::find_if(descriptions.cbegin(), descriptions.cend(), [](const auto* field) {
            return field->accessibleName() == "Description";
        });
        QVERIFY(description != descriptions.cend());
        (*description)->setPlainText("First paragraph\n\nSecond paragraph");
        (*frontend)->setCurrentIndex((*frontend)->findData("websocket-ipv6"));
        auto* buttons = editor.findChild<QDialogButtonBox*>();
        QVERIFY(buttons);
        QTest::mouseClick(buttons->button(QDialogButtonBox::Save), Qt::LeftButton);
        QCOMPARE(editor.result(), int(QDialog::Accepted));
        QCOMPARE(editor.profile().name, QString("After & independent"));
        QCOMPARE(editor.profile().description, QString("First paragraph\n\nSecond paragraph"));
        QCOMPARE(editor.profile().frontend.instance(), QString("websocket-ipv6"));
    }
    void editorLocalPathSelection() {
        FixtureTools tools;
        auto p = Profile::create("Picker fixture");
        p.codexHome = tools.dir.filePath("home α");
        QVERIFY(QDir().mkpath(p.codexHome));
        const auto chosen = tools.dir.filePath("key α.pem");
        writeFile(chosen, "fixture");
        p.frontend.select("tls-ipv4");
        p.frontend.certificate = chosen;
        p.frontend.privateKey = chosen;
        p.provider.select("unix", true);
        ProfileEditor editor(p, {});
        editor.show();
        QComboBox* frontend = nullptr;
        for (auto* combo : editor.findChildren<QComboBox*>()) {
            if (combo->findData("rfcomm-tls") >= 0) {
                frontend = combo;
            }
        }
        QVERIFY(frontend);
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(frontend->isEnabled(), 5000);
        int selections = 0;
        for (auto* field : editor.findChildren<QLineEdit*>()) {
            const auto label = field->accessibleName();
            auto* browse = field->parentWidget()->findChild<QPushButton*>();
            if (browse && browse->accessibleName() == "Choose local " + label) {
                auto* tabs = editor.findChild<QTabWidget*>();
                QVERIFY(tabs);
                for (int tab = 0; tab < tabs->count(); ++tab) {
                    if (tabs->widget(tab)->isAncestorOf(field)) {
                        tabs->setCurrentIndex(tab);
                    }
                }
                if (browse->isVisible()) {
                    editor.activateWindow();
                    QTRY_VERIFY_WITH_TIMEOUT(editor.isActiveWindow(), 1000);
                    field->setFocus(Qt::TabFocusReason);
                    QTRY_VERIFY_WITH_TIMEOUT(field->hasFocus(), 1000);
                    QVERIFY(browse->isVisible());
                    QVERIFY(browse->focusPolicy() != Qt::NoFocus);
                    QTest::keyClick(field, Qt::Key_Tab);
                    QVERIFY2(browse->hasFocus(),
                             qPrintable(label + ": focus=" +
                                        (QApplication::focusWidget() ? QApplication::focusWidget()->metaObject()->className() : "none")));
                    const bool directory = label == "CODEX_HOME" || label == "Working directory";
                    const bool socket = label == "Unix socket";
                    const QString previous = field->text();
                    const QString path = socket                                   ? tools.dir.filePath("chosen.sock")
                                         : label == "Executable"                  ? tools.dir.filePath(QFileInfo(previous).fileName())
                                         : directory                              ? p.codexHome
                                         : label == "CodexUI executable"          ? tools.dir.filePath("codex-ui")
                                         : label == "Readiness client executable" ? tools.dir.filePath("probe")
                                                                                  : chosen;
                    QTest::mouseClick(browse, Qt::LeftButton);
                    QPointer<QFileDialog> dialog = field->findChild<QFileDialog*>();
                    QVERIFY(dialog && dialog->isVisible());
                    QVERIFY(!dialog->testOption(QFileDialog::DontUseNativeDialog));
                    QCOMPARE(dialog->fileMode(),
                             directory ? QFileDialog::Directory
                             : socket  ? QFileDialog::AnyFile
                                       : QFileDialog::ExistingFile);
                    dialog->reject();
                    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                    QVERIFY(dialog.isNull());
                    QCOMPARE(field->text(), previous);
                    QTest::mouseClick(browse, Qt::LeftButton);
                    dialog = field->findChild<QFileDialog*>();
                    QVERIFY(dialog);
                    dialog->selectFile(path);
                    QVERIFY(QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection));
                    QTRY_COMPARE(field->text(), path);
                    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                    QVERIFY(dialog.isNull());
                    if (label.endsWith("executable")) {
                        QVERIFY(!frontend->isEnabled());
                    }
                    ++selections;
                }
            }
        }
        QCOMPARE(selections, 15);
        auto* check = editor.findChild<QPushButton*>();
        for (auto* button : editor.findChildren<QPushButton*>()) {
            if (button->text() == "Check installed transports") {
                check = button;
            }
        }
        QVERIFY(check);
        QVERIFY(check->isEnabled());
        check->click();
        QTRY_VERIFY_WITH_TIMEOUT(frontend->isEnabled(), 5000);
        auto* buttons = editor.findChild<QDialogButtonBox*>();
        QVERIFY(buttons);
        QString warning;
        QTimer::singleShot(0, &editor, [&] {
            if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                warning = dialog->text();
                dialog->accept();
            }
        });
        buttons->button(QDialogButtonBox::Save)->click();
        QVERIFY2(warning.isEmpty(), qPrintable(warning));
        QCOMPARE(editor.result(), int(QDialog::Accepted));
        QCOMPARE(editor.profile().codexHome, p.codexHome);
        QCOMPARE(editor.profile().bridge.identityFile, chosen);
        QCOMPARE(editor.profile().appServer.identityFile, chosen);
        QCOMPARE(editor.profile().frontend.caCertificate, chosen);
        QCOMPARE(editor.profile().bridgeConfig, chosen);
        QCOMPARE(editor.profile().probeConfig, chosen);
        QCOMPARE(editor.profile().uiExecutable, tools.dir.filePath("codex-ui"));
        QCOMPARE(editor.profile().probeExecutable, tools.dir.filePath("probe"));
    }
    void hostPathBrowsingTracksLiveOwnership() {
        FixtureTools tools;
        auto p = Profile::create("Locality");
        p.codexHome = tools.dir.filePath("home");
        ProfileEditor editor(p, {});
        editor.show();
        QGroupBox* bridge = nullptr;
        QGroupBox* app = nullptr;
        QComboBox* provider = nullptr;
        for (auto* group : editor.findChildren<QGroupBox*>()) {
            if (group->title() == "Bridge process") {
                bridge = group;
            } else if (group->title().contains("app-server executable")) {
                app = group;
            }
        }
        for (auto* combo : editor.findChildren<QComboBox*>()) {
            if (combo->findData("stdio") >= 0 && combo->findData("rfcomm") < 0) {
                provider = combo;
            }
        }
        QVERIFY(bridge && app && provider);
        const auto field = [](QWidget* parent, const QString& label) {
            QLineEdit* found = nullptr;
            for (auto* edit : parent->findChildren<QLineEdit*>()) {
                if (edit->accessibleName() == label) {
                    found = edit;
                }
            }
            return found;
        };
        auto* bridgeTarget = field(bridge, "Host / SSH alias");
        auto* appTarget = field(app, "Host / SSH alias");
        auto* home = field(&editor, "CODEX_HOME");
        auto* bridgeExecutable = field(bridge, "Executable");
        auto* appExecutable = field(app, "Executable");
        auto* bridgeOwner = bridge->findChild<QComboBox*>();
        auto* appOwner = app->findChild<QComboBox*>();
        QVERIFY(bridgeTarget && appTarget && home && bridgeExecutable && appExecutable && bridgeOwner && appOwner);
        const auto browse = [](QLineEdit* edit) {
            return edit->parentWidget()->findChild<QPushButton*>();
        };
        for (const auto& mode : {QString("stdio"), QString("unix")}) {
            provider->setCurrentIndex(provider->findData(mode));
            for (auto bridgeMode : {Ownership::Local, Ownership::Ssh, Ownership::External}) {
                bridgeOwner->setCurrentIndex(bridgeOwner->findData(int(bridgeMode)));
                bridgeTarget->setText(bridgeMode == Ownership::Ssh ? "bridge.example" : "");
                for (auto appMode : {Ownership::Local, Ownership::Ssh, Ownership::External}) {
                    appOwner->setCurrentIndex(appOwner->findData(int(appMode)));
                    appTarget->setText(appMode == Ownership::Ssh ? "app.example" : "");
                    const bool bridgeLocal = bridgeMode == Ownership::Local;
                    const bool effectiveLocal = mode == "stdio" ? bridgeLocal : appMode == Ownership::Local;
                    QCOMPARE(!browse(bridgeExecutable)->isHidden(), bridgeLocal);
                    QCOMPARE(!browse(appExecutable)->isHidden(), effectiveLocal);
                    QCOMPARE(!browse(home)->isHidden(), effectiveLocal);
                }
            }
        }
        provider->setCurrentIndex(provider->findData("stdio"));
        bridgeOwner->setCurrentIndex(bridgeOwner->findData(int(Ownership::Local)));
        bridgeTarget->setText("remote.example");
        QVERIFY(browse(home)->isHidden());
        bridgeTarget->clear();
        QVERIFY(!browse(home)->isHidden());
        for (auto* group : editor.findChildren<QGroupBox*>()) {
            if (group->title() == "CodexUI ↔ bridge" || group->title() == "Bridge ↔ app-server") {
                auto* transport = group->findChild<QComboBox*>();
                for (int index = 0; index < transport->count(); ++index) {
                    transport->setCurrentIndex(index);
                    const auto mode = transport->currentData().toString();
                    const bool secured = mode.contains("tls") || mode.startsWith("wss");
                    for (auto* edit : group->findChildren<QLineEdit*>()) {
                        const auto label = edit->accessibleName();
                        if (!label.isEmpty()) {
                            const bool expected =
                                label == "Unix socket" ? mode == "unix"
                                : label == "WebSocket path"
                                    ? transport != provider && (mode.contains("websocket") || mode.startsWith("wss"))
                                : label.startsWith("Bridge TLS") || label == "Client CA certificate" || label == "TLS server name (SNI)"
                                    ? secured
                                    : mode != "stdio" && mode != "unix";
                            QCOMPARE(edit->isVisibleTo(group), expected);
                        }
                    }
                }
            }
        }
        provider->setCurrentIndex(provider->findData("stdio"));
        const auto evidence = qEnvironmentVariable("CODEXMANAGER_EVIDENCE_DIR");
        auto* tabs = editor.findChild<QTabWidget*>();
        for (int tab = 0; tab < tabs->count(); ++tab) {
            if (tabs->widget(tab)->isAncestorOf(bridge)) {
                tabs->setCurrentIndex(tab);
            }
        }
        bridgeExecutable->setText("/local/" + QString("long-directory/").repeated(30));
        for (const auto width : {560, 780}) {
            editor.resize(width, 700);
            QCoreApplication::processEvents();
            QVERIFY(browse(bridgeExecutable)->width() >= browse(bridgeExecutable)->minimumSizeHint().width());
            if (!evidence.isEmpty()) {
                QDir().mkpath(evidence);
                QVERIFY(editor.grab().save(evidence + "/host-paths-" + QString::number(width) + ".png"));
            }
        }
        QCOMPARE(editor.profile().bridge.sshTarget, p.bridge.sshTarget);
        QCOMPARE(editor.profile().appServer.ownership, p.appServer.ownership);
    }
    void closeDuringDiscoveryAndSupervision() {
        QTest::failOnWarning(QRegularExpression("QProcess: Destroyed while process.*"));
        FixtureTools tools;
        auto p = Profile::create();
        p.codexHome = tools.dir.filePath("home");
        qputenv("CODEXMANAGER_SLOW_HELP", "1");
        {
            ProfileEditor editor(p, {});
            editor.show();
            QTest::qWait(10);
        }
        QTRY_VERIFY(QCoreApplication::instance()->findChildren<QProcess*>(Qt::FindDirectChildrenOnly).empty());
        qunsetenv("CODEXMANAGER_SLOW_HELP");
        QString error;
        const auto path = tools.dir.filePath("profiles.json");
        QVERIFY(ProfileStore(path).save({p}, &error));
        {
            ManagerController manager(path);
            ManagerWindow window(manager);
            window.show();
            const auto runtimes = manager.findChildren<ProfileRuntime*>();
            QCOMPARE(runtimes.size(), 1);
            runtimes.first()->start(false);
            QApplication::processEvents();
        }
        QVERIFY(!QFileInfo::exists(tools.dir.filePath(p.unit("bridge"))));
    }
    void profileWindowActivationAndIdentity() {
        QTemporaryDir dir;
        qputenv("CODEXUI_MANAGER_SOCKET", dir.filePath("window.sock").toUtf8());
        qputenv("CODEXUI_PROFILE_NAME", "Example profile");
        QWidget window;
        window.setStyleSheet("QWidget { padding: 1px; }");
        qputenv("CODEXUI_PROFILE_ACCENT", "#5471a6");
        codexui::ProfileWindow first;
        QCOMPARE(first.prepare(), 0);
        QVERIFY(first.attach(window));
        QCOMPARE(window.windowTitle(), QString("Example profile · CodexUI"));
        QVERIFY(window.styleSheet().contains("padding: 1px"));
        QVERIFY(window.styleSheet().contains("#5471a6"));
        qunsetenv("CODEXUI_PROFILE_ACCENT");
        codexui::ProfileWindow second;
        QCOMPARE(second.prepare(), 1);
        QTRY_VERIFY(window.isVisible());
        qunsetenv("CODEXUI_MANAGER_SOCKET");
        qunsetenv("CODEXUI_PROFILE_NAME");
    }
    void liveLocalProfiles() {
        if (!qEnvironmentVariableIsSet("CODEXMANAGER_LIVE_QUALIFICATION")) {
            QSKIP("Run explicitly with isolated real systemd services; see profile-manager qualification.");
        }
        QTemporaryDir dir;
        auto a = Profile::create("Qualification stdio");
        auto b = Profile::create("Qualification Unix");
        a.codexHome = dir.filePath("home-a");
        b.codexHome = dir.filePath("home-b");
        b.provider.select("unix", true);
        for (auto* p : {&a, &b}) {
            p->bridgeExecutable = QStandardPaths::findExecutable("codex-bridge");
            p->appServerExecutable = QStandardPaths::findExecutable("codex");
            p->probeExecutable = QStandardPaths::findExecutable("codex-controller");
            p->uiExecutable = CODEXMANAGER_UI_EXECUTABLE;
        }
        const auto registry = dir.filePath("profiles.json");
        QString error;
        QVERIFY2(ProfileStore(registry).save({a, b}, &error), qPrintable(error));
        ManagerController manager(registry);
        ManagerWindow window(manager);
        window.show();
        auto& one = *manager.runtime(a.id);
        auto& two = *manager.runtime(b.id);
        connect(&one, &ProfileRuntime::logAdded, this, [](const QString& line) {
            qInfo().noquote() << "stdio:" << line;
        });
        connect(&two, &ProfileRuntime::logAdded, this, [](const QString& line) {
            qInfo().noquote() << "unix:" << line;
        });
        connect(&one, &ProfileRuntime::changed, this, [&] {
            qInfo().noquote() << "stdio state:" << one.status();
        });
        connect(&two, &ProfileRuntime::changed, this, [&] {
            qInfo().noquote() << "unix state:" << two.status();
        });
        const auto cleanup = qScopeGuard([&] {
            for (auto* runtime : manager.runtimes()) {
                runtime->stop();
            }
            QElapsedTimer timer;
            timer.start();
            const auto busy = [&] {
                const auto runtimes = manager.runtimes();
                return std::any_of(runtimes.cbegin(), runtimes.cend(), [](auto* runtime) {
                    return runtime->busy();
                });
            };
            while (busy() && timer.elapsed() < 25000) {
                QTest::qWait(20);
            }
            const auto runtimes = manager.runtimes();
            if (std::none_of(runtimes.cbegin(), runtimes.cend(), [](auto* runtime) {
                    return runtime->hasOwnedProcesses();
                })) {
                for (const auto& p : {a, b}) {
                    for (const auto& socket : {p.frontend.socketPath, p.provider.socketPath, p.runtimeSocket()}) {
                        QFile::remove(socket);
                        QFile::remove(socket + ".lock");
                    }
                }
            }
        });
        QList<QPushButton*> launchButtons;
        for (auto* button : window.findChildren<QPushButton*>()) {
            if (button->text() == "Start && open") {
                launchButtons.push_back(button);
            }
        }
        QCOMPARE(launchButtons.size(), 2);
        for (auto* button : launchButtons) {
            QVERIFY(button->isVisible());
            QVERIFY(button->isEnabled());
            QTest::mouseClick(button, Qt::LeftButton);
        }
        QTRY_VERIFY2_WITH_TIMEOUT(
            one.ready() && two.ready(), qPrintable(one.status() + '\n' + one.logs() + '\n' + two.status() + '\n' + two.logs()), 12000);
        QTRY_VERIFY_WITH_TIMEOUT(!one.busy() && !two.busy(), 20000);
        QTRY_COMPARE_WITH_TIMEOUT(one.accountState(), ProfileRuntime::AccountState::SignedOut, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(two.accountState(), ProfileRuntime::AccountState::SignedOut, 10000);
        // Explicit browsing remains available without authenticating or sending inference.
        for (auto* button : launchButtons) {
            QCOMPARE(button->text(), QString("Open CodexUI"));
            QVERIFY(button->isEnabled());
            QTest::mouseClick(button, Qt::LeftButton);
        }
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(a.runtimeSocket()) && QFileInfo::exists(b.runtimeSocket()), 20000);
        QLocalSocket first, second;
        first.connectToServer(a.runtimeSocket());
        second.connectToServer(b.runtimeSocket());
        QVERIFY(first.waitForConnected(1000));
        QVERIFY(second.waitForConnected(1000));
        first.disconnectFromServer();
        second.disconnectFromServer();
        QVERIFY(manager.request("native", {{"id", a.id}}).value("error").toString().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!one.busy(), 10000);
        QSignalSpy deleted(&manager, &ManagerController::deletionFinished);
        const auto deletion =
            manager.request("delete", {{"id", a.id}, {"name", a.name}, {"exclusive", true}, {"revision", manager.revision()}});
        QVERIFY2(deletion.value("error").toString().isEmpty(), qPrintable(deletion.value("error").toString()));
        QTRY_COMPARE_WITH_TIMEOUT(deleted.size(), 1, 20000);
        QVERIFY2(deleted.first().at(1).toBool(), qPrintable(deleted.first().last().toString()));
        QVERIFY(!QFileInfo::exists(a.codexHome));
        QVERIFY(!QFileInfo::exists(a.settingsDirectory()));
        QVERIFY(manager.runtime(a.id) == nullptr);
        QVERIFY(two.ready());
        two.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!two.busy(), 20000);
        QVERIFY(!two.hasOwnedProcesses());
    }
    void managerOverviewAndCreationDialog() {
        FixtureTools tools;
        Profile p = Profile::create("Research");
        p.codexHome = tools.dir.filePath("home");
        p.bridge.ownership = Ownership::External;
        QString error;
        const auto file = tools.dir.filePath("profiles.json");
        QVERIFY(ProfileStore(file).save({p}, &error));
        ManagerController manager(file);
        ManagerWindow window(manager);
        window.show();
        QTest::qWait(30);
        QVERIFY(window.isVisible());
        const auto labels = window.findChildren<QLabel*>();
        QVERIFY(std::any_of(labels.cbegin(), labels.cend(), [](QLabel* label) {
            return label->text() == "Research";
        }));
        const auto buttons = window.findChildren<QPushButton*>();
        auto it = std::find_if(buttons.cbegin(), buttons.cend(), [](QPushButton* b) {
            return b->text().contains("New profile");
        });
        QVERIFY(it != buttons.cend());
        QTimer::singleShot(30, [] {
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                dialog->reject();
            }
        });
        QTest::mouseClick(*it, Qt::LeftButton);
    }
    void managerGeometryAndDetails_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("narrow") << 740;
        QTest::newRow("normal") << 1240;
        QTest::newRow("wide") << 1600;
    }
    void managerGeometryAndDetails() {
        QFETCH(int, width);
        FixtureTools tools;
        QVector<Profile> profiles;
        for (const auto& name : {"Daily development", "Research & experiments", "Remote lab"}) {
            auto p = Profile::create(name);
            p.codexHome = tools.dir.filePath(p.id);
            p.bridge.ownership = Ownership::External;
            p.description = "An independent environment for focused work.";
            p.accent = profiles.isEmpty() ? "blue" : profiles.size() == 1 ? "purple" : "teal";
            profiles << p;
        }
        QString error;
        const auto file = tools.dir.filePath("profiles.json");
        QVERIFY(ProfileStore(file).save(profiles, &error));
        ManagerController manager(file);
        ManagerWindow window(manager);
        window.resize(width, 830);
        window.show();
        QTest::qWait(50);
        const QString evidence = qEnvironmentVariable("CODEXMANAGER_EVIDENCE_DIR");
        const auto capture = [&](const QString& name) {
            if (!evidence.isEmpty()) {
                QDir().mkpath(evidence);
                QVERIFY(window.grab().save(evidence + '/' + name + '-' + QString::number(width) + ".png"));
            }
        };
        capture("overview");
        const auto buttons = window.findChildren<QPushButton*>();
        auto detail = std::find_if(buttons.cbegin(), buttons.cend(), [](QPushButton* b) {
            return b->text() == "Details →";
        });
        QVERIFY(detail != buttons.cend());
        QTest::mouseClick(*detail, Qt::LeftButton);
        QTest::qWait(30);
        auto* tabs = window.findChild<QTabWidget*>();
        QVERIFY(tabs);
        for (int index = 0; index < tabs->count(); ++index) {
            tabs->setCurrentIndex(index);
            QTest::qWait(10);
            capture("detail-" + QString::number(index));
        }
        tabs->setCurrentIndex(0);
        const auto toolsButtons = window.findChildren<QToolButton*>();
        auto disclosure = std::find_if(toolsButtons.cbegin(), toolsButtons.cend(), [](QToolButton* b) {
            return b->text() == "Technical details";
        });
        QVERIFY(disclosure != toolsButtons.cend());
        QTest::mouseClick(*disclosure, Qt::LeftButton);
        QTest::qWait(10);
        capture("technical-expanded");
        QTimer::singleShot(50, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (dialog) {
                const auto closeEditor = qScopeGuard([dialog] {
                    dialog->reject();
                });
                auto* editorTabs = dialog->findChild<QTabWidget*>();
                if (editorTabs) {
                    for (int i = 0; i < editorTabs->count(); ++i) {
                        editorTabs->setCurrentIndex(i);
                        QApplication::processEvents();
                        if (editorTabs->tabText(i) == "Local tools") {
                            auto* area = qobject_cast<QScrollArea*>(editorTabs->currentWidget());
                            QVERIFY(area);
                            QCOMPARE(area->horizontalScrollBar()->maximum(), 0);
                        }
                        if (!evidence.isEmpty()) {
                            QVERIFY(
                                dialog->grab().save(evidence + "/editor-" + QString::number(i) + '-' + QString::number(width) + ".png"));
                        }
                    }
                }
            }
        });
        auto add = std::find_if(buttons.cbegin(), buttons.cend(), [](QPushButton* b) {
            return b->text().contains("New profile");
        });
        QVERIFY(add != buttons.cend());
        QTest::mouseClick(*add, Qt::LeftButton);
    }
};
int main(int argc, char** argv) {
    QCoreApplication::setApplicationName("CodexManagerTest");
    int result = 0;
    if (argc > 1 && QString::fromLocal8Bit(argv[1]) == "--fixture") {
        QStringList args;
        for (int i = 0; i < argc; ++i) {
            args << QString::fromLocal8Bit(argv[i]);
        }
        result = fixture(args);
    } else {
        QTemporaryDir configuration;
        qputenv("XDG_CONFIG_HOME", configuration.path().toUtf8());
        QApplication app(argc, argv);
        ManagerTest test;
        result = QTest::qExec(&test, argc, argv);
    }
    return result;
}
#include "ManagerTest.moc"
