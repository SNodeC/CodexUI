// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#include "manager/ManagerController.h"

#include "manager/DeletionPlan.h"
#include "manager/LaunchPlan.h"
#include "manager/Profile.h"
#include "manager/ProfileRuntime.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QtCore/qcompare.h>
#include <QtCore/qobjectdefs.h>
#include <algorithm>
#include <memory>
#include <qchar.h>
#include <qdebug.h>
#include <qiterator.h>
#include <qjsonvalue.h>
#include <qnamespace.h>
#include <qtypeinfo.h>
#include <ranges>
#include <type_traits>
#include <utility>

namespace codexui::manager {
    ManagerController::ManagerController(QString path, QObject* parent)
        : QObject(parent)
        , store_(std::move(path)) {
        profiles_ = store_.load(&error_);
        reconcile();
    }
    const QVector<Profile>& ManagerController::profiles() const {
        return profiles_;
    }
    const QMap<QString, ProfileRuntime*>& ManagerController::runtimes() const {
        return runtimes_;
    }
    ProfileRuntime* ManagerController::runtime(const QString& id) const {
        return runtimes_.value(id);
    }
    QString ManagerController::storePath() const {
        return store_.filePath();
    }
    QString ManagerController::error() const {
        return error_;
    }
    int ManagerController::revision() const {
        return revision_;
    }

    QString ManagerController::replace(const QVector<Profile>& profiles, int expectedRevision) {
        QString error = error_;
        if (error.isEmpty() && expectedRevision != revision_) {
            error = "Profiles changed in another interface. Reload before saving.";
        }
        for (auto it = runtimes_.cbegin(); error.isEmpty() && it != runtimes_.cend(); ++it) {
            const auto replacement = std::ranges::find(profiles, it.key(), &Profile::id);
            if ((replacement == profiles.cend() || replacement->toJson() != it.value()->profile().toJson()) &&
                (it.value()->busy() || it.value()->hasOwnedProcesses())) {
                error = "Stop owned components and verify their status before changing or removing this profile.";
            }
        }
        if (error.isEmpty() && store_.save(profiles, &error)) {
            profiles_ = profiles;
            ++revision_;
            reconcile();
            emit profilesChanged();
        }
        return error;
    }
    void ManagerController::discover(QObject* owner, const Profile& p, Reply done) {
        const bool local = p.privateBridge() || p.bridge.ownership == Ownership::Local;
        auto help = std::make_shared<QMap<QString, QString>>();
        QMap<QString, QString> tools{{"codex-ui", p.uiExecutable}, {"codex-controller", p.probeExecutable}};
        if (local) {
            tools.insert("codex-bridge", p.bridgeExecutable);
        }
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        for (const auto& [name, executable] : tools.asKeyValueRange()) {
            auto* process = new QProcess(qApp);
            connect(owner, &QObject::destroyed, process, &QProcess::kill);
            process->setProcessEnvironment(env);
            process->setStandardErrorFile(QProcess::nullDevice());
            const auto finish = [=, guard = QPointer(owner)](int code) {
                process->deleteLater();
                const bool valid =
                    (code == 0 || code == 2) && process->exitStatus() == QProcess::NormalExit && process->bytesAvailable() <= 1048576;
                help->insert(name, valid ? QString::fromUtf8(process->readAllStandardOutput()) : QString{});
                if (guard && help->size() == tools.size()) {
                    const auto has = [&](const QString& tool, const QString& key) {
                        return help->value(tool).contains('\n' + frontendInstance(tool, key) + " [OPTIONS]");
                    };
                    QJsonArray frontend, browser{"disabled"};
                    for (const auto& key : frontendTransports()) {
                        if (local ? has("codex-bridge", key) : key != "stdio") {
                            browser.append(key);
                            if (has("codex-ui", key) && (key == "stdio" || has("codex-controller", key))) {
                                frontend.append(key);
                            }
                        }
                    }
                    const auto modes = help->value("codex-bridge").section("--app-server-transport TRANSPORT:{", 1, 1);
                    const auto provider =
                        QJsonArray::fromStringList(local ? modes.section('}', 0, 0).split(',') : transportChoices(true).keys());
                    const bool supported = frontend.contains(p.frontend.instance()) && provider.contains(p.provider.instance()) &&
                                           browser.contains(p.browser.instance());
                    done({{"frontend", frontend}, {"provider", provider}, {"browser", browser}, {"supported", supported}});
                }
            };
            connect(process, &QProcess::finished, process, finish);
            connect(process, &QProcess::errorOccurred, process, [finish](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) {
                    finish(127);
                }
            });
            connect(process, &QProcess::readyReadStandardOutput, process, [process] {
                if (process->bytesAvailable() > 1048576) {
                    process->kill();
                }
            });
            QTimer::singleShot(10000, process, &QProcess::kill);
            process->start(executable, {"--config-file", "/dev/null", "--help=expanded"});
        }
    }
    void ManagerController::save(const Profile& profile, int revision, Reply done) {
        auto next = profiles_;
        const auto old = std::ranges::find(next, profile.id, &Profile::id);
        if (old == next.end()) {
            next.push_back(profile);
        } else {
            *old = profile;
        }
        discover(this, profile, [=, this](const QJsonObject& result) {
            const QString error = result.value("supported").toBool() ? replace(next, revision) : "Check installed tools and transports.";
            done(error.isEmpty() ? QJsonObject{} : QJsonObject{{"error", error}});
        });
    }
    QString ManagerController::importProfiles(const QVector<Profile>& profiles, int expectedRevision) {
        QString error;
        if (profiles.isEmpty()) {
            error = "Invalid profile document.";
        } else if (std::any_of(profiles.cbegin(), profiles.cend(), [this](const Profile& p) {
                       return runtime(p.id);
                   })) {
            error = "An imported profile ID already exists.";
        } else {
            error = replace(profiles_ + profiles, expectedRevision);
        }
        return error;
    }
    QString ManagerController::remove(const QString& id, int expectedRevision) {
        auto next = profiles_;
        next.removeIf([&](const Profile& p) {
            return p.id == id;
        });
        return replace(next, expectedRevision);
    }
    void ManagerController::reconcile() {
        for (auto it = runtimes_.begin(); it != runtimes_.end();) {
            const auto match = std::find_if(profiles_.cbegin(), profiles_.cend(), [&](const Profile& p) {
                return p.id == it.key() && p.toJson() == it.value()->profile().toJson();
            });
            if (match == profiles_.cend()) {
                delete it.value();
                it = runtimes_.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& p : profiles_) {
            if (!runtime(p.id)) {
                auto* r = new ProfileRuntime(p, this);
                runtimes_.insert(p.id, r);
                connect(r, &ProfileRuntime::changed, this, [this, id = p.id] {
                    emit changed(id);
                });
                connect(r, &ProfileRuntime::logAdded, this, [this, id = p.id] {
                    emit changed(id);
                });
                connect(
                    r,
                    &ProfileRuntime::deletionFinished,
                    this,
                    [this, id = p.id](bool success, const QString& message) {
                        QString error = message;
                        if (success) {
                            error = remove(id, revision_);
                        }
                        emit deletionFinished(id, success && error.isEmpty(), error);
                    },
                    Qt::QueuedConnection);
                QTimer::singleShot(0, r, &ProfileRuntime::refresh);
            }
        }
    }
    QString ManagerController::deleteData(const QString& id, const QString& name, bool exclusive, int expectedRevision) {
        auto* r = runtime(id);
        QString error;
        if (!r || expectedRevision != revision_) {
            error = "Profile changed or was removed. Reload the deletion preview.";
        } else if (!exclusive || name != r->profile().name || r->busy()) {
            error = "Confirm the exact profile name and exclusive use, and finish any current operation.";
        } else {
            // Inspect again at execution; a browser never supplies trusted paths or a deletion plan.
            r->inspectDeletion(profiles_, [this, r, expectedRevision](DeletionPlan plan) {
                if (expectedRevision != revision_) {
                    plan.error = "Profiles changed. Reload the preview.";
                }
                r->deleteData(std::move(plan));
            });
        }
        return error;
    }
    QJsonObject ManagerController::snapshot(const QString& id) const {
        QJsonArray profiles;
        QJsonObject detail;
        for (const auto& p : profiles_) {
            auto* r = runtime(p.id);
            profiles.append(QJsonObject{{"id", p.id},
                                        {"name", p.name},
                                        {"description", p.description},
                                        {"accent", accentColor(p.accent)},
                                        {"location", p.bridge.label()},
                                        {"status", r->status()},
                                        {"account", r->accountStatus()},
                                        {"ready", r->ready()},
                                        {"busy", r->busy()},
                                        {"browserUrl", p.browserUrl()},
                                        {"editable", !r->busy() && !r->hasOwnedProcesses()}});
            if (p.id == id) {
                QJsonObject components;
                const auto states = r->components();
                for (auto it = states.cbegin(); it != states.cend(); ++it) {
                    components.insert(it.key(), it.value());
                }
                const auto plan = DeletionPlan::forProfile(p, profiles_);
                detail = {{"configuration", p.toJson()},
                          {"components", components},
                          {"logs", r->logs()},
                          {"instructions", r->instructions()},
                          {"deletionPreview", plan.description()},
                          {"deletionInstructions", plan.manualInstructions()},
                          {"authenticationAvailable", r->authenticationAvailable()},
                          {"authenticating", r->authenticating()},
                          {"authenticationMessage", r->authenticationMessage()},
                          {"loginUrl", r->loginUrl()},
                          {"loginCode", r->loginCode()}};
            }
        }
        return {{"profiles", profiles},
                {"profileVersion", ProfileStore::Version},
                {"detail", detail},
                {"revision", revision_},
                {"error", error_},
                {"transports", QJsonObject{{"bridge", transportChoices(false)}, {"app-server", transportChoices(true)}}},
                {"probeCommand", deploymentDefaults().value("probeCommand")},
                {"host", Host{}.toJson()}};
    }
    void ManagerController::dispatch(const QString& action, const QJsonObject& body, Reply done) {
        if (action == "discover") {
            discover(this, Profile::fromJson(body.value("configuration").toObject()), done);
        } else if (action == "save") {
            save(Profile::fromJson(body.value("configuration").toObject()), body.value("revision").toInt(-1), done);
        } else {
            done(request(action, body));
        }
    }
    QJsonObject ManagerController::request(const QString& action, const QJsonObject& body) {
        const auto id = body.value("id").toString();
        auto* r = runtime(id);
        const int revision = body.value("revision").toInt(-1);
        QJsonObject result;
        QString error;
        if (action == "state") {
            result = snapshot(id);
        } else if (action == "new") {
            result = {{"configuration", Profile::create().toJson()}, {"revision", revision_}};
        } else if (action == "import") {
            const auto imported = ProfileStore::decode(body, &error);
            if (error.isEmpty()) {
                error = importProfiles(imported, revision);
            }
        } else if (!r) {
            error = "Profile not found.";
        } else if (action == "remove") {
            error = remove(id, revision);
        } else if (action == "delete") {
            error = deleteData(id, body.value("name").toString(), body.value("exclusive").toBool(), revision);
        } else if (action == "start") {
            r->start(false);
        } else if (action == "native") {
            r->openUi();
        } else if (action == "stop") {
            r->stop();
        } else if (action == "refresh") {
            r->refresh();
            r->readLogs();
            r->refreshAccount();
        } else if (action == "signin") {
            r->signIn(body.value("method").toString(), body.value("key").toString());
        } else if (action == "signout") {
            r->signOut();
        } else if (action == "cancel") {
            r->cancelLogin();
        } else {
            error = "Unknown manager operation.";
        }
        if (!error.isEmpty()) {
            result = {{"error", error}};
        }
        return result;
    }
} // namespace codexui::manager
